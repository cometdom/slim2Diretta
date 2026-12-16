// SPDX-License-Identifier: MIT
// Copyright (c) 2025-2026 Dominique COMET (cometdom)
// This file is part of slim2diretta. See LICENSE for details.

/**
 * @file main.cpp
 * @brief Main entry point for slim2diretta
 *
 * Native LMS (Slimproto) player with Diretta output.
 * Mono-process architecture replacing squeezelite + squeeze2diretta-wrapper.
 */

#include "Config.h"
#include "SlimprotoClient.h"
#include "HttpStreamClient.h"
#include "Decoder.h"
#include "DsdStreamReader.h"
#include "DsdProcessor.h"
#include "DirettaSync.h"
#include "LogLevel.h"

#include <iostream>
#include <csignal>
#include <memory>
#include <thread>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <iomanip>
#include <cstring>
#include <vector>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <fstream>

#include <sys/socket.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <cerrno>

#define SLIM2DIRETTA_VERSION "1.4.38"

// Read /sys/devices/system/cpu/online and return the set of online CPU IDs.
// Handles both ranges ("0-7") and lists ("0,2,4,6,8,10,12,14").
// Falls back to 0..N-1 if the file is unreadable (containers, old kernels).
static std::set<int> getOnlineCpus(std::string* desc = nullptr) {
    std::set<int> online;
    std::ifstream f("/sys/devices/system/cpu/online");
    if (f.is_open()) {
        std::string line;
        std::getline(f, line);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (desc) *desc = line;
        std::stringstream ss(line);
        std::string token;
        while (std::getline(ss, token, ',')) {
            auto dash = token.find('-');
            if (dash != std::string::npos) {
                try {
                    int lo = std::stoi(token.substr(0, dash));
                    int hi = std::stoi(token.substr(dash + 1));
                    for (int i = lo; i <= hi; i++) online.insert(i);
                } catch (...) {}
            } else if (!token.empty()) {
                try { online.insert(std::stoi(token)); } catch (...) {}
            }
        }
        return online;
    }
    // Fallback: assume sequential 0..N-1
    int n = static_cast<int>(std::thread::hardware_concurrency());
    for (int i = 0; i < n; i++) online.insert(i);
    if (desc) *desc = "0-" + std::to_string(n - 1);
    return online;
}

// Parse comma-separated core list (e.g. "6,7,8") into a vector of ints.
// Returns empty vector on parse error or empty input.
static std::vector<int> parseCoreList(const std::string& spec) {
    std::vector<int> cores;
    if (spec.empty()) return cores;
    std::stringstream ss(spec);
    std::string token;
    while (std::getline(ss, token, ',')) {
        auto start = token.find_first_not_of(" \t");
        auto end = token.find_last_not_of(" \t");
        if (start == std::string::npos) continue;
        token = token.substr(start, end - start + 1);
        try {
            int core = std::stoi(token);
            if (core >= 0) cores.push_back(core);
        } catch (const std::exception&) {
            // Ignore invalid tokens
        }
    }
    return cores;
}

// Sets SCHED_FIFO real-time priority on the current thread (requires
// CAP_SYS_NICE or root on Linux). Returns true on success, false otherwise
// (non-fatal — the thread will run at the standard policy if it fails).
// Used for the audio/decode thread when --cpu-decode is set: a dedicated
// core makes RT scheduling on that thread safe and beneficial.
static bool setRealtimePriority(int priority) {
    struct sched_param param;
    param.sched_priority = priority;
    int ret = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (ret != 0) {
        std::cerr << "[Audio] Warning: could not set SCHED_FIFO priority "
                  << priority << " (error " << ret << ")" << std::endl;
        return false;
    }
    std::cout << "[Audio] Audio thread set to SCHED_FIFO priority " << priority << std::endl;
    return true;
}

// Pin current thread to one or more CPU cores.
// When multiple cores are given, the kernel scheduler may pick among them.
// Returns true on success.
static bool pinThreadToCores(const std::vector<int>& cores, const char* threadName) {
    if (cores.empty()) return false;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    for (int core : cores) CPU_SET(core, &cpuset);
    int ret = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (ret != 0) {
        std::cerr << "[" << threadName << "] Failed to set CPU affinity: "
                  << strerror(ret) << std::endl;
        return false;
    }
    std::ostringstream coreStr;
    for (size_t i = 0; i < cores.size(); i++) {
        if (i > 0) coreStr << ",";
        coreStr << cores[i];
    }
    std::cout << "[" << threadName << "] Pinned to CPU core(s) "
              << coreStr.str() << std::endl;
    return true;
}

// ============================================
// Async Logging Infrastructure
// ============================================

std::atomic<bool> g_logDrainStop{false};
std::thread g_logDrainThread;

void logDrainThreadFunc() {
    LogEntry entry;
    while (!g_logDrainStop.load(std::memory_order_acquire)) {
        while (g_logRing && g_logRing->pop(entry)) {
            std::cout << "[" << (entry.timestamp_us / 1000) << "ms] "
                      << entry.message << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Final drain on shutdown
    while (g_logRing && g_logRing->pop(entry)) {
        std::cout << "[" << (entry.timestamp_us / 1000) << "ms] "
                  << entry.message << std::endl;
    }
}

void shutdownAsyncLogging() {
    if (g_logRing) {
        g_logDrainStop.store(true, std::memory_order_release);
        if (g_logDrainThread.joinable()) {
            g_logDrainThread.join();
        }
        delete g_logRing;
        g_logRing = nullptr;
    }
}

// ============================================
// Signal Handling
// ============================================

std::atomic<bool> g_running{true};
SlimprotoClient* g_slimproto = nullptr;  // For signal handler access
DirettaSync* g_diretta = nullptr;        // For SIGUSR1 stats dump

// ============================================
// ReplayGain / Digital Volume (opt-in — config.enableReplayGain)
// ============================================
//
// Off by default: strict bit-perfect playback is unaffected unless the user
// explicitly opts in. When enabled, the per-track ReplayGain LMS sends in
// strm-s is combined with the live user-volume gain from audg (only when LMS
// signals digital volume control via the dvc flag) into one 16.16 fixed-point
// factor applied to decoded PCM before it reaches DirettaSync. Never applied
// to DSD — there is no bit-perfect way to scale a 1-bit delta-sigma stream,
// so DSD tracks are always played back untouched regardless of this setting.
//
// 0x10000 (65536) is unity gain in Slimproto's 16.16 fixed-point convention.
constexpr uint32_t GAIN_Q16_UNITY = 0x10000;
std::atomic<uint32_t> g_trackReplayGain{GAIN_Q16_UNITY};  // strm-s, per track
std::atomic<uint32_t> g_userGainLeft{GAIN_Q16_UNITY};     // audg, only when dvc set
std::atomic<uint32_t> g_userGainRight{GAIN_Q16_UNITY};

// Start threshold LMS asks for in strm-s (outputThreshold, tenths of a
// second, converted to ms). LMS sets it for live streams (2 s for Ogg FLAC
// radio): a real-time source never refills the buffer faster than it plays,
// so the cushion built before starting is all there is. Used as a minimum
// for both our prebuffer and the DirettaSync prefill.
std::atomic<uint32_t> g_trackOutputThresholdMs{0};

// Combine two 16.16 fixed-point gains (each 0x10000 = unity) into one.
static uint32_t combineGainQ16(uint32_t a, uint32_t b) {
    return static_cast<uint32_t>((static_cast<uint64_t>(a) * b) >> 16);
}

// Scale one int32 PCM sample by a 16.16 fixed-point gain, with round-to-
// nearest (avoids the extra quantization noise a plain truncating shift
// would add) and saturation against the container's full range.
//
// The result's low byte is then forced to zero. Every decoder in this
// codebase outputs MSB-aligned samples (real audio in the upper 3 bytes,
// low byte always 0 — see FlacDecoder.cpp/PcmDecoder.cpp/FfmpegDecoder.cpp),
// and DirettaRingBuffer::detectS24PackMode() auto-detects 24-bit alignment
// by checking whether that low byte is reliably zero across a probe window.
// A plain round-to-nearest multiply smears real (if inaudible on its own)
// precision into that byte, which DirettaRingBuffer.h's own comment flags
// by name: "This happens when digital volume is applied to MSB-aligned
// data, introducing non-zero noise in the LSB byte" — the detector then
// returns Deferred instead of a confident MsbAligned, and if that ever
// lands before setS24PackModeHint(MsbAligned) takes effect (or the fallback
// path doesn't hold up in some ordering not yet fully understood), the ring
// buffer can pack samples starting from the wrong byte — audible as heavy
// distortion (confirmed: Dominique reproduced this on real hardware/LMS
// before this masking was added). Zeroing the low byte here costs nothing
// audible — 24-bit output only ever transmits the upper 3 bytes regardless
// of alignment, so this byte is discarded either way — and keeps the
// zero-padding invariant the whole pipeline already depends on intact,
// making the ambiguous-detection path unreachable rather than relying on
// the hint/fallback race to resolve it correctly every time.
static inline int32_t scaleGainQ16(int32_t sample, uint32_t gainQ16) {
    int64_t scaled = (static_cast<int64_t>(sample) * gainQ16 + 0x8000) >> 16;
    if (scaled > INT32_MAX) scaled = INT32_MAX;
    if (scaled < INT32_MIN) scaled = INT32_MIN;
    return static_cast<int32_t>(static_cast<uint32_t>(scaled) & 0xFFFFFF00u);
}

// Apply the combined (track ReplayGain × user volume) gain in place to a
// buffer of interleaved int32 PCM samples. Left/right gains let audg's
// per-channel balance come through for stereo; other channel counts fall
// back to the left gain for every channel. Unity gain is a no-op fast path
// so this costs nothing when ReplayGain is enabled but the current track
// (and volume) don't actually call for any adjustment.
static void applyReplayGain(int32_t* buf, size_t frames, int channels,
                             uint32_t gainQ16Left, uint32_t gainQ16Right) {
    if (frames == 0) return;
    if (channels == 2) {
        if (gainQ16Left == GAIN_Q16_UNITY && gainQ16Right == GAIN_Q16_UNITY) return;
        for (size_t f = 0; f < frames; f++) {
            buf[f * 2]     = scaleGainQ16(buf[f * 2],     gainQ16Left);
            buf[f * 2 + 1] = scaleGainQ16(buf[f * 2 + 1], gainQ16Right);
        }
    } else {
        if (gainQ16Left == GAIN_Q16_UNITY) return;
        size_t total = frames * static_cast<size_t>(std::max(channels, 1));
        for (size_t i = 0; i < total; i++) {
            buf[i] = scaleGainQ16(buf[i], gainQ16Left);
        }
    }
}

// Applied here — at send time, reading straight out of decodeCache — rather
// than when decoding into decodeCache, so a live user-volume change (audg)
// is audible within DirettaSync's own buffer depth instead of lagging behind
// decodeCache's much deeper readahead (up to DECODE_CACHE_MAX_SAMPLES, which
// for a normal CD-quality track is on the order of a minute or more — a
// volume change made there wouldn't audibly land until the track restarted).
// Track ReplayGain doesn't need this — it's fixed for the whole track and
// was already fine applied at decode time — but both factors are combined
// here together for one shared code path across all 4 send sites.
//
// Returns `src` unchanged whenever nothing needs to change (feature off, or
// the combined gain is unity) — zero copy/compute cost in that common case.
// Otherwise copies up to `stagingCapacityFrames` frames into `stagingBuf`,
// applies gain there, and returns that buffer instead — decodeCache itself
// is never mutated, so a partial sendAudio() write (this project already
// handles those - see the `framesWritten` accounting at each call site) just
// means the next call re-copies+re-gains the same still-clean source frames
// from the advanced position, with no risk of double-applying gain to any
// sample.
static const int32_t* prepareForSend(const int32_t* src, size_t frames, int channels,
                                      int32_t* stagingBuf, size_t stagingCapacityFrames,
                                      bool enableReplayGain, uint32_t trackGainSnapshot) {
    if (!enableReplayGain || frames == 0) return src;
    uint32_t gainL = combineGainQ16(trackGainSnapshot,
                                     g_userGainLeft.load(std::memory_order_relaxed));
    uint32_t gainR = combineGainQ16(trackGainSnapshot,
                                     g_userGainRight.load(std::memory_order_relaxed));
    if (gainL == GAIN_Q16_UNITY && gainR == GAIN_Q16_UNITY) return src;
    size_t n = std::min(frames, stagingCapacityFrames);
    std::memcpy(stagingBuf, src, n * static_cast<size_t>(channels) * sizeof(int32_t));
    applyReplayGain(stagingBuf, n, channels, gainL, gainR);
    return stagingBuf;
}

void signalHandler(int signal) {
    std::cout << "\nSignal " << signal << " received, shutting down..." << std::endl;
    g_running.store(false, std::memory_order_release);
    // Stop the slimproto client to unblock its receive loop
    if (g_slimproto) {
        g_slimproto->stop();
    }
}

void statsSignalHandler(int /*signal*/) {
    if (g_diretta) {
        g_diretta->dumpStats();
    }
}

// What the SDK worker thread could not log itself (no iostream on the RT
// path). Called after every sendAudio() in the playback loops below: events
// are raised at any time, an underrun during a drain loop included.
static void logRtEvents(DirettaSync* sync) {
    if (!sync) return;
    uint32_t ev = sync->consumeRtEvents();
    if (ev == 0) return;
    if (ev & DirettaSync::RT_EVENT_UNDERRUN) {
        LOG_WARN("[DirettaSync] Buffer underrun — entering rebuffering mode (avail="
                 << sync->lastUnderrunAvail() << ")");
    }
    if (ev & DirettaSync::RT_EVENT_REBUFFER_COMPLETE) {
        LOG_WARN("[DirettaSync] Rebuffering complete — resuming playback (avail="
                 << sync->lastRebufferAvail() << ", threshold="
                 << sync->lastRebufferThreshold() << ")");
    }
}

// ============================================
// Freeze watchdog (diagnostic build only, -DFREEZE_WATCHDOG)
// ============================================
//
// Diagnostic instrument for the rapid-seek playback freeze (forum user PEETR).
// A strm command handler (onStream) must return in well under a second. A
// low-priority watcher thread tracks how long the current handler has been in
// flight; if one is still running after WD_STALL_MS the Slimproto control loop
// is wedged (the freeze) and we dump every thread's backtrace to stdout — the
// same stream the normal logs use — so the user only has to send the log. No
// gdb/SSH needed on the target. Compiled out entirely in normal builds.
#ifdef FREEZE_WATCHDOG
#include <execinfo.h>
#include <sys/syscall.h>
#include <dirent.h>

static int64_t wdNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 0 = no Slimproto command in flight (idle, normal). Non-zero = steady-clock ms
// at which the current onStream() handler started. Set by an RAII guard so every
// return path clears it; a strm handler that stays set for seconds == a freeze.
static std::atomic<int64_t> g_wdCmdSince{0};
static std::atomic<const char*> g_wdCmdName{""};

struct WdCmdGuard {
    explicit WdCmdGuard(const char* name) {
        g_wdCmdName.store(name, std::memory_order_release);
        g_wdCmdSince.store(wdNowMs(), std::memory_order_release);
    }
    ~WdCmdGuard() { g_wdCmdSince.store(0, std::memory_order_release); }
};

static const char* wdStrmName(char c) {
    switch (c) {
        case STRM_START:   return "strm-s (start)";
        case STRM_STOP:    return "strm-q (stop)";
        case STRM_PAUSE:   return "strm-p (pause)";
        case STRM_UNPAUSE: return "strm-u (unpause)";
        case STRM_FLUSH:   return "strm-f (flush)";
        default:           return "strm-? (other)";
    }
}

// SIGUSR2 handler: dumps the *current* thread's backtrace. The watchdog raises
// it on every thread via tgkill(). Only async-signal-safe calls in here (no
// std::cout / printf) — raw write() + backtrace_symbols_fd(), manual int format.
static void wdBacktraceHandler(int) {
    void* frames[64];
    int n = backtrace(frames, 64);
    char hdr[48];
    char* p = hdr;
    for (const char* s = "\n=== thread "; *s; ) *p++ = *s++;
    int tid = static_cast<int>(syscall(SYS_gettid));
    char num[16];
    int ni = 0;
    if (tid <= 0) num[ni++] = '0';
    else while (tid > 0) { num[ni++] = static_cast<char>('0' + tid % 10); tid /= 10; }
    while (ni > 0) *p++ = num[--ni];
    for (const char* s = " ===\n"; *s; ) *p++ = *s++;
    ssize_t rc = write(STDOUT_FILENO, hdr, static_cast<size_t>(p - hdr));
    (void)rc;
    backtrace_symbols_fd(frames, n, STDOUT_FILENO);
}

// Walk /proc/self/task and signal each thread to dump its own backtrace. A tiny
// sleep between signals keeps each thread's output from interleaving.
static void wdDumpAllThreads() {
    DIR* d = opendir("/proc/self/task");
    if (!d) { wdBacktraceHandler(0); return; }
    pid_t pid = getpid();
    pid_t self = static_cast<pid_t>(syscall(SYS_gettid));
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        pid_t tid = static_cast<pid_t>(atoi(e->d_name));
        if (tid == self) { wdBacktraceHandler(0); continue; }
        syscall(SYS_tgkill, pid, tid, SIGUSR2);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }
    closedir(d);
}

static void wdWatchdogLoop(std::atomic<bool>* running) {
    constexpr int64_t WD_STALL_MS = 4000;  // a strm handler never legitimately runs this long
    bool dumped = false;
    while (running->load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        int64_t since = g_wdCmdSince.load(std::memory_order_acquire);
        if (since == 0) { dumped = false; continue; }  // idle → re-arm
        int64_t elapsed = wdNowMs() - since;
        if (!dumped && elapsed > WD_STALL_MS) {
            dumped = true;  // latch: dump once per stall episode
            std::cout << "\n[Watchdog] Slimproto handler "
                      << g_wdCmdName.load(std::memory_order_acquire)
                      << " unresponsive for " << elapsed
                      << " ms — FREEZE detected, dumping all thread backtraces"
                      << std::endl;
            wdDumpAllThreads();
            std::cout << "[Watchdog] backtrace dump complete — please send this log"
                      << std::endl;
        }
    }
}
#endif // FREEZE_WATCHDOG

// ============================================
// LMS Autodiscovery
// ============================================

/**
 * @brief Discover LMS server via UDP broadcast on port 3483
 *
 * Sends 'e' packet as broadcast, LMS responds from its IP.
 * Same method as squeezelite (MIT reference).
 *
 * @param timeoutSec Timeout per attempt in seconds
 * @param retries Number of discovery attempts
 * @return Server IP as string, or empty on failure
 */
std::string discoverLMS(int timeoutSec = 5, int retries = 3) {
    for (int attempt = 0; attempt < retries; attempt++) {
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock < 0) return "";

        int broadcast = 1;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));

        struct sockaddr_in bcastAddr{};
        bcastAddr.sin_family = AF_INET;
        bcastAddr.sin_port = htons(3483);
        bcastAddr.sin_addr.s_addr = htonl(INADDR_BROADCAST);

        const char msg = 'e';
        sendto(sock, &msg, 1, 0,
               reinterpret_cast<struct sockaddr*>(&bcastAddr), sizeof(bcastAddr));

        struct pollfd pfd = {sock, POLLIN, 0};
        if (poll(&pfd, 1, timeoutSec * 1000) > 0) {
            char buf[32];
            struct sockaddr_in serverAddr{};
            socklen_t slen = sizeof(serverAddr);
            ssize_t n = recvfrom(sock, buf, sizeof(buf), 0,
                                 reinterpret_cast<struct sockaddr*>(&serverAddr), &slen);
            ::close(sock);
            if (n > 0) {
                std::string ip = inet_ntoa(serverAddr.sin_addr);
                LOG_INFO("Discovered LMS at " << ip
                         << " (attempt " << (attempt + 1) << ")");
                return ip;
            }
        }
        ::close(sock);

        if (attempt < retries - 1) {
            LOG_DEBUG("Discovery attempt " << (attempt + 1) << " timed out, retrying...");
        }
    }
    return "";
}

// ============================================
// Target Listing
// ============================================

void listTargets() {
    std::cout << "═══════════════════════════════════════════════════════\n"
              << "  Scanning for Diretta Targets...\n"
              << "═══════════════════════════════════════════════════════\n" << std::endl;

    DirettaSync::listTargets();

    std::cout << "\nUsage:\n";
    std::cout << "  Target #1: sudo ./slim2diretta -s <LMS_IP> --target 1\n";
    std::cout << "  Target #2: sudo ./slim2diretta -s <LMS_IP> --target 2\n";
    std::cout << std::endl;
}

// ============================================
// CLI Parsing
// ============================================

Config parseArguments(int argc, char* argv[]) {
    Config config;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if ((arg == "--server" || arg == "-s") && i + 1 < argc) {
            config.lmsServer = argv[++i];
        }
        else if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
            config.lmsPort = static_cast<uint16_t>(std::atoi(argv[++i]));
        }
        else if ((arg == "--name" || arg == "-n") && i + 1 < argc) {
            config.playerName = argv[++i];
        }
        else if ((arg == "--mac" || arg == "-m") && i + 1 < argc) {
            config.macAddress = argv[++i];
        }
        else if ((arg == "--target" || arg == "-t") && i + 1 < argc) {
            config.direttaTarget = std::atoi(argv[++i]);
            if (config.direttaTarget < 1) {
                std::cerr << "Invalid target index. Must be >= 1" << std::endl;
                exit(1);
            }
        }
        else if (arg == "--thread-mode" && i + 1 < argc) {
            config.threadMode = std::atoi(argv[++i]);
        }
        else if (arg == "--cycle-time" && i + 1 < argc) {
            config.cycleTime = static_cast<unsigned int>(std::atoi(argv[++i]));
            config.cycleTimeAuto = false;
        }
        else if (arg == "--mtu" && i + 1 < argc) {
            config.mtu = static_cast<unsigned int>(std::atoi(argv[++i]));
        }
        else if (arg == "--transfer-mode" && i + 1 < argc) {
            config.transferMode = argv[++i];
            if (config.transferMode != "auto" && config.transferMode != "varmax" &&
                config.transferMode != "varauto" && config.transferMode != "varpriotime" &&
                config.transferMode != "fixauto" && config.transferMode != "random") {
                std::cerr << "Invalid transfer-mode. Use: auto, varmax, varauto, varpriotime, fixauto, random" << std::endl;
                exit(1);
            }
        }
        else if (arg == "--prio-time" && i + 1 < argc) {
            config.varPrioTime = static_cast<unsigned int>(std::atoi(argv[++i]));
        }
        else if (arg == "--info-cycle" && i + 1 < argc) {
            config.infoCycle = static_cast<unsigned int>(std::atoi(argv[++i]));
        }
        else if (arg == "--cycle-min-time" && i + 1 < argc) {
            config.cycleMinTime = static_cast<unsigned int>(std::atoi(argv[++i]));
        }
        else if (arg == "--target-profile-limit" && i + 1 < argc) {
            config.targetProfileLimitTime = static_cast<unsigned int>(std::atoi(argv[++i]));
        }
        else if (arg == "--rt-priority" && i + 1 < argc) {
            g_rtPriority = std::atoi(argv[++i]);
            if (g_rtPriority < 1 || g_rtPriority > 99) {
                std::cerr << "Warning: rt-priority should be between 1-99" << std::endl;
                g_rtPriority = std::max(1, std::min(99, g_rtPriority));
            }
        }
        else if (arg == "--max-rate" && i + 1 < argc) {
            config.maxSampleRate = std::atoi(argv[++i]);
        }
        else if (arg == "--no-dsd") {
            config.dsdEnabled = false;
        }
        else if (arg == "--enable-replaygain") {
            config.enableReplayGain = true;
        }
        else if (arg == "--decoder" && i + 1 < argc) {
            config.decoderBackend = argv[++i];
            if (config.decoderBackend != "native" && config.decoderBackend != "ffmpeg") {
                std::cerr << "Invalid decoder backend. Use: native, ffmpeg" << std::endl;
                exit(1);
            }
        }
        else if (arg == "--cpu-audio" && i + 1 < argc) {
            config.cpuAudio = argv[++i];
            std::string onlineDesc;
            auto online = getOnlineCpus(&onlineDesc);
            std::stringstream ss(config.cpuAudio);
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                try {
                    int core = std::stoi(tok);
                    if (core < 0 || online.find(core) == online.end()) {
                        std::cerr << "Warning: --cpu-audio core " << core
                                  << " not online (online CPUs: " << onlineDesc
                                  << "), ignoring" << std::endl;
                        config.cpuAudio.clear();
                        break;
                    }
                } catch (const std::exception&) {
                    std::cerr << "Warning: invalid --cpu-audio value '"
                              << config.cpuAudio << "', ignoring" << std::endl;
                    config.cpuAudio.clear();
                    break;
                }
            }
        }
        else if (arg == "--cpu-decode" && i + 1 < argc) {
            config.cpuDecode = argv[++i];
            std::string onlineDesc;
            auto online = getOnlineCpus(&onlineDesc);
            std::stringstream ss(config.cpuDecode);
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                try {
                    int core = std::stoi(tok);
                    if (core < 0 || online.find(core) == online.end()) {
                        std::cerr << "Warning: --cpu-decode core " << core
                                  << " not online (online CPUs: " << onlineDesc
                                  << "), ignoring" << std::endl;
                        config.cpuDecode.clear();
                        break;
                    }
                } catch (const std::exception&) {
                    std::cerr << "Warning: invalid --cpu-decode value '"
                              << config.cpuDecode << "', ignoring" << std::endl;
                    config.cpuDecode.clear();
                    break;
                }
            }
        }
        else if (arg == "--cpu-other" && i + 1 < argc) {
            config.cpuOther = argv[++i];
            std::string onlineDesc;
            auto online = getOnlineCpus(&onlineDesc);
            std::stringstream ss(config.cpuOther);
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                try {
                    int core = std::stoi(tok);
                    if (core < 0 || online.find(core) == online.end()) {
                        std::cerr << "Warning: --cpu-other core " << core
                                  << " not online (online CPUs: " << onlineDesc
                                  << "), ignoring" << std::endl;
                        config.cpuOther.clear();
                        break;
                    }
                } catch (const std::exception&) {
                    std::cerr << "Warning: invalid --cpu-other value '"
                              << config.cpuOther << "', ignoring" << std::endl;
                    config.cpuOther.clear();
                    break;
                }
            }
        }
        // Buffer configuration (v1.3.0)
        else if (arg == "--pcm-buffer-seconds" && i + 1 < argc) {
            config.pcmBufferSeconds = static_cast<float>(std::atof(argv[++i]));
        }
        else if (arg == "--dsd-buffer-seconds" && i + 1 < argc) {
            config.dsdBufferSeconds = static_cast<float>(std::atof(argv[++i]));
        }
        else if (arg == "--pcm-prefill-ms" && i + 1 < argc) {
            config.pcmPrefillMs = std::atoi(argv[++i]);
        }
        else if (arg == "--dsd-prefill-ms" && i + 1 < argc) {
            config.dsdPrefillMs = std::atoi(argv[++i]);
        }
        else if (arg == "--list-targets" || arg == "-l") {
            config.listTargets = true;
        }
        else if (arg == "--version" || arg == "-V") {
            config.showVersion = true;
        }
        else if (arg == "--verbose" || arg == "-v") {
            config.verbose = true;
        }
        else if (arg == "--quiet" || arg == "-q") {
            config.quiet = true;
        }
        else if (arg == "--help" || arg == "-h") {
            std::cout << "slim2diretta - Native LMS player with Diretta output\n\n"
                      << "Usage: " << argv[0] << " [options]\n\n"
                      << "LMS Connection:\n"
                      << "  -s, --server <ip>      LMS server address (auto-discover if omitted)\n"
                      << "  -p, --port <port>      Slimproto port (default: 3483)\n"
                      << "  -n, --name <name>      Player name (default: slim2diretta)\n"
                      << "  -m, --mac <addr>       MAC address (default: auto-generate)\n"
                      << "\n"
                      << "Diretta:\n"
                      << "  -t, --target <index>   Diretta target index (1, 2, 3...)\n"
                      << "  -l, --list-targets     List available targets and exit\n"
                      << "  --transfer-mode <mode>     Transfer mode: auto, varmax, varauto, varpriotime, fixauto, random\n"
                      << "  --prio-time <Hz>           Cycle time in Hz (varpriotime mode only, default: 300)\n"
                      << "  --info-cycle <us>          Info packet cycle time in us (default: 100000)\n"
                      << "  --cycle-time <us>          Transfer packet cycle max time in us (default: 10000)\n"
                      << "  --cycle-min-time <us>      Min cycle time in us (random mode only)\n"
                      << "  --target-profile-limit <us> 0=SelfProfile, >0=TargetProfile limit (default: 200)\n"
                      << "  --thread-mode <bitmask>    SDK thread mode bitmask (default: 1). Flags:\n"
                      << "                             1=Critical, 2=NoShortSleep, 4=NoSleep4Core,\n"
                      << "                             8=SocketNoBlock, 16=OccupiedCPU, 32/64/128=Feedback,\n"
                      << "                             256=NoFastFeedback, 512=IdleOne, 1024=IdleAll,\n"
                      << "                             2048=NoSleepForce, 4096=LimitResend,\n"
                      << "                             8192=NoJumboFrame, 16384=NoFirewall, 32768=NoRawSocket\n"
                      << "  --mtu <bytes>              MTU override (default: auto)\n"
                      << "  --rt-priority <1-99>       SCHED_FIFO real-time priority for worker thread (default: 50)\n"
                      << "\n"
                      << "CPU Affinity (optional, empty = no pinning):\n"
                      << "  --cpu-audio <core[,core...]>   Pin SDK worker + Diretta hot path to core(s)\n"
                      << "  --cpu-decode <core[,core...]>  Pin audio/decode thread (HTTP→decode→push) to core(s); also raises that thread to SCHED_FIFO\n"
                      << "  --cpu-other <core[,core...]>   Pin main + slimproto threads to core(s)\n"
                      << "\n"
                      << "Buffer configuration (0 = use defaults):\n"
                      << "  --pcm-buffer-seconds <s>       PCM buffer size in seconds (default 3, 6 above 176 kHz)\n"
                      << "  --dsd-buffer-seconds <s>       DSD buffer size in seconds (default 0.8)\n"
                      << "  --pcm-prefill-ms <ms>          PCM prefill in ms (default 500, FLAC/compressed 800; 1000/1500 above 176 kHz)\n"
                      << "  --dsd-prefill-ms <ms>          DSD prefill in ms (default 150)\n"
                      << "\n"
                      << "Audio:\n"
                      << "  --max-rate <hz>        Max sample rate (default: 1536000)\n"
                      << "  --no-dsd               Disable DSD support\n"
                      << "  --decoder <backend>    Decoder backend: native (default), ffmpeg\n"
                      << "  --enable-replaygain    Apply LMS ReplayGain + digital volume to PCM\n"
                      << "                         (opt-in, disabled by default — breaks strict\n"
                      << "                         bit-perfect playback; never applied to DSD)\n"
                      << "\n"
                      << "Logging:\n"
                      << "  -v, --verbose          Debug output (log level: DEBUG)\n"
                      << "  -q, --quiet            Errors and warnings only (log level: WARN)\n"
                      << "\n"
                      << "Other:\n"
                      << "  -V, --version          Show version information\n"
                      << "  -h, --help             Show this help\n"
                      << "\n"
                      << "Examples:\n"
                      << "  sudo " << argv[0] << " --target 1                              # Auto-discover LMS\n"
                      << "  sudo " << argv[0] << " -s 192.168.1.10 --target 1\n"
                      << "  sudo " << argv[0] << " -s 192.168.1.10 --target 1 -n \"Living Room\" -v\n"
                      << std::endl;
            exit(0);
        }
        else {
            std::cerr << "Unknown option: " << arg << std::endl;
            std::cerr << "Use --help for usage information" << std::endl;
            exit(1);
        }
    }

    return config;
}

// ============================================
// DoP Detection
// ============================================

/**
 * @brief Detect DoP (DSD over PCM) in decoded int32_t samples
 *
 * DoP samples are MSB-aligned int32_t with marker bytes in the top byte:
 *   Memory (LE): [0x00][dsd_lsb][dsd_msb][marker]
 *   marker alternates 0x05 / 0xFA per frame
 *
 * @param samples Decoded int32_t interleaved samples
 * @param numFrames Number of frames to check
 * @param channels Number of channels
 * @return true if DoP markers detected
 */
static bool detectDoP(const int32_t* samples, size_t numFrames, int channels) {
    if (numFrames < 16) return false;
    size_t check = std::min(numFrames, size_t(32));
    int matches = 0;
    uint8_t expected = 0;
    for (size_t i = 0; i < check; i++) {
        uint8_t marker = static_cast<uint8_t>(
            (samples[i * channels] >> 24) & 0xFF);
        if (i == 0) {
            if (marker != 0x05 && marker != 0xFA) return false;
            expected = (marker == 0x05) ? 0xFA : 0x05;  // Expect alternate
            matches++;
        } else {
            if (marker == expected) matches++;
            expected = (expected == 0x05) ? 0xFA : 0x05;
        }
    }
    return matches >= static_cast<int>(check * 9 / 10);
}

// ============================================
// Main
// ============================================

int main(int argc, char* argv[]) {
    signal(SIGINT, signalHandler);
    signal(SIGTERM, signalHandler);
    signal(SIGUSR1, statsSignalHandler);

#ifdef FREEZE_WATCHDOG
    // Diagnostic: SIGUSR2 makes each thread dump its own backtrace; the watchdog
    // thread raises it on all threads when a Slimproto handler stalls. SA_RESTART
    // so interrupting a stuck syscall to run the handler doesn't disturb the app.
    // (The watcher thread itself is started later, past the immediate-exit cases,
    // so an early `return` never leaves a joinable std::thread behind.)
    {
        struct sigaction sa{};
        sa.sa_handler = wdBacktraceHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SIGUSR2, &sa, nullptr);
    }
#endif

    std::cout << "═══════════════════════════════════════════════════════\n"
              << "  slim2diretta v" << SLIM2DIRETTA_VERSION << "\n"
              << "  Native LMS player with Diretta output\n"
              << "═══════════════════════════════════════════════════════\n"
              << std::endl;

    // Log build capabilities for diagnostics
    {
        const char* arch =
#if defined(__aarch64__)
            "aarch64"
#elif defined(__x86_64__) || defined(_M_X64)
            "x86_64"
#elif defined(__i386__) || defined(_M_IX86)
            "x86"
#elif defined(__arm__)
            "arm"
#else
            "unknown"
#endif
        ;
        const char* simd =
#if DIRETTA_HAS_AVX2
            "AVX2"
#elif DIRETTA_HAS_NEON
            "NEON"
#else
            "scalar"
#endif
        ;
        std::cout << "Build: " << arch << " " << simd
                  << " (" << __DATE__ << ")" << std::endl;
    }

    // Log decoder backend info
    std::cout << "Codecs: FLAC PCM"
#ifdef ENABLE_MP3
              << " MP3"
#endif
#ifdef ENABLE_OGG
              << " OGG"
#endif
#ifdef ENABLE_AAC
              << " AAC"
#endif
#ifdef ENABLE_FFMPEG
              << " [FFmpeg available]"
#endif
              << " DSD" << std::endl;

    Config config = parseArguments(argc, argv);

    if (config.decoderBackend == "ffmpeg") {
        std::cout << "Decoder: FFmpeg backend" << std::endl;
    }

    // Apply log level
    if (config.verbose) {
        g_verbose = true;
        g_logLevel = LogLevel::DEBUG;
        LOG_INFO("Verbose mode enabled (log level: DEBUG)");
    } else if (config.quiet) {
        g_logLevel = LogLevel::WARN;
    }

    // Initialize async logging (only in verbose mode)
    if (config.verbose) {
        g_logRing = new LogRing();
        g_logDrainThread = std::thread(logDrainThreadFunc);
    }

    // Handle immediate actions
    if (config.showVersion) {
        std::cout << "Version:  " << SLIM2DIRETTA_VERSION << std::endl;
        std::cout << "Build:    " << __DATE__ << " " << __TIME__ << std::endl;
        shutdownAsyncLogging();
        return 0;
    }

    if (config.listTargets) {
        listTargets();
        shutdownAsyncLogging();
        return 0;
    }

    // Autodiscover LMS if not specified — retry indefinitely like Diretta target discovery
    if (config.lmsServer.empty()) {
        std::cout << "No LMS server specified, searching..." << std::endl;
        int logCycle = 0;
        while (g_running.load(std::memory_order_acquire)) {
            config.lmsServer = discoverLMS(2, 1);  // 1 attempt, 2s timeout
            if (!config.lmsServer.empty()) break;
            if (++logCycle % 5 == 0) {
                std::cout << "Still searching for LMS server..." << std::endl;
            }
        }
        if (config.lmsServer.empty()) {
            // Cancelled by signal
            shutdownAsyncLogging();
            return 0;
        }
        std::cout << "Found LMS server: " << config.lmsServer << std::endl;
    }

    if (config.direttaTarget < 1) {
        std::cerr << "Error: Diretta target required (--target <index>)" << std::endl;
        std::cerr << "Use --list-targets to see available targets" << std::endl;
        shutdownAsyncLogging();
        return 1;
    }

    // Lock all process memory in RAM (current + future allocations) so no
    // page fault can ever interrupt the audio thread. Standard for RT audio
    // (JACK, PipeWire). Requires CAP_IPC_LOCK (running as root suffices) and
    // LimitMEMLOCK=infinity in the systemd unit (already set).
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        LOG_WARN("mlockall failed (" << std::strerror(errno) << ") — running "
                 "without memory locking; expect possible page-fault jitter");
    } else {
        LOG_INFO("Memory locked in RAM (mlockall MCL_CURRENT|MCL_FUTURE)");
    }

#ifdef FREEZE_WATCHDOG
    // Started here (past the immediate-exit cases) so an early return never leaves
    // a joinable std::thread behind. Joined at final shutdown.
    std::atomic<bool> wdRunning{true};
    std::thread wdThread(wdWatchdogLoop, &wdRunning);
    LOG_INFO("[Watchdog] Freeze diagnostic active (dumps thread backtraces on stall)");
#endif

    // Print configuration
    std::cout << "Configuration:" << std::endl;
    std::cout << "  LMS Server: " << config.lmsServer << ":" << config.lmsPort << std::endl;
    std::cout << "  Player:     " << config.playerName << std::endl;
    std::cout << "  Target:     #" << config.direttaTarget << std::endl;
    std::cout << "  Max Rate:   " << config.maxSampleRate << " Hz" << std::endl;
    std::cout << "  DSD:        " << (config.dsdEnabled ? "enabled" : "disabled") << std::endl;
    if (!config.macAddress.empty()) {
        std::cout << "  MAC:        " << config.macAddress << std::endl;
    }
    std::cout << std::endl;

    // Pin Main thread to cpuOther core(s) if configured
    {
        auto otherCores = parseCoreList(config.cpuOther);
        if (!otherCores.empty()) {
            pinThreadToCores(otherCores, "Main");
        }
        // The first --cpu-other core is also handed to the SDK for its secondary
        // threads. With a no-sleep thread mode those spin at real-time priority,
        // so on a single shared core they starve our Main/Slimproto threads:
        // startup stalls before HELO and Stop is handled late (seen on a Pi 5
        // with --thread-mode 23 --cpu-other 1, kernel "rcu_preempt stall").
        constexpr int NO_SLEEP_MODES = 2 | 4 | 2048;  // NoShortSleep, NoSleep4Core, NoSleepForce
        if (otherCores.size() == 1 && (config.threadMode & NO_SLEEP_MODES)) {
            LOG_WARN("--thread-mode " << config.threadMode << " includes a no-sleep mode "
                     "(2/4/2048): the SDK threads on --cpu-other core " << otherCores.front()
                     << " will spin at real-time priority and can starve slim2diretta's "
                     "control threads on that core (slow startup, late Stop). Give "
                     "--cpu-other a second core (e.g. --cpu-other "
                     << otherCores.front() << "," << (otherCores.front() == 0 ? 1 : 0)
                     << ": the SDK keeps the first core) or drop the no-sleep modes.");
        }
        // --cpu-decode makes the decode thread SCHED_FIFO; on a core shared with
        // --cpu-other it can delay the Slimproto thread (and so every server
        // command) while it fills the buffer (Viking: --cpu-decode 2 --cpu-other 2).
        auto decodeCores = parseCoreList(config.cpuDecode);
        for (int c : decodeCores) {
            if (std::find(otherCores.begin(), otherCores.end(), c) != otherCores.end()) {
                LOG_WARN("--cpu-decode and --cpu-other share core " << c << ": the decode "
                         "thread runs at real-time priority there and can delay server "
                         "commands (pause, stop...). Use separate cores, or leave "
                         "--cpu-decode out so decoding follows --cpu-other at normal priority.");
                break;
            }
        }
    }

    // Create and enable DirettaSync
    auto diretta = std::make_unique<DirettaSync>();
    diretta->setTargetIndex(config.direttaTarget - 1);  // CLI 1-indexed → API 0-indexed
    if (config.mtu > 0) diretta->setMTU(config.mtu);

    DirettaConfig direttaConfig;
    direttaConfig.threadMode = config.threadMode;
    direttaConfig.cycleTime = config.cycleTime;
    direttaConfig.cycleTimeAuto = config.cycleTimeAuto;
    if (config.mtu > 0) direttaConfig.mtu = config.mtu;
    direttaConfig.infoCycle = config.infoCycle;
    direttaConfig.varPrioTime = config.varPrioTime;
    direttaConfig.cycleMinTime = config.cycleMinTime;
    direttaConfig.targetProfileLimitTime = config.targetProfileLimitTime;
    direttaConfig.cpuAudio = config.cpuAudio;
    direttaConfig.cpuOther = config.cpuOther;
    // Buffer configuration (0 = use defaults)
    direttaConfig.pcmBufferSeconds = config.pcmBufferSeconds;
    direttaConfig.dsdBufferSeconds = config.dsdBufferSeconds;
    direttaConfig.pcmPrefillMs = config.pcmPrefillMs;
    direttaConfig.dsdPrefillMs = config.dsdPrefillMs;
    if (!config.transferMode.empty()) {
        if (config.transferMode == "varmax")
            direttaConfig.transferMode = DirettaTransferMode::VAR_MAX;
        else if (config.transferMode == "varauto")
            direttaConfig.transferMode = DirettaTransferMode::VAR_AUTO;
        else if (config.transferMode == "varpriotime")
            direttaConfig.transferMode = DirettaTransferMode::VAR_PRIO_TIME;
        else if (config.transferMode == "fixauto")
            direttaConfig.transferMode = DirettaTransferMode::FIX_AUTO;
        else if (config.transferMode == "random")
            direttaConfig.transferMode = DirettaTransferMode::RANDOM;
        else
            direttaConfig.transferMode = DirettaTransferMode::AUTO;
    }

    if (!diretta->enable(direttaConfig, &g_running)) {
        if (!g_running.load(std::memory_order_acquire)) {
            // Cancelled by signal — clean exit
            shutdownAsyncLogging();
            return 0;
        }
        std::cerr << "Failed to enable Diretta target #" << config.direttaTarget << std::endl;
        shutdownAsyncLogging();
        return 1;
    }
    g_diretta = diretta.get();
    DirettaSync* direttaPtr = diretta.get();  // For lambda captures

    std::cout << "Diretta target #" << config.direttaTarget << " enabled" << std::endl;

    // Boot warmup: hold a brief SDK connection so Target can exit a stale idle-mode
    // (firmware bug: Target idle for a few minutes before first connect gets stuck —
    // 6-second hold followed by clean release is sufficient to unstick it).
    {
        AudioFormat warmupFmt;
        warmupFmt.sampleRate = 44100;
        warmupFmt.bitDepth = 24;
        warmupFmt.channels = 2;
        warmupFmt.isDSD = false;
        LOG_INFO("[slim2diretta] Boot warmup: connecting to Target...");
        if (direttaPtr->open(warmupFmt)) {
            direttaPtr->stopPlayback(true);
            std::this_thread::sleep_for(std::chrono::seconds(6));
            direttaPtr->release();
            LOG_INFO("[slim2diretta] Boot warmup + target reset complete");
        } else {
            LOG_WARN("[slim2diretta] Boot warmup pre-connect failed (non-fatal)");
        }
    }

    // Create Slimproto client and connect to LMS
    auto slimproto = std::make_unique<SlimprotoClient>();
    g_slimproto = slimproto.get();

    // HTTP stream client (shared between callbacks and potential audio thread)
    auto httpStream = std::make_shared<HttpStreamClient>();
    std::thread audioTestThread;
    std::atomic<bool> audioTestRunning{false};
    std::atomic<bool> audioThreadDone{true};  // true when no thread is running

    // Idle release: release Diretta target after inactivity so other apps can use it
    constexpr int IDLE_RELEASE_TIMEOUT_S = 5;
    std::atomic<bool> direttaReleased{false};
    std::atomic<std::chrono::steady_clock::time_point> lastStopTime{};
    std::atomic<bool> idleTimerActive{false};

    // Gapless: pending next track for audio thread chaining
    struct PendingTrack {
        std::shared_ptr<HttpStreamClient> httpClient;
        std::string responseHeaders;
        char formatCode;
        char pcmSampleRate;
        char pcmSampleSize;
        char pcmChannels;
        char pcmEndian;
    };
    std::mutex pendingMutex;
    std::shared_ptr<PendingTrack> pendingNextTrack;
    std::atomic<bool> hasPendingTrack{false};

    // Register stream callback
    slimproto->onStream([&](const StrmCommand& cmd, const std::string& httpRequest) {
#ifdef FREEZE_WATCHDOG
        // Mark this handler as in flight; the guard clears it on every return path
        // so the watchdog only fires if the handler itself wedges (the freeze).
        WdCmdGuard _wdGuard(wdStrmName(cmd.command));
#endif
        switch (cmd.command) {
            case STRM_START: {
                LOG_INFO("Stream start requested (format=" << cmd.format << ")");
                g_trackOutputThresholdMs.store(
                    static_cast<uint32_t>(cmd.outputThreshold) * 100,
                    std::memory_order_relaxed);

                // ReplayGain (opt-in, config.enableReplayGain): capture the
                // per-track gain LMS computed for this track. 0 = no
                // ReplayGain info sent = unity (do not multiply by zero!).
                // Combined with the live user-volume gain (see onVolume
                // below) when applying gain to decoded PCM in the audio
                // thread. Cheap to always store even when the feature is
                // off — applyReplayGain() itself is gated on the config flag.
                {
                    uint32_t rg = cmd.getReplayGain();
                    g_trackReplayGain.store(rg != 0 ? rg : GAIN_Q16_UNITY,
                                             std::memory_order_relaxed);
                    if (config.enableReplayGain) {
                        LOG_DEBUG("[ReplayGain] Track gain: 0x" << std::hex
                                  << g_trackReplayGain.load(std::memory_order_relaxed)
                                  << std::dec << (rg == 0 ? " (none)" : ""));
                    }
                }

                // Cancel idle release timer and mark target as active
                idleTimerActive.store(false, std::memory_order_release);
                if (direttaReleased.load(std::memory_order_acquire)) {
                    LOG_INFO("Re-acquiring Diretta target...");
                    direttaReleased.store(false, std::memory_order_release);
                }

                // Determine server IP (0 = use control connection IP)
                std::string streamIp = slimproto->getServerIp();
                if (cmd.serverIp != 0) {
                    struct in_addr addr;
                    addr.s_addr = cmd.serverIp;  // Already in network byte order
                    streamIp = inet_ntoa(addr);
                }
                uint16_t streamPort = cmd.getServerPort();
                if (streamPort == 0) streamPort = SLIMPROTO_HTTP_PORT;

                // === SEEK/RESTART: thread stopping (stop/flush received) but not done yet ===
                // Must join before cold start, otherwise gapless path would be taken incorrectly.
                if (!audioThreadDone.load(std::memory_order_acquire) &&
                    !audioTestRunning.load(std::memory_order_acquire)) {
                    LOG_INFO("[Seek] Waiting for audio thread to finish...");
                    if (audioTestThread.joinable()) {
                        audioTestThread.join();
                    }
                    audioThreadDone.store(true, std::memory_order_release);
                }

                // === GAPLESS PATH: audio thread is actively playing, queue next track ===
                if (!audioThreadDone.load(std::memory_order_acquire)) {
                    LOG_INFO("[Gapless] Audio thread active, queuing next track");

                    // Pre-connect HTTP for the next track
                    auto nextHttp = std::make_shared<HttpStreamClient>();
                    if (!nextHttp->connect(streamIp, streamPort, httpRequest)) {
                        LOG_ERROR("[Gapless] Failed to pre-connect next track");
                        slimproto->sendStat(StatEvent::STMn);
                        break;
                    }

                    // Send immediate acknowledgment to LMS
                    slimproto->sendStat(StatEvent::STMc);
                    std::string respHeaders = nextHttp->getResponseHeaders();
                    slimproto->sendResp(respHeaders);
                    slimproto->sendStat(StatEvent::STMh);

                    // Store pending track for audio thread
                    {
                        std::lock_guard<std::mutex> lock(pendingMutex);
                        pendingNextTrack = std::make_shared<PendingTrack>(PendingTrack{
                            nextHttp, respHeaders,
                            cmd.format, cmd.pcmSampleRate, cmd.pcmSampleSize,
                            cmd.pcmChannels, cmd.pcmEndian
                        });
                        hasPendingTrack.store(true, std::memory_order_release);
                    }
                    break;
                }

                // === COLD START PATH: no audio thread running ===

                // Stop previous playback
                if (direttaPtr->isPlaying()) {
                    direttaPtr->stopPlayback(true);
                }

                // Join any previous audio thread
                if (audioTestThread.joinable()) {
                    audioTestThread.join();
                }

                // Connect HTTP stream
                if (!httpStream->connect(streamIp, streamPort, httpRequest)) {
                    LOG_ERROR("Failed to connect to audio stream");
                    slimproto->sendStat(StatEvent::STMn);
                    break;
                }

                // Send STAT sequence to LMS
                slimproto->sendStat(StatEvent::STMc);  // Connected
                slimproto->sendResp(httpStream->getResponseHeaders());
                slimproto->sendStat(StatEvent::STMh);  // Headers received

                // Reset elapsed time for new track
                slimproto->updateElapsed(0, 0);
                slimproto->updateStreamBytes(0);

                // Start audio decode thread
                char formatCode = cmd.format;
                char pcmRate = cmd.pcmSampleRate;
                char pcmSize = cmd.pcmSampleSize;
                char pcmChannels = cmd.pcmChannels;
                char pcmEndian = cmd.pcmEndian;
                audioTestRunning.store(true);
                audioThreadDone.store(false, std::memory_order_release);
                audioTestThread = std::thread([&httpStream, &slimproto, &audioTestRunning, &audioThreadDone, &hasPendingTrack, &pendingMutex, &pendingNextTrack, &lastStopTime, &idleTimerActive, formatCode, pcmRate, pcmSize, pcmChannels, pcmEndian, direttaPtr, &config]() {

                    // Pin the audio/decode thread (HTTP→decode→push). Prefer
                    // --cpu-decode when set; otherwise fall back to --cpu-other
                    // for backwards compatibility with v1.3.2 and earlier.
                    // When --cpu-decode is used, also raise this thread to
                    // SCHED_FIFO real-time priority — the dedicated core makes
                    // that safe.
                    {
                        auto decodeCores = parseCoreList(config.cpuDecode);
                        if (!decodeCores.empty()) {
                            pinThreadToCores(decodeCores, "Audio");
                            setRealtimePriority(g_rtPriority);
                        } else {
                            auto otherCores = parseCoreList(config.cpuOther);
                            if (!otherCores.empty()) {
                                pinThreadToCores(otherCores, "Audio");
                            }
                        }
                    }

                    bool openFailedInGapless = false;  // Track if open() failed during gapless chaining

                    // ============================================================
                    // DSD PATH — separate from PCM/FLAC
                    // ============================================================
                    if (formatCode == FORMAT_DSD) {
                      // DSD gapless chaining loop
                      char dsdPcmRate = pcmRate;
                      char dsdPcmChannels = pcmChannels;
                      bool dsdFirstTrack = true;
                      AudioFormat prevDsdFmt{};

                      while (true) {  // === DSD CHAINING LOOP ===
                        auto dsdReader = std::make_unique<DsdStreamReader>();

                        // Set raw DSD format hint from strm params (fallback for raw DSD)
                        uint32_t hintRate = sampleRateFromCode(dsdPcmRate);
                        uint32_t hintCh = (dsdPcmChannels == '2') ? 2
                                        : (dsdPcmChannels == '1') ? 1 : 2;
                        if (hintRate > 0) {
                            dsdReader->setRawDsdFormat(hintRate, hintCh);
                        }

                        slimproto->sendStat(StatEvent::STMs);

                        if (!dsdFirstTrack) {
                            slimproto->updateElapsed(0, 0);
                            slimproto->updateStreamBytes(0);
                        }

                        uint8_t httpBuf[65536];
                        uint64_t totalBytes = 0;
                        bool formatLogged = false;
                        uint64_t lastElapsedLog = 0;

                        // Planar buffer: readPlanar() fills this, sendAudio() consumes it directly.
                        // No intermediate cache — each readPlanar output is a self-contained
                        // planar chunk that must be sent as-is to preserve [L...][R...] structure.
                        //
                        // CRITICAL: Keep this small! pushDSDPlanarOptimized computes the R channel
                        // offset from the pushed size, not the input size. If the ring buffer
                        // doesn't have room for the full chunk, a partial push reads R data from
                        // the wrong position (inside L data). Small chunks avoid this by always
                        // fitting in the ring buffer's free space.
                        constexpr size_t DSD_PLANAR_BUF = 16384;  // ~2 block groups max
                        uint8_t planarBuf[DSD_PLANAR_BUF];

                        constexpr unsigned int PREBUFFER_MS = 500;
                        uint64_t pushedDsdBytes = 0;
                        bool direttaOpened = false;
                        AudioFormat audioFmt{};
                        uint32_t detectedChannels = 2;
                        uint32_t dsdBitRate = 0;
                        // Gapless DSD rate change: same play-out wait as the
                        // PCM path (see waitOldTrackPlayout there)
                        bool dsdPlayoutChecked = false;
                        auto dsdPlayoutDeadline = std::chrono::steady_clock::now();
                        uint64_t byteRateTotal = 0;


                        bool httpEof = false;
                        bool stmdSent = false;  // Gapless: send STMd once on EOF
                        bool gaplessWaitDone = false;
                        auto gaplessWaitStart = std::chrono::steady_clock::now();
                        constexpr int GAPLESS_WAIT_MS = 2000;

                        // Stall recovery: the DSD path had no timeout protection at all
                        // (unlike PCM/FLAC's pre-format FORMAT_DETECT_TIMEOUT_MS below) —
                        // a stream that connects but goes silent (TCP kept alive by
                        // keepalives, e.g. LMS relaying internet radio whose upstream
                        // hiccups without closing the socket) hung forever. Applies both
                        // before and after format detection since neither had protection.
                        constexpr int DSD_STALL_TIMEOUT_MS = 5000;
                        constexpr int DSD_MAX_RECONNECTS = 3;
                        auto lastDataTime = std::chrono::steady_clock::now();
                        int reconnectAttempts = 0;

                        while (audioTestRunning.load(std::memory_order_acquire) &&
                               (!httpEof || dsdReader->availableBytes() > 0 ||
                                !dsdReader->isFinished() ||
                                (stmdSent && !gaplessWaitDone))) {

                            // === PHASE 1: HTTP read + feed ===
                            // Flow control: don't read HTTP when internal buffer is large
                            constexpr size_t DSD_BUF_MAX = 1048576;  // 1MB max
                            bool gotData = false;
                            if (!httpEof && dsdReader->availableBytes() < DSD_BUF_MAX) {
                                if (httpStream->isConnected()) {
                                    ssize_t n = httpStream->readWithTimeout(httpBuf, sizeof(httpBuf), 2);
                                    if (n > 0) {
                                        gotData = true;
                                        totalBytes += n;
                                        slimproto->updateStreamBytes(totalBytes);
                                        dsdReader->feed(httpBuf, static_cast<size_t>(n));
                                    } else if (n < 0 || !httpStream->isConnected()) {
                                        httpEof = true;
                                        dsdReader->setEof();
                                    }
                                } else {
                                    httpEof = true;
                                    dsdReader->setEof();
                                }
                            }

                            // === STALL RECOVERY: reconnect on prolonged silence ===
                            if (gotData) {
                                lastDataTime = std::chrono::steady_clock::now();
                                reconnectAttempts = 0;
                            } else if (!httpEof && httpStream->isConnected()) {
                                auto stalledMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - lastDataTime).count();
                                if (stalledMs > DSD_STALL_TIMEOUT_MS) {
                                    if (reconnectAttempts < DSD_MAX_RECONNECTS) {
                                        ++reconnectAttempts;
                                        LOG_WARN("[Audio] DSD stream stalled " << stalledMs
                                                 << "ms, reconnecting (" << reconnectAttempts << "/"
                                                 << DSD_MAX_RECONNECTS << ")...");
                                        httpStream->disconnect();
                                        if (httpStream->reconnect()) {
                                            // Fresh HTTP response = fresh DSF/DFF container.
                                            // Recreate the reader and re-detect the format;
                                            // DirettaSync/ring buffer (direttaOpened) is untouched.
                                            dsdReader = std::make_unique<DsdStreamReader>();
                                            if (hintRate > 0) {
                                                dsdReader->setRawDsdFormat(hintRate, hintCh);
                                            }
                                            formatLogged = false;
                                            lastDataTime = std::chrono::steady_clock::now();
                                            LOG_INFO("[Audio] DSD stream reconnected");
                                        } else {
                                            LOG_WARN("[Audio] DSD reconnect attempt "
                                                     << reconnectAttempts << " failed");
                                        }
                                    } else {
                                        LOG_ERROR("[Audio] DSD stream stalled, giving up after "
                                                   << DSD_MAX_RECONNECTS << " reconnect attempts");
                                        httpEof = true;
                                        dsdReader->setEof();
                                    }
                                }
                            }

                            // === GAPLESS: send STMd as early as possible ===
                            // Send STMd as soon as HTTP EOF is detected so LMS can
                            // prepare the next track while we're still draining data.
                            if (httpEof && direttaOpened && !stmdSent) {
                                stmdSent = true;
                                gaplessWaitStart = std::chrono::steady_clock::now();
                                LOG_INFO("[Audio] DSD stream complete: " << totalBytes
                                         << " bytes received, "
                                         << pushedDsdBytes << " DSD bytes pushed");
                                slimproto->sendStat(StatEvent::STMd);
                            }

                            // === GAPLESS: stay in loop waiting for next track ===
                            // Keep the loop alive so ring buffer doesn't run empty.
                            // When pending arrives, we break and chain immediately.
                            if (stmdSent && dsdReader->availableBytes() == 0) {
                                if (hasPendingTrack.load(std::memory_order_acquire)) {
                                    LOG_INFO("[Gapless] DSD pending detected, breaking to chain");
                                    break;  // Got pending → exit loop to chain
                                }
                                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - gaplessWaitStart).count();
                                if (elapsed >= GAPLESS_WAIT_MS) {
                                    gaplessWaitDone = true;
                                    LOG_INFO("[Gapless] DSD wait timeout (" << GAPLESS_WAIT_MS << "ms), no pending track");
                                    break;  // Timeout → exit loop normally
                                }
                                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                continue;  // Stay in loop
                            }

                            // === PHASE 2: Format detection ===
                            if (!formatLogged && dsdReader->isFormatReady()) {
                                formatLogged = true;
                                const auto& fmt = dsdReader->getFormat();
                                dsdBitRate = fmt.sampleRate;
                                detectedChannels = fmt.channels;
                                byteRateTotal = (static_cast<uint64_t>(dsdBitRate) / 8) * detectedChannels;

                                audioFmt.sampleRate = dsdBitRate;
                                audioFmt.bitDepth = 1;
                                audioFmt.channels = detectedChannels;
                                audioFmt.isDSD = true;
                                audioFmt.dsdFormat = (fmt.container == DsdFormat::Container::DFF)
                                    ? AudioFormat::DSDFormat::DFF
                                    : AudioFormat::DSDFormat::DSF;
                            }

                            // === PHASE 3: Prebuffer (wait for enough raw data) ===
                            if (formatLogged && !direttaOpened) {
                                // Chained same-format: skip DirettaSync open
                                if (!dsdFirstTrack &&
                                    audioFmt.sampleRate == prevDsdFmt.sampleRate &&
                                    audioFmt.channels == prevDsdFmt.channels) {
                                    LOG_INFO("[Gapless] DSD same format, continuing ring buffer");
                                    direttaOpened = true;
                                    slimproto->sendStat(StatEvent::STMl);
                                    continue;
                                }

                                // Format change: the reopen discards what the
                                // previous track still has in the ring. Keep
                                // reading the new track until it has played out.
                                if (!dsdFirstTrack && direttaPtr->isOpen()) {
                                    auto now = std::chrono::steady_clock::now();
                                    double left = direttaPtr->getBufferedSeconds();
                                    if (!dsdPlayoutChecked || direttaPtr->isPaused()) {
                                        if (!dsdPlayoutChecked) {
                                            LOG_INFO("[Gapless] Letting the previous DSD track play out ("
                                                     << static_cast<int>(left * 1000)
                                                     << "ms buffered) before reopening");
                                        }
                                        dsdPlayoutChecked = true;
                                        dsdPlayoutDeadline = now + std::chrono::milliseconds(
                                            static_cast<int>(left * 1000) + 1000);
                                    }
                                    if (left > 0.002 && now < dsdPlayoutDeadline) {
                                        // The reader may be full and stop reading
                                        // HTTP meanwhile: that is not a stall.
                                        if (dsdReader->availableBytes() >= DSD_BUF_MAX) {
                                            lastDataTime = now;
                                        }
                                        if (!gotData) {
                                            std::this_thread::sleep_for(
                                                std::chrono::milliseconds(2));
                                        }
                                        continue;
                                    }
                                    direttaPtr->consumeRtEvents();  // the dry ring is expected
                                }

                                size_t targetBytes = static_cast<size_t>(byteRateTotal * PREBUFFER_MS / 1000);
                                // Cap to achievable level: high DSD rates (DSD256/512)
                                // need more than DSD_BUF_MAX for 500ms, but flow control
                                // prevents the internal buffer from growing beyond DSD_BUF_MAX.
                                if (targetBytes > DSD_BUF_MAX * 3 / 4) {
                                    targetBytes = DSD_BUF_MAX * 3 / 4;
                                }

                                if (dsdReader->availableBytes() >= targetBytes || httpEof) {
                                    if (dsdReader->availableBytes() == 0) continue;

                                    if (!direttaPtr->open(audioFmt)) {
                                        LOG_ERROR("[Audio] Failed to open Diretta for DSD");
                                        slimproto->sendStat(StatEvent::STMn);
                                        audioThreadDone.store(true, std::memory_order_release);
                                        return;
                                    }

                                    uint32_t prebufMs = byteRateTotal > 0
                                        ? static_cast<uint32_t>(dsdReader->availableBytes() * 1000 / byteRateTotal) : 0;
                                    LOG_INFO("[Audio] DSD pre-buffered "
                                             << dsdReader->availableBytes()
                                             << " bytes (" << prebufMs << "ms)");

                                    // Flush prebuffer: readPlanar → sendAudio directly
                                    // Respect ring buffer capacity to avoid partial pushes
                                    while (audioTestRunning.load(std::memory_order_relaxed)) {
                                        if (direttaPtr->getBufferLevel() > 0.90f) break;
                                        size_t bytes = dsdReader->readPlanar(planarBuf, DSD_PLANAR_BUF);
                                        if (bytes == 0) break;
                                        size_t numSamples = (bytes * 8) / detectedChannels;
                                        direttaPtr->sendAudio(planarBuf, numSamples);
                                        logRtEvents(direttaPtr);
                                        pushedDsdBytes += bytes;
                                    }
                                    direttaOpened = true;
                                    slimproto->sendStat(StatEvent::STMl);
                                }
                                continue;
                            }

                            // === PHASE 4: Push DSD — readPlanar directly to sendAudio ===
                            if (direttaOpened && dsdReader->availableBytes() > 0) {
                                if (direttaPtr->isPaused()) {
                                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                                } else if (direttaPtr->getBufferLevel() <= 0.95f) {
                                    size_t bytes = dsdReader->readPlanar(planarBuf, DSD_PLANAR_BUF);
                                    if (bytes > 0) {
                                        size_t numSamples = (bytes * 8) / detectedChannels;
                                        direttaPtr->sendAudio(planarBuf, numSamples);
                                        logRtEvents(direttaPtr);
                                        pushedDsdBytes += bytes;
                                    }
                                } else {
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                }
                            }

                            // === PHASE 5: Update elapsed time ===
                            if (direttaOpened && byteRateTotal > 0) {
                                uint64_t totalMs = (pushedDsdBytes * 1000) / byteRateTotal;
                                uint32_t elapsedSec = static_cast<uint32_t>(totalMs / 1000);
                                uint32_t elapsedMs = static_cast<uint32_t>(totalMs);
                                slimproto->updateElapsed(elapsedSec, elapsedMs);

                                if (elapsedSec >= lastElapsedLog + 10) {
                                    lastElapsedLog = elapsedSec;
                                    LOG_DEBUG("[Audio] DSD elapsed: " << elapsedSec << "s"
                                              << " (" << pushedDsdBytes << " bytes pushed)"
                                              << " buf=" << dsdReader->availableBytes() << "b");
                                }
                            }

                            // === PHASE 6: Anti-busy-loop ===
                            if (!gotData && dsdReader->availableBytes() == 0 && !httpEof) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }

                            if (dsdReader->hasError()) {
                                LOG_ERROR("[Audio] DSD stream reader error");
                                break;
                            }
                        }

                        // Drain + gapless wait was handled inside the main loop.
                        // dsdReader->setEof() was called when httpEof was detected.

                        // === GAPLESS CHECK: chain to next DSD track? ===
                        if (hasPendingTrack.load(std::memory_order_acquire)) {
                            std::shared_ptr<PendingTrack> next;
                            {
                                std::lock_guard<std::mutex> lock(pendingMutex);
                                next = std::move(pendingNextTrack);
                                pendingNextTrack.reset();
                                hasPendingTrack.store(false, std::memory_order_release);
                            }
                            if (next && next->formatCode == FORMAT_DSD) {
                                LOG_INFO("[Gapless] Chaining to next DSD track");
                                httpStream->disconnect();
                                httpStream = next->httpClient;
                                dsdPcmRate = next->pcmSampleRate;
                                dsdPcmChannels = next->pcmChannels;
                                prevDsdFmt = audioFmt;
                                dsdFirstTrack = false;
                                continue;  // Loop back for next DSD track
                            }
                            // Cross-format (DSD→PCM): can't chain, fall through
                            LOG_INFO("[Gapless] Cross-format transition (DSD→PCM), ending chain");
                        }

                        break;  // Exit DSD chaining loop
                      }  // end DSD chaining loop

                      // Only send STMu (track ended) on natural end, not on forced stop
                      // Sending STMu after strm-q confuses Roon into thinking the
                      // new seek stream has ended, causing it to skip to the next track
                      if (audioTestRunning.load(std::memory_order_acquire)) {
                          slimproto->sendStat(StatEvent::STMu);
                      }
                      audioThreadDone.store(true, std::memory_order_release);
                      return;
                    }

                    // ============================================================
                    // PCM/FLAC PATH with gapless chaining
                    // ============================================================
                    {
                    char curFormatCode = formatCode;
                    char curPcmRate = pcmRate;
                    char curPcmSize = pcmSize;
                    char curPcmChannels = pcmChannels;
                    char curPcmEndian = pcmEndian;
                    bool pcmFirstTrack = true;
                    AudioFormat prevAudioFmt{};

                    // Shared decode cache: persists across gapless same-format
                    // tracks so the ring buffer stays fed during transitions.
                    // When DirettaSync buffer is full (flow control), we still read
                    // HTTP and decode into this cache.
                    // Max ~3s at 1536kHz stereo = 9216K samples
                    constexpr size_t DECODE_CACHE_MAX_SAMPLES = 9216000;
                    std::vector<int32_t> decodeCache;
                    size_t decodeCachePos = 0;
                    // End (sample index into decodeCache) of the previous
                    // track's audio when chaining gaplessly. PHASE 1b decodes
                    // the next track's first frames into the shared cache
                    // before PHASE 2 detects a format change, so the format-
                    // change drain must stop here — anything past it is
                    // new-format audio for the reopened sink (issue #15).
                    size_t prevTrackCacheEnd = 0;
                    bool direttaOpened = false;
                    AudioFormat audioFmt{};
                    int detectedChannels = 2;

                    // Helper: available frames in decode cache
                    auto cacheFrames = [&]() -> size_t {
                        return (decodeCache.size() - decodeCachePos) /
                               std::max(detectedChannels, 1);
                    };
                    // Frames of the previous track still in the cache
                    auto oldFrames = [&]() -> size_t {
                        return decodeCachePos < prevTrackCacheEnd
                            ? (prevTrackCacheEnd - decodeCachePos) /
                              std::max(detectedChannels, 1)
                            : 0;
                    };

                    while (true) {  // === PCM/FLAC CHAINING LOOP ===

                    // Snapshot this track's ReplayGain once, at the top of its own
                    // iteration — NOT re-read live at every chunk like the user-volume
                    // gain below. A gapless STRM_START for the *next* track can arrive
                    // (on the Slimproto thread) and overwrite g_trackReplayGain while
                    // this iteration is still draining the *current* track's tail
                    // (the post-EOF drain loop further down); snapshotting keeps that
                    // tail — and the rest of this track's processing — on the correct
                    // gain regardless of when the next track's strm-s lands. User
                    // volume (g_userGainLeft/Right) is intentionally NOT snapshotted:
                    // a live volume change should still apply immediately mid-track.
                    uint32_t trackGainSnapshot = g_trackReplayGain.load(std::memory_order_relaxed);
                    // Same reasoning: the next track's strm-s may overwrite it
                    uint32_t outputThresholdMs =
                        g_trackOutputThresholdMs.load(std::memory_order_relaxed);

                    // Create decoder for this format
                    auto decoder = Decoder::create(curFormatCode, config.decoderBackend);
                    if (!decoder) {
                        LOG_ERROR("[Audio] Unsupported format: " << curFormatCode);
                        slimproto->sendStat(StatEvent::STMn);
                        if (pcmFirstTrack) {
                            audioThreadDone.store(true, std::memory_order_release);
                            return;
                        }
                        break;
                    }

                    // Set raw PCM format hint from strm params (for Roon etc.)
                    if (curFormatCode == FORMAT_PCM) {
                        uint32_t sr = sampleRateFromCode(curPcmRate);
                        uint32_t bd = sampleSizeFromCode(curPcmSize);
                        uint32_t ch = (curPcmChannels == '2') ? 2
                                    : (curPcmChannels == '1') ? 1 : 0;
                        bool be = (curPcmEndian == '0');
                        if (sr > 0 && bd > 0 && ch > 0) {
                            decoder->setRawPcmFormat(sr, bd, ch, be);
                        }
                    }

                    slimproto->sendStat(StatEvent::STMs);  // Stream started

                    if (!pcmFirstTrack) {
                        slimproto->updateElapsed(0, 0);
                        slimproto->updateStreamBytes(0);
                    }

                    uint8_t httpBuf[65536];
                    constexpr size_t MAX_DECODE_FRAMES = 1024;

                    int32_t decodeBuf[MAX_DECODE_FRAMES * 2];

                    // Staging buffer for prepareForSend() (ReplayGain applied at
                    // send time — see its comment). Sized to the largest single
                    // sendAudio() chunk used anywhere below: PUSH_CHUNK_FRAMES
                    // (2048, Phase 4's high-sample-rate chunk size) covers every
                    // site, since the others all cap at MAX_DECODE_FRAMES (1024).
                    constexpr size_t GAIN_STAGING_FRAMES = 2048;
                    int32_t gainStagingBuf[GAIN_STAGING_FRAMES * 2];

                    uint64_t totalBytes = 0;
                    bool formatLogged = false;
                    uint64_t lastElapsedLog = 0;

                    // Adaptive prebuffer: high sample rates (>192kHz) need more margin
                    // because LMS streams at ~1x real-time at these rates
                    constexpr unsigned int PREBUFFER_MS_NORMAL = 500;
                    constexpr unsigned int PREBUFFER_MS_HIGHRATE = 3000;
                    unsigned int prebufferMs = PREBUFFER_MS_NORMAL;
                    uint64_t pushedFrames = 0;  // Frames actually sent to DirettaSync

                    // DoP (DSD over PCM) detection — Roon sends DSD as DoP
                    bool dopDetected = false;

                    bool httpEof = false;
                    bool stmdSent = false;  // Gapless: send STMd once on EOF
                    // Stall safety net: if the stream connects but never yields a
                    // decodable format within this window, LMS/the CDN has stalled
                    // the HTTP stream (observed after rapid seeks). Bail out and let
                    // LMS re-drive us instead of spinning here forever — which would
                    // freeze playback until a manual service restart.
                    constexpr int FORMAT_DETECT_TIMEOUT_MS = 10000;
                    auto formatDetectStart = std::chrono::steady_clock::now();
                    uint64_t formatDetectStartBytes = 0;

                    // Mid-stream stall recovery: the safety net above only covers a
                    // stall BEFORE the format is known. Once playback has started, a
                    // stream that stays connected (keepalive) but goes silent — e.g.
                    // LMS relaying internet radio whose upstream hiccups without
                    // closing the socket — hung forever with no recovery. Reconnect
                    // with the same LMS-provided request instead.
                    constexpr int MIDSTREAM_STALL_TIMEOUT_MS = 5000;
                    constexpr int MIDSTREAM_MAX_RECONNECTS = 3;
                    // Some sources legitimately deliver in bursts with gaps longer
                    // than MIDSTREAM_STALL_TIMEOUT_MS between HTTP reads (observed
                    // with BBC iPlayer via Lyrion's plugin relay) while decodeCache
                    // and the ring still hold many seconds of already-decoded audio.
                    // Reconnecting on raw byte-arrival timing alone false-positives
                    // on those gaps and needlessly recreates the decoder, causing an
                    // audible click per gap. Only actually reconnect once the buffered
                    // audio is genuinely running low, regardless of how long the HTTP
                    // side has been quiet.
                    constexpr double MIDSTREAM_STALL_MIN_CACHE_SEC = 3.0;
                    auto lastDataTime = std::chrono::steady_clock::now();
                    int reconnectAttempts = 0;
                    // Set true right after a reconnect that recreated the decoder, so
                    // Phase 2's gapless-transition comparison (below) is skipped once:
                    // this is still the same logical track, not a new chained one.
                    bool skipGaplessCompareOnRedetect = false;

                    // Gapless format change: the reopen closes the SDK (rate
                    // change) or clears the ring, discarding whatever the old
                    // track still has buffered — up to the whole ring (6 s and
                    // more at high rates, or a large --pcm-buffer-seconds).
                    // PHASE 3 keeps reading and decoding the new track but holds
                    // the reopen until the old track has played out.
                    bool waitOldTrackPlayout = false;
                    auto oldTrackPlayoutDeadline = std::chrono::steady_clock::now();

                    while (audioTestRunning.load(std::memory_order_acquire) &&
                           (!httpEof || cacheFrames() > 0)) {

                        // ========== PHASE 1a: HTTP read ==========
                        // Read HTTP data and feed to decoder when cache has space.
                        bool gotData = false;
                        size_t cacheSamples = decodeCache.size() - decodeCachePos;
                        if (cacheSamples < DECODE_CACHE_MAX_SAMPLES && !httpEof) {
                            if (httpStream->isConnected()) {
                                ssize_t n = httpStream->readWithTimeout(
                                    httpBuf, sizeof(httpBuf), 2);
                                if (n > 0) {
                                    gotData = true;
                                    totalBytes += n;
                                    slimproto->updateStreamBytes(totalBytes);
                                    decoder->feed(httpBuf, static_cast<size_t>(n));
                                } else if (n < 0 || !httpStream->isConnected()) {
                                    httpEof = true;
                                    decoder->setEof();
                                }
                            } else {
                                httpEof = true;
                                decoder->setEof();
                            }
                        }

                        // === GAPLESS: send STMd as early as possible ===
                        if (httpEof && direttaOpened && !stmdSent) {
                            stmdSent = true;
                            if (decoder->isFormatReady()) {
                                auto fmt = decoder->getFormat();
                                uint64_t decoded = decoder->getDecodedSamples();
                                uint32_t elapsedSec = fmt.sampleRate > 0
                                    ? static_cast<uint32_t>(decoded / fmt.sampleRate) : 0;
                                LOG_INFO("[Audio] Stream complete: " << totalBytes
                                         << " bytes received, " << decoded
                                         << " frames decoded (" << elapsedSec << "s)");
                            } else {
                                LOG_INFO("[Audio] Stream ended (" << totalBytes
                                         << " bytes received)");
                            }
                            slimproto->sendStat(StatEvent::STMd);
                        }

                        // ========== Stall safety net ==========
                        // Connected but no decodable format within the timeout →
                        // the stream is dead (LMS/CDN stall, seen after rapid
                        // seeks). Abort cleanly so the next strm-s cold-starts
                        // fresh, instead of spinning forever (which freezes
                        // playback until a manual service restart).
                        if (!formatLogged &&
                            std::chrono::steady_clock::now() - formatDetectStart >
                                std::chrono::milliseconds(FORMAT_DETECT_TIMEOUT_MS)) {
                            LOG_WARN("[Audio] Stream stalled: no decodable format within "
                                     << (FORMAT_DETECT_TIMEOUT_MS / 1000) << "s of connect ("
                                     << (totalBytes - formatDetectStartBytes)
                                     << " bytes received) — aborting to recover");
                            slimproto->sendStat(StatEvent::STMn);
                            httpStream->disconnect();
                            {
                                std::lock_guard<std::mutex> lock(pendingMutex);
                                pendingNextTrack.reset();
                                hasPendingTrack.store(false, std::memory_order_release);
                            }
                            // LMS may not follow up on STMn: start the idle release
                            // timer so the SDK doesn't hold the target on silence
                            // until the user presses something.
                            lastStopTime = std::chrono::steady_clock::now();
                            idleTimerActive.store(true, std::memory_order_release);
                            audioThreadDone.store(true, std::memory_order_release);
                            return;
                        }

                        // ========== Mid-stream stall recovery ==========
                        // A reconnect that recreated the decoder clears formatLogged.
                        // Keep retrying from here while that re-detection gets no
                        // data; once attempts run out, the format safety net above
                        // does the clean abort.
                        if (formatLogged ||
                            (reconnectAttempts > 0 &&
                             reconnectAttempts < MIDSTREAM_MAX_RECONNECTS)) {
                            if (gotData) {
                                lastDataTime = std::chrono::steady_clock::now();
                                reconnectAttempts = 0;
                            } else if (!httpEof && httpStream->isConnected()) {
                                auto stalledMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - lastDataTime).count();
                                double bufferedSec = 0.0;
                                if (stalledMs > MIDSTREAM_STALL_TIMEOUT_MS) {
                                    bufferedSec = audioFmt.sampleRate > 0
                                        ? static_cast<double>(cacheFrames()) / audioFmt.sampleRate
                                        : 0.0;
                                    if (direttaOpened) {
                                        bufferedSec += direttaPtr->getBufferedSeconds();
                                    }
                                }
                                if (stalledMs > MIDSTREAM_STALL_TIMEOUT_MS &&
                                    bufferedSec <= MIDSTREAM_STALL_MIN_CACHE_SEC) {
                                    if (reconnectAttempts < MIDSTREAM_MAX_RECONNECTS) {
                                        ++reconnectAttempts;
                                        LOG_WARN("[Audio] Stream stalled " << stalledMs
                                                 << "ms, reconnecting (" << reconnectAttempts << "/"
                                                 << MIDSTREAM_MAX_RECONNECTS << ")...");
                                        httpStream->disconnect();
                                        if (httpStream->reconnect()) {
                                            if (curFormatCode == FORMAT_PCM) {
                                                // Raw PCM has no container to reparse —
                                                // keep feeding the same decoder, just
                                                // resume the byte stream.
                                            } else {
                                                // Compressed container (FLAC/MP3/OGG/AAC):
                                                // the reconnected response starts a fresh
                                                // container the existing decoder's
                                                // mid-stream state can't parse. Recreate
                                                // it and re-detect the format.
                                                auto freshDecoder = Decoder::create(
                                                    curFormatCode, config.decoderBackend);
                                                if (freshDecoder) {
                                                    decoder = std::move(freshDecoder);
                                                    formatLogged = false;
                                                    formatDetectStart = std::chrono::steady_clock::now();
                                                    formatDetectStartBytes = totalBytes;
                                                    skipGaplessCompareOnRedetect = true;
                                                } else {
                                                    LOG_ERROR("[Audio] Failed to recreate "
                                                              "decoder after reconnect");
                                                    httpEof = true;
                                                    decoder->setEof();
                                                }
                                            }
                                            lastDataTime = std::chrono::steady_clock::now();
                                            LOG_INFO("[Audio] Stream reconnected");
                                        } else {
                                            LOG_WARN("[Audio] Reconnect attempt "
                                                     << reconnectAttempts << " failed");
                                        }
                                    } else {
                                        LOG_ERROR("[Audio] Stream stalled, giving up after "
                                                   << MIDSTREAM_MAX_RECONNECTS << " reconnect attempts");
                                        httpEof = true;
                                        decoder->setEof();
                                    }
                                }
                            }
                        }

                        // ========== PHASE 1b: Drain decoder into cache ==========
                        // Always drain, even after httpEof — decoder may have
                        // buffered data from previous feed() calls.
                        if (decodeCache.size() - decodeCachePos <
                            DECODE_CACHE_MAX_SAMPLES) {
                            while (true) {
                                size_t frames = decoder->readDecoded(
                                    decodeBuf, MAX_DECODE_FRAMES);
                                if (frames == 0) break;
                                // ReplayGain (if enabled) is applied at send time in
                                // prepareForSend() instead of here — see its comment.
                                decodeCache.insert(decodeCache.end(), decodeBuf,
                                    decodeBuf + frames * detectedChannels);
                            }
                        }

                        // ========== PHASE 2: Format detection ==========
                        if (!formatLogged && decoder->isFormatReady()) {
                            formatLogged = true;
                            auto fmt = decoder->getFormat();
                            LOG_INFO("[Audio] Decoding: " << fmt.sampleRate << " Hz, "
                                     << fmt.bitDepth << "-bit, " << fmt.channels << " ch");

                            // Gapless continuation: DirettaSync already open
                            // from previous track via shared cache. Skipped when
                            // re-detecting after a mid-stream reconnect — that's
                            // still the same logical track, not a gapless
                            // transition, so no STMl resend / cache drain.
                            if (direttaOpened && !pcmFirstTrack && !skipGaplessCompareOnRedetect) {
                                bool sameFormat =
                                    (fmt.sampleRate == audioFmt.sampleRate &&
                                     fmt.channels == audioFmt.channels);
                                if (sameFormat) {
                                    LOG_INFO("[Gapless] PCM same format, "
                                        "continuing ring buffer (shared cache: "
                                        << cacheFrames() << " frames)");
                                    direttaPtr->setS24PackModeHint(
                                        DirettaRingBuffer::S24PackMode::MsbAligned);
                                    slimproto->sendStat(StatEvent::STMl);
                                } else {
                                    // Format change — drain old cache (old
                                    // format), then Phase 3 will reopen
                                    LOG_INFO("[Gapless] Format change ("
                                        << audioFmt.sampleRate << "/"
                                        << audioFmt.channels << " -> "
                                        << fmt.sampleRate << "/"
                                        << fmt.channels << "), draining "
                                        << oldFrames() << " old frames");
                                    while (oldFrames() > 0 &&
                                           audioTestRunning.load(
                                               std::memory_order_acquire)) {
                                        if (direttaPtr->getBufferLevel() > 0.95f) {
                                            std::this_thread::sleep_for(
                                                std::chrono::milliseconds(1));
                                            continue;
                                        }
                                        size_t push = std::min(oldFrames(),
                                                               MAX_DECODE_FRAMES);
                                        const int32_t* sendPtr = prepareForSend(
                                            decodeCache.data() + decodeCachePos, push,
                                            detectedChannels, gainStagingBuf,
                                            GAIN_STAGING_FRAMES, config.enableReplayGain,
                                            trackGainSnapshot);
                                        size_t written = direttaPtr->sendAudio(
                                            reinterpret_cast<const uint8_t*>(sendPtr),
                                            push);
                                        logRtEvents(direttaPtr);
                                        size_t fw = written /
                                            (sizeof(int32_t) * detectedChannels);
                                        if (fw == 0) {
                                            // Refused (pause/stop in progress): don't spin
                                            std::this_thread::sleep_for(
                                                std::chrono::milliseconds(1));
                                            continue;
                                        }
                                        decodeCachePos += fw * detectedChannels;
                                    }
                                    direttaOpened = false;
                                    if (direttaPtr->isOpen()) {
                                        double left = direttaPtr->getBufferedSeconds();
                                        waitOldTrackPlayout = true;
                                        oldTrackPlayoutDeadline =
                                            std::chrono::steady_clock::now() +
                                            std::chrono::milliseconds(
                                                static_cast<int>(left * 1000) + 1000);
                                        LOG_INFO("[Gapless] Letting the previous track play out ("
                                                 << static_cast<int>(left * 1000)
                                                 << "ms buffered) before reopening");
                                    }
                                }
                            }
                            skipGaplessCompareOnRedetect = false;

                            detectedChannels = fmt.channels;
                            audioFmt.sampleRate = fmt.sampleRate;
                            audioFmt.bitDepth = (fmt.bitDepth <= 24) ? 24 : 32;
                            audioFmt.channels = fmt.channels;
                            // Reset per track (audioFmt persists across gapless
                            // tracks); DoP detection in PHASE 3 re-sets it.
                            audioFmt.isDoP = false;
                            audioFmt.isCompressed = (curFormatCode == FORMAT_FLAC ||
                                                     curFormatCode == FORMAT_MP3 ||
                                                     curFormatCode == FORMAT_OGG ||
                                                     curFormatCode == FORMAT_AAC);
                            // Adapt prebuffer for high sample rates, and never
                            // start below the threshold LMS asked for
                            prebufferMs = (fmt.sampleRate > DirettaBuffer::HIGHRATE_THRESHOLD)
                                ? PREBUFFER_MS_HIGHRATE : PREBUFFER_MS_NORMAL;
                            audioFmt.minPrefillMs = outputThresholdMs;
                            if (outputThresholdMs > prebufferMs) {
                                prebufferMs = outputThresholdMs;
                                LOG_INFO("[Audio] Start threshold from LMS: "
                                         << outputThresholdMs << "ms");
                            }
                        }

                        // ========== PHASE 3: Prebuffer phase ==========
                        if (formatLogged && !direttaOpened) {
                            // Chained same-format: skip DirettaSync open
                            if (!pcmFirstTrack &&
                                audioFmt.sampleRate == prevAudioFmt.sampleRate &&
                                audioFmt.bitDepth == prevAudioFmt.bitDepth &&
                                audioFmt.channels == prevAudioFmt.channels &&
                                audioFmt.isDSD == prevAudioFmt.isDSD) {
                                LOG_INFO("[Gapless] PCM same format, continuing ring buffer");
                                direttaPtr->setS24PackModeHint(
                                    DirettaRingBuffer::S24PackMode::MsbAligned);
                                direttaOpened = true;
                                slimproto->sendStat(StatEvent::STMl);
                                continue;
                            }

                            auto fmt = decoder->getFormat();
                            size_t targetFrames = static_cast<size_t>(
                                fmt.sampleRate) * prebufferMs / 1000;
                            if (waitOldTrackPlayout) {
                                // Stop ~10 ms before the ring runs dry: the
                                // stopPlayback(false) below fades that last bit
                                // out into silence, with no underrun. A pause
                                // stops the clock, so the deadline moves with it.
                                auto now = std::chrono::steady_clock::now();
                                double left = direttaPtr->getBufferedSeconds();
                                if (direttaPtr->isPaused()) {
                                    oldTrackPlayoutDeadline = now + std::chrono::milliseconds(
                                        static_cast<int>(left * 1000) + 1000);
                                }
                                if (left > 0.010 &&
                                    now < oldTrackPlayoutDeadline) {
                                    if (!gotData) {
                                        std::this_thread::sleep_for(
                                            std::chrono::milliseconds(2));
                                    }
                                    continue;  // keep reading the new track meanwhile
                                }
                                waitOldTrackPlayout = false;
                                // Same clean stop as a user stop followed by a
                                // track in another format: fade + silence, then
                                // open() below reconfigures.
                                if (direttaPtr->isPlaying()) {
                                    direttaPtr->stopPlayback(false);
                                }
                                direttaPtr->consumeRtEvents();
                                LOG_DEBUG("[Gapless] Previous track played out, reopening");
                            }
                            if (cacheFrames() >= targetFrames || httpEof) {
                                size_t prebufFrames = cacheFrames();
                                if (prebufFrames == 0) continue;

                                // Detect DoP (DSD over PCM) — Roon sends
                                // DSD as DoP with format code 'p'
                                if (!dopDetected && cacheFrames() >= 32) {
                                    const int32_t* samples =
                                        decodeCache.data() + decodeCachePos;
                                    // Debug: dump first 8 marker bytes
                                    {
                                        std::ostringstream oss;
                                        oss << "[Audio] DoP probe markers:";
                                        size_t n = std::min(cacheFrames(),
                                                            size_t(8));
                                        for (size_t k = 0; k < n; k++) {
                                            uint8_t m = static_cast<uint8_t>(
                                                (samples[k * detectedChannels]
                                                 >> 24) & 0xFF);
                                            oss << " 0x" << std::hex
                                                << std::setfill('0')
                                                << std::setw(2)
                                                << static_cast<int>(m);
                                        }
                                        oss << std::dec;
                                        LOG_DEBUG(oss.str());
                                    }
                                    if (detectDoP(samples, cacheFrames(),
                                                  detectedChannels)) {
                                        dopDetected = true;
                                        // DoP passthrough: treat as 24-bit PCM.
                                        // The Diretta Target receives intact DoP
                                        // frames via ALSA and forwards them to the
                                        // DAC. Matches squeeze2upnp→DirettaRendererUPnP
                                        // which also passes DoP as PCM (isDSD=false).
                                        audioFmt.isDSD = false;
                                        audioFmt.bitDepth = 24;
                                        audioFmt.isDoP = true;  // emit DoP silence, not 0x00
                                        LOG_INFO("[Audio] DoP detected — passthrough as 24-bit PCM, "
                                            << detectedChannels << " ch, "
                                            << audioFmt.sampleRate << " Hz carrier");
                                    }
                                }

                                if (!direttaPtr->open(audioFmt)) {
                                    LOG_ERROR("[Audio] Failed to open Diretta output");
                                    slimproto->sendStat(StatEvent::STMn);
                                    direttaOpened = false;
                                    openFailedInGapless = true;  // Prevent STMu after loop exit
                                    if (pcmFirstTrack) {
                                        audioThreadDone.store(true, std::memory_order_release);
                                        return;
                                    }
                                    break;
                                }
                                // Set S24 pack mode hint AFTER open() — open()
                                // calls clear() which resets the hint. Our decoders
                                // always output MSB-aligned int32_t samples.
                                // DoP passthrough also uses this (24-bit PCM mode).
                                direttaPtr->setS24PackModeHint(
                                    DirettaRingBuffer::S24PackMode::MsbAligned);

                                uint32_t prebufMs = static_cast<uint32_t>(
                                    prebufFrames * 1000 / fmt.sampleRate);
                                LOG_INFO("[Audio] Pre-buffered " << prebufFrames
                                         << " frames (" << prebufMs << "ms)");

                                // Flush prebuffer — stop when ring buffer is full
                                const int32_t* ptr = decodeCache.data() + decodeCachePos;
                                size_t remaining = prebufFrames;
                                size_t actualPushed = 0;
                                while (remaining > 0 &&
                                       audioTestRunning.load(std::memory_order_relaxed)) {
                                    if (direttaPtr->getBufferLevel() > 0.95f) break;
                                    size_t chunk = std::min(remaining, MAX_DECODE_FRAMES);
                                    const int32_t* sendPtr = prepareForSend(
                                        ptr, chunk, detectedChannels, gainStagingBuf,
                                        GAIN_STAGING_FRAMES, config.enableReplayGain,
                                        trackGainSnapshot);
                                    size_t written = direttaPtr->sendAudio(
                                        reinterpret_cast<const uint8_t*>(sendPtr),
                                        chunk);
                                    logRtEvents(direttaPtr);
                                    size_t framesWritten = written /
                                        (sizeof(int32_t) * detectedChannels);
                                    if (framesWritten == 0) break;
                                    ptr += framesWritten * detectedChannels;
                                    remaining -= framesWritten;
                                    actualPushed += framesWritten;
                                }
                                decodeCachePos += actualPushed * detectedChannels;
                                pushedFrames += actualPushed;
                                direttaOpened = true;
                                slimproto->sendStat(StatEvent::STMl);
                            }
                            continue;  // Stay in prebuffer mode
                        }

                        // ========== PHASE 4: Push from cache to DirettaSync ==========
                        // High sample rates (176.4kHz DoP, 192kHz+) need multi-chunk
                        // push per iteration to avoid underruns.  Normal rates use
                        // a single push like v1.2.0.
                        if (direttaOpened && cacheFrames() > 0) {
                            if (direttaPtr->isPaused()) {
                                std::this_thread::sleep_for(
                                    std::chrono::milliseconds(100));
                            } else if (direttaPtr->getBufferLevel() <= 0.95f) {
                                bool highRate = audioFmt.sampleRate >
                                    DirettaBuffer::HIGHRATE_THRESHOLD;
                                constexpr size_t PUSH_CHUNK_FRAMES = 2048;
                                size_t maxPerIter = highRate
                                    ? PUSH_CHUNK_FRAMES * 4
                                    : MAX_DECODE_FRAMES;
                                size_t chunkSize = highRate
                                    ? PUSH_CHUNK_FRAMES
                                    : MAX_DECODE_FRAMES;
                                size_t pushed = 0;
                                while (cacheFrames() > 0 &&
                                       pushed < maxPerIter &&
                                       direttaPtr->getBufferLevel() <= 0.95f) {
                                    size_t push = std::min(cacheFrames(),
                                                           chunkSize);
                                    const int32_t* sendPtr = prepareForSend(
                                        decodeCache.data() + decodeCachePos, push,
                                        detectedChannels, gainStagingBuf,
                                        GAIN_STAGING_FRAMES, config.enableReplayGain,
                                        trackGainSnapshot);
                                    size_t written = direttaPtr->sendAudio(
                                        reinterpret_cast<const uint8_t*>(sendPtr),
                                        push);
                                    logRtEvents(direttaPtr);
                                    size_t framesWritten = written /
                                        (sizeof(int32_t) * detectedChannels);
                                    if (framesWritten == 0) break;
                                    decodeCachePos += framesWritten * detectedChannels;
                                    pushedFrames += framesWritten;
                                    pushed += framesWritten;
                                }
                                // Nothing accepted although the ring has room:
                                // DirettaSync is refusing input (pause or stop
                                // in progress, target offline). Yield instead of
                                // looping straight back: this thread can be
                                // SCHED_FIFO (--cpu-decode), and with a full
                                // cache the HTTP read below doesn't wait either,
                                // so it spun at 100% and starved the Slimproto
                                // thread on the same core — the pause command
                                // then took effect only once the ring ran dry
                                // (v1.4.38, Viking: --cpu-decode 2 --cpu-other 2).
                                if (pushed == 0) {
                                    std::this_thread::sleep_for(
                                        std::chrono::milliseconds(1));
                                }
                            } else {
                                // Buffer full - sleep briefly, then loop back
                                // to read more HTTP (keeps TCP pipeline flowing)
                                std::this_thread::sleep_for(
                                    std::chrono::milliseconds(1));
                            }
                        }

                        // ========== PHASE 5: Update elapsed time ==========
                        if (direttaOpened && decoder->isFormatReady()) {
                            auto fmt = decoder->getFormat();
                            uint32_t elapsedRate = fmt.sampleRate;
                            if (elapsedRate > 0) {
                                uint64_t totalMs = pushedFrames * 1000 / elapsedRate;
                                uint32_t elapsedSec = static_cast<uint32_t>(totalMs / 1000);
                                uint32_t elapsedMs = static_cast<uint32_t>(totalMs);
                                slimproto->updateElapsed(elapsedSec, elapsedMs);

                                if (elapsedSec >= lastElapsedLog + 10) {
                                    lastElapsedLog = elapsedSec;
                                    uint32_t totalSec = fmt.totalSamples > 0
                                        ? static_cast<uint32_t>(
                                            fmt.totalSamples / fmt.sampleRate) : 0;
                                    LOG_DEBUG("[Audio] Elapsed: " << elapsedSec << "s"
                                        << (totalSec > 0
                                            ? " / " + std::to_string(totalSec) + "s" : "")
                                        << " (" << pushedFrames << " pushed)"
                                        << " cache=" << cacheFrames() << "f");
                                }
                            }
                        }

                        // ========== PHASE 6: Compact cache ==========
                        // Periodically remove consumed samples to prevent
                        // unbounded growth. Higher threshold = fewer compactions
                        // = fewer memory stalls (vector::erase is O(n))
                        if (decodeCachePos > 500000) {
                            decodeCache.erase(decodeCache.begin(),
                                decodeCache.begin() + decodeCachePos);
                            prevTrackCacheEnd -= std::min(prevTrackCacheEnd,
                                                          decodeCachePos);
                            decodeCachePos = 0;
                        }

                        // ========== PHASE 7: Anti-busy-loop ==========
                        if (!gotData && cacheFrames() == 0 && !httpEof) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }

                        if (decoder->hasError()) {
                            LOG_ERROR("[Audio] Decoder error");
                            break;
                        }
                    }

                    // STMd was already sent in the main loop when HTTP EOF was detected
                    decoder->setEof();

                    // Drain: decoder may have remaining frames after HTTP EOF
                    while (!decoder->isFinished() && !decoder->hasError() &&
                           audioTestRunning.load(std::memory_order_acquire)) {
                        size_t frames = decoder->readDecoded(decodeBuf, MAX_DECODE_FRAMES);
                        if (frames == 0) break;
                        // ReplayGain (if enabled) is applied at send time in
                        // prepareForSend() instead of here — see its comment.
                        decodeCache.insert(decodeCache.end(), decodeBuf,
                            decodeBuf + frames * detectedChannels);
                    }

                    // === GAPLESS: check if next track is already queued ===
                    // If gapless is pending, skip cache-to-ring drain — the
                    // shared cache keeps feeding the ring buffer seamlessly
                    // during the decoder switch for the next track.
                    bool gaplessPending = hasPendingTrack.load(std::memory_order_acquire);

                    if (!gaplessPending) {
                        // No gapless yet — drain cache to ring buffer
                        while (direttaOpened && cacheFrames() > 0 &&
                               audioTestRunning.load(std::memory_order_acquire)) {
                            while (audioTestRunning.load(std::memory_order_acquire)) {
                                if (direttaPtr->isPaused()) {
                                    std::this_thread::sleep_for(
                                        std::chrono::milliseconds(100));
                                    continue;
                                }
                                if (direttaPtr->getBufferLevel() > 0.95f) {
                                    std::unique_lock<std::mutex> lock(
                                        direttaPtr->getFlowMutex());
                                    direttaPtr->waitForSpace(lock,
                                        std::chrono::milliseconds(5));
                                    continue;
                                }
                                break;
                            }
                            // Bail out if target was released (e.g. inactivity
                            // auto-release) — sendAudio would return 0 forever,
                            // turning the drain loop into a 100% CPU spin.
                            if (!direttaPtr->isOpen()) {
                                LOG_INFO("[Gapless] Target released during drain, aborting");
                                break;
                            }
                            size_t push = std::min(cacheFrames(), MAX_DECODE_FRAMES);
                            const int32_t* sendPtr = prepareForSend(
                                decodeCache.data() + decodeCachePos, push,
                                detectedChannels, gainStagingBuf,
                                GAIN_STAGING_FRAMES, config.enableReplayGain,
                                trackGainSnapshot);
                            size_t written = direttaPtr->sendAudio(
                                reinterpret_cast<const uint8_t*>(sendPtr),
                                push);
                            logRtEvents(direttaPtr);
                            size_t framesWritten = written /
                                (sizeof(int32_t) * detectedChannels);
                            if (framesWritten == 0) {
                                std::this_thread::sleep_for(
                                    std::chrono::milliseconds(5));
                                continue;
                            }
                            decodeCachePos += framesWritten * detectedChannels;
                            pushedFrames += framesWritten;

                            // Update elapsed during drain
                            if (decoder->isFormatReady()) {
                                auto fmt = decoder->getFormat();
                                uint32_t elapsedRate = fmt.sampleRate;
                                if (elapsedRate > 0) {
                                    uint64_t totalMs = pushedFrames * 1000 / elapsedRate;
                                    uint32_t elapsedSec = static_cast<uint32_t>(totalMs / 1000);
                                    uint32_t elapsedMs = static_cast<uint32_t>(totalMs);
                                    slimproto->updateElapsed(elapsedSec, elapsedMs);
                                }
                            }
                        }

                        // Wait for LMS/Roon to send next strm-s
                        if (!hasPendingTrack.load(std::memory_order_acquire) &&
                            audioTestRunning.load(std::memory_order_acquire)) {
                            LOG_DEBUG("[Gapless] PCM: waiting for next track...");
                            // Wait for the next track while the ring plays out.
                            // The ring can hold many seconds (3 s, 6 s at high
                            // rates, more with --pcm-buffer-seconds): stopping
                            // after a fixed 2 s cut that much off the end of
                            // the last track (masakik, v1.4.34). Stop only once
                            // it is nearly empty; the deadline is a safety net,
                            // pushed back while paused.
                            constexpr double END_PLAYOUT_LEFT_SEC = 0.010;
                            auto now = std::chrono::steady_clock::now();
                            double left = direttaOpened ? direttaPtr->getBufferedSeconds() : 0.0;
                            auto deadline = now + std::chrono::milliseconds(
                                static_cast<int>(left * 1000) + 2000);
                            while (!hasPendingTrack.load(std::memory_order_acquire) &&
                                   audioTestRunning.load(std::memory_order_acquire) &&
                                   direttaOpened && direttaPtr->isOpen()) {
                                now = std::chrono::steady_clock::now();
                                left = direttaPtr->getBufferedSeconds();
                                if (direttaPtr->isPaused()) {
                                    deadline = now + std::chrono::milliseconds(
                                        static_cast<int>(left * 1000) + 2000);
                                }
                                if (left <= END_PLAYOUT_LEFT_SEC || now >= deadline) break;
                                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                            }

                            // No next track arrived — stop playback gracefully
                            // just BEFORE the ring buffer runs dry, so there is
                            // no underrun: Roon interprets underruns as errors
                            // and won't start the next track.
                            if (!hasPendingTrack.load(std::memory_order_acquire) &&
                                audioTestRunning.load(std::memory_order_acquire)) {
                                LOG_INFO("[Gapless] No next track — stopping playback cleanly");
                                if (direttaOpened) {
                                    direttaPtr->stopPlayback(false);
                                }
                            }
                        }
                    } else {
                        LOG_INFO("[Gapless] Next track pending, keeping "
                                 << cacheFrames() << " frames in shared cache");
                    }

                    // === GAPLESS CHECK: chain to next PCM/FLAC track? ===
                    if (hasPendingTrack.load(std::memory_order_acquire)) {
                        std::shared_ptr<PendingTrack> next;
                        {
                            std::lock_guard<std::mutex> lock(pendingMutex);
                            next = std::move(pendingNextTrack);
                            pendingNextTrack.reset();
                            hasPendingTrack.store(false, std::memory_order_release);
                        }
                        if (next && next->formatCode != FORMAT_DSD) {
                            LOG_INFO("[Gapless] Chaining to next PCM/FLAC track");
                            httpStream->disconnect();
                            httpStream = next->httpClient;
                            curFormatCode = next->formatCode;
                            curPcmRate = next->pcmSampleRate;
                            curPcmSize = next->pcmSampleSize;
                            curPcmChannels = next->pcmChannels;
                            curPcmEndian = next->pcmEndian;
                            prevAudioFmt = audioFmt;
                            pcmFirstTrack = false;
                            // Compact shared cache (remove consumed portion)
                            if (decodeCachePos > 0) {
                                decodeCache.erase(decodeCache.begin(),
                                    decodeCache.begin() + decodeCachePos);
                                decodeCachePos = 0;
                            }
                            prevTrackCacheEnd = decodeCache.size();
                            continue;  // Loop back for next PCM/FLAC track
                        }
                        // Cross-format (PCM→DSD): can't chain
                        LOG_INFO("[Gapless] Cross-format transition (PCM→DSD), ending chain");
                    }

                    break;  // Exit PCM/FLAC chaining loop
                    }  // end PCM/FLAC chaining loop
                    }  // end PCM/FLAC scope

                    // Only send STMu (track ended) on natural end, not on forced stop
                    // Sending STMu after strm-q confuses Roon into thinking the
                    // new seek stream has ended, causing it to skip to the next track
                    // Also skip STMu if open() failed during gapless (STMn already sent) —
                    // otherwise LMS sees STMn+STMu and skips to the next track prematurely
                    if (audioTestRunning.load(std::memory_order_acquire) && !openFailedInGapless) {
                        slimproto->sendStat(StatEvent::STMu);
                    }
                    audioThreadDone.store(true, std::memory_order_release);
                });
                break;
            }

            case STRM_STOP:
                LOG_INFO("Stream stop requested");
                // Clear any pending gapless track
                {
                    std::lock_guard<std::mutex> lock(pendingMutex);
                    pendingNextTrack.reset();
                    hasPendingTrack.store(false, std::memory_order_release);
                }
                audioTestRunning.store(false);
                httpStream->disconnect();
                if (direttaPtr->isPlaying()) direttaPtr->stopPlayback(true);
                slimproto->sendStat(StatEvent::STMf);  // Flushed
                // Start idle release timer
                lastStopTime = std::chrono::steady_clock::now();
                idleTimerActive.store(true, std::memory_order_release);
                break;

            case STRM_PAUSE:
                LOG_INFO("Pause requested");
                direttaPtr->pausePlayback();
                slimproto->sendStat(StatEvent::STMp);
                break;

            case STRM_UNPAUSE:
                LOG_INFO("Unpause requested");
                direttaPtr->resumePlayback();
                slimproto->sendStat(StatEvent::STMr);
                break;

            case STRM_FLUSH:
                LOG_INFO("Flush requested");
                // Clear any pending gapless track
                {
                    std::lock_guard<std::mutex> lock(pendingMutex);
                    pendingNextTrack.reset();
                    hasPendingTrack.store(false, std::memory_order_release);
                }
                audioTestRunning.store(false);
                httpStream->disconnect();
                if (direttaPtr->isPlaying()) direttaPtr->stopPlayback(true);
                slimproto->sendStat(StatEvent::STMf);
                // Start idle release timer
                lastStopTime = std::chrono::steady_clock::now();
                idleTimerActive.store(true, std::memory_order_release);
                break;

            default:
                break;
        }
    });

    slimproto->onVolume([&config](uint32_t gainL, uint32_t gainR, bool dvc) {
        if (!config.enableReplayGain || !dvc) {
            // Feature off, or LMS isn't asking for digital volume control
            // (dvc=0 — e.g. user has LMS set to analog/hardware volume) —
            // leave the stored gain at unity so applyReplayGain() only ever
            // reflects the per-track ReplayGain in that case.
            g_userGainLeft.store(GAIN_Q16_UNITY, std::memory_order_relaxed);
            g_userGainRight.store(GAIN_Q16_UNITY, std::memory_order_relaxed);
            LOG_DEBUG("Volume: L=0x" << std::hex << gainL << " R=0x" << gainR
                      << std::dec << " dvc=" << (dvc ? "1" : "0")
                      << (config.enableReplayGain ? " (ignored, dvc not set)"
                                                   : " (ignored - bit-perfect)"));
            return;
        }
        g_userGainLeft.store(gainL, std::memory_order_relaxed);
        g_userGainRight.store(gainR, std::memory_order_relaxed);
        LOG_DEBUG("[ReplayGain] User volume: L=0x" << std::hex << gainL
                  << " R=0x" << gainR << std::dec);
    });

    // Helper: stop audio thread and wait for it to finish
    auto stopAudioThread = [&]() {
        audioTestRunning.store(false);
        httpStream->disconnect();
        if (audioTestThread.joinable()) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (!audioThreadDone.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (audioThreadDone.load(std::memory_order_acquire)) {
                audioTestThread.join();
            } else {
                audioTestThread.detach();
                LOG_WARN("Audio thread did not stop in time, detached");
            }
        }
        if (direttaPtr->isPlaying()) direttaPtr->stopPlayback(true);
    };

    // Helper: interruptible sleep (returns false if shutdown requested)
    auto interruptibleSleep = [](int seconds) -> bool {
        for (int i = 0; i < seconds * 10; i++) {
            if (!g_running.load(std::memory_order_acquire)) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return true;
    };

    // ============================================
    // Connection loop with exponential backoff
    // ============================================

    constexpr int INITIAL_BACKOFF_S = 2;
    constexpr int MAX_BACKOFF_S = 30;
    int backoffS = INITIAL_BACKOFF_S;
    int connectionCount = 0;

    while (g_running.load(std::memory_order_acquire)) {
        // Wait before reconnection (skip on first attempt)
        if (connectionCount > 0) {
            LOG_WARN("Reconnecting to LMS in " << backoffS << "s...");
            if (!interruptibleSleep(backoffS)) break;
            backoffS = std::min(backoffS * 2, MAX_BACKOFF_S);
        }

        // Connect to LMS
        if (!slimproto->connect(config.lmsServer, config.lmsPort, config)) {
            if (g_running.load(std::memory_order_acquire)) {
                LOG_WARN("Failed to connect to LMS");
                // Start backoff even on first attempt failure
                if (connectionCount == 0) connectionCount = 1;
            }
            continue;
        }

        // Success — reset backoff
        backoffS = INITIAL_BACKOFF_S;
        connectionCount++;

        // Run slimproto receive loop in a dedicated thread
        std::thread slimprotoThread([&slimproto, &config]() {
            auto otherCores = parseCoreList(config.cpuOther);
            if (!otherCores.empty()) {
                pinThreadToCores(otherCores, "Slimproto");
            }
            slimproto->run();
        });

        if (connectionCount == 1) {
            LOG_INFO("Player registered with LMS");
            std::cout << "(Press Ctrl+C to stop)" << std::endl;
        } else {
            LOG_INFO("Reconnected to LMS");
        }
        std::cout << std::endl;

        // Wait for shutdown signal or connection loss
        while (g_running.load(std::memory_order_acquire) && slimproto->isConnected()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));

            // Auto-release Diretta target after idle timeout
            if (idleTimerActive.load(std::memory_order_acquire) &&
                !direttaReleased.load(std::memory_order_acquire)) {
                auto elapsed = std::chrono::steady_clock::now() - lastStopTime.load();
                if (elapsed >= std::chrono::seconds(IDLE_RELEASE_TIMEOUT_S)) {
                    LOG_INFO("No activity for " << IDLE_RELEASE_TIMEOUT_S
                             << "s — releasing Diretta target for other sources");
                    direttaPtr->release();
                    direttaReleased.store(true, std::memory_order_release);
                    idleTimerActive.store(false, std::memory_order_release);
                }
            }
        }

        // Cleanup: stop audio, disconnect slimproto, join thread
        stopAudioThread();
        slimproto->disconnect();
        if (slimprotoThread.joinable()) {
            slimprotoThread.join();
        }

        if (!g_running.load(std::memory_order_acquire)) break;
        LOG_WARN("Lost connection to LMS");
    }

    // ============================================
    // Final shutdown
    // ============================================

    std::cout << "\nShutting down..." << std::endl;
    stopAudioThread();
    g_slimproto = nullptr;
    slimproto->disconnect();

    if (diretta->isOpen()) diretta->close();
    diretta->disable();
    g_diretta = nullptr;

#ifdef FREEZE_WATCHDOG
    wdRunning.store(false, std::memory_order_release);
    if (wdThread.joinable()) wdThread.join();
#endif

    shutdownAsyncLogging();
    return 0;
}
