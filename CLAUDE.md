# CLAUDE.md - slim2diretta

This file provides guidance to Claude Code when working with this repository.

## Project Overview

**slim2diretta** is a native LMS (Slimproto) player with Diretta output in a mono-process architecture. It replaces the couple squeezelite + squeeze2diretta-wrapper with a single binary that implements Slimproto directly and feeds DirettaSync without an intermediate pipe.

**License**: MIT (no GPL code copied). Slimproto protocol implemented from public documentation.

## Build Commands

```bash
# Build (auto-detects architecture and SDK)
mkdir build && cd build
cmake ..
make

# Specific architecture variants
cmake -DARCH_NAME=x64-linux-15v3 ..       # x64 AVX2 (most common)
cmake -DARCH_NAME=aarch64-linux-15 ..     # Raspberry Pi 4
cmake -DARCH_NAME=aarch64-linux-15k16 ..  # Raspberry Pi 5 (16KB pages)

# SDK v149+ also ships GCC16-built variants (x64-linux-16v3/16v4/16zen4,
# aarch64-linux-16k4/16k16, riscv64-linux-16) alongside the GCC15 ones
# auto-detected by default. Reported to measurably improve sound quality
# on some setups (GitHub issue #10) but untested against an older host
# toolchain — CMake warns if the system gcc is older than the selected
# variant's GCC major version. Opt in explicitly if you want to try it:
cmake -DARCH_NAME=x64-linux-16v3 ..       # x64 AVX2, GCC16-built lib

# Same override via install.sh (ARCH_NAME env var, mirrors the LLVM=1 convention):
env ARCH_NAME=x64-linux-16v3 ./install.sh -b

# Custom SDK path
export DIRETTA_SDK_PATH=/path/to/DirettaHostSDK_149
cmake ..

# Clang + LTO (recommended for best audio quality)
CC=clang CXX=clang++ cmake -DENABLE_LTO=ON ..
```

## Running

```bash
# List available Diretta targets
sudo ./slim2diretta --list-targets

# Basic usage
sudo ./slim2diretta -s <lms-ip> --target 1

# With player name and verbose
sudo ./slim2diretta -s <lms-ip> --target 1 -n "Living Room" -v

# With CPU affinity (single core each — cores 2,3,4 isolated via isolcpus=2,3,4)
sudo ./slim2diretta --target 1 --cpu-audio 2 --cpu-decode 3 --cpu-other 4

# Multi-core affinity (v1.3.0+): audio thread can float between cores 2,3
sudo ./slim2diretta --target 1 --cpu-audio 2,3 --cpu-other 4

# v1.3.3+: --cpu-decode pins the audio/decode thread to its own core and
# raises it to SCHED_FIFO. If --cpu-decode is empty, the audio/decode
# thread inherits --cpu-other (v1.3.2 behaviour preserved).

# Tune buffer sizes (v1.3.0+)
sudo ./slim2diretta --target 1 --pcm-buffer-seconds 1.0 --dsd-buffer-seconds 1.2
```

## Architecture

```
LMS (network)
  -> slim2diretta (single process)
    -> SlimprotoClient (TCP port 3483) : control
    -> HttpStreamClient (port 9000) : encoded audio stream
    -> Decoder (FLAC/PCM/DSD — native or FFmpeg backend)
    -> DirettaSync (ring buffer + SDK)
      -> Diretta Target (UDP/Ethernet)
        -> DAC
```

**Threading**: main (init/signals) + slimproto (TCP LMS) + audio (HTTP->decode->push) + SDK worker (DirettaSync internal)

**SDK control serialization** (v1.4.11+): the slimproto/main threads and the audio thread both drive `DirettaSync` playback control, so all control entry points — `open`, `stopPlayback`, `pausePlayback`, `resumePlayback`, `startPlayback`, `release` — hold `m_controlMutex` (a `std::recursive_mutex`) for their whole body. This guarantees the SDK's `stop()`/`clear()`/`play()` are never driven by two threads at once. Without it, a rapid seek (`strm-q` → `stopPlayback()` on the slimproto thread) could race the audio thread's in-flight `open()` quick-resume, deadlocking an SDK call so the audio thread never returned and the unbounded `audioTestThread.join()` in the seek handler froze the whole slimproto loop (freeze required a service restart; only triggered by seeks <~2 s apart). Recursive so nested control calls (`startPlayback`→`resumePlayback`, `open`→`close`) don't self-lock; it is the outermost lock (`m_configMutex`/`m_workerMutex` are taken only inside it) and the SDK worker / `RingAccessGuard` / `beginReconfigure` never take it, so worker joins and reconfigure barriers always complete — no new deadlock. Lives in the shared `diretta/` layer, so it protects any front-end (e.g. DirettaRendererUPnP) from the same concurrent-control race.

**`RingAccessGuard`/`beginReconfigure()` seq_cst fix (v1.4.39)**: ported from DirettaRendererUPnP v2.5.32 (issue #103/PR #104, carlosqwqqwq) — same shared `diretta/DirettaSync.cpp` bridge architecture, identical bug. Both sides of the handshake follow a Dekker-style pattern — each writes its own atomic, then reads the other's (`RingAccessGuard`'s `users_.fetch_add()` then re-checking `reconfiguring`; `beginReconfigure()`'s `m_reconfiguring.store(true)` then spinning on `m_ringUsers`) — and `acquire`/`release` alone does not prevent StoreLoad reordering across two independent atomics on x86-64 TSO, ARM64 or RISC-V, so each side could observe the other's pre-write value and believe it held exclusive access at the same time: an audio read racing a ring resize/clear. Fixed by raising both sides' `fetch_add`/reconfiguring-check and `store`/spin-load to `std::memory_order_seq_cst`; the bail-out's and destructor's `fetch_sub` don't carry the exclusion guarantee and are correctly left alone, same as DRUP's fix. The race itself was reproduced and confirmed fixed against the identical pattern in DRUP's own isolated repro (12–169 violations/2s under contention on real x86-64 hardware with the old orderings, zero with the fix; independently confirmed under ThreadSanitizer) — not separately re-reproduced here since the code is byte-for-byte the same handshake. `beginReconfigure()` runs on every format change here too (PCM↔DSD, rate change), so the window is realistically exercised in normal use, not just a rare corner case.

**SDK 150.x connection stall fix (v1.4.21)**: two bugs in `diretta/DirettaSync.{h,cpp}`, ported from the confirmed fix on DirettaRendererUPnP v2.5.15 (PR #89) — same bridge architecture, same bugs. (1) `statusUpdate() override` was an empty stub (`{}`), silently swallowing the base class's notification that `Sync::connectWait()` waits on; DRUP's packet capture during a live stall showed the actual UDP negotiation completing and streaming normally within ~1s the entire time — `connectWait()` was simply never woken up. Fixed by chaining to the base: `void statusUpdate() override { DIRETTA::Sync::statusUpdate(); }`. (2) `configureSinkPCM()`/`configureSinkDSD()` called `setSinkConfigure()` *before* `setSink()` — wrong order per Yu Harada ("if you call `Sync::setSink`, you must also call `Sync::setSinkConfigure`" — after, not before); SDK 149's own uninitialized-flag bug tolerated it, SDK 150 fixed that flag and exposed the ordering bug. Now deferred via a new `m_pendingSinkFormat` member, applied once via `setSinkConfigure()` right after `setSink()` succeeds in `open()`. Both fixes are in the shared `diretta/` layer. **Confirmed working on real hardware by Dominique**, same as DRUP's independent verification.

**Memory locking** (v1.4.0+): `main()` calls `mlockall(MCL_CURRENT | MCL_FUTURE)` once it's past the immediate-exit cases and before any thread is created. All current and future process pages are pinned in RAM for the lifetime of the binary — closes the last non-deterministic stall source (page fault from swap, cache eviction, or zero-fill on first write) that SCHED_FIFO + CPU pinning + isolcpus cannot prevent on their own. Same discipline as JACK / PipeWire in RT mode. Requires `CAP_IPC_LOCK` and `LimitMEMLOCK=infinity` — both satisfied by `slim2diretta.service` (root + the limit is set). On `EPERM` a `LOG_WARN` is emitted and the binary continues.

**CPU affinity** (`--cpu-audio`, `--cpu-decode`, `--cpu-other`): optional thread pinning via `pthread_setaffinity_np`, default empty (no pinning). Since v1.3.0 each option accepts either a single core (`3`) or a comma-separated list (`3,4`). Three-tier model aligned with DirettaRendererUPnP v2.4.2:

- `--cpu-audio` pins the SDK worker thread and is also passed to `DIRETTA::Sync::open(cpuMain, cpuOther, ...)` — the SDK only takes a single core, so the first value from the list is used; the `OCCUPIED` flag (bit 16) is added to threadMode automatically when `cpuAudio` is non-empty.
- `--cpu-decode` (v1.3.3+) pins the audio/decode thread (HTTP receive → decode → push to ring buffer). When set, that thread is also raised to `SCHED_FIFO` priority via `g_rtPriority`, since the dedicated core makes that safe. Falls back to `--cpu-other` when empty (preserves v1.3.2 behaviour).
- `--cpu-other` pins the main thread and the Slimproto TCP receive thread. Also serves as fallback target for the audio/decode thread when `--cpu-decode` is empty.

**`--cpu-other` is shared with the SDK (v1.4.36 warning)**: its first core pins our Main/Slimproto threads *and* is passed to `Sync::open()` as the SDK's `cpuOther`. With a no-sleep `--thread-mode` (2/4/2048) the SDK's secondary threads spin at RT priority there, so a single-core `--cpu-other` starves our control threads (boot warmup stalls before HELO, `strm-q` handled late; kernel `rcu_preempt stall`). `main()` logs a `LOG_WARN` at startup in that case, suggesting `--cpu-other <core>,<other>` (the SDK keeps the first) or dropping the no-sleep modes. Found in Viking's Pi 5 logs (`--thread-mode 23 --cpu-other 1`).

**`--cpu-decode` sharing a core with `--cpu-other` (v1.4.38)**: the decode thread is SCHED_FIFO when `--cpu-decode` is set, so on the Slimproto thread's core any busy loop starves server commands. v1.4.38 fixed the one that bit (PHASE 4 push looping without a wait when `sendAudio()` refuses input — pause/stop in progress — with a full cache, so no HTTP `poll()` wait either: pause executed only after the ring ran dry, Viking `--cpu-decode 2 --cpu-other 2`), plus the format-change drain's `fw == 0` busy `continue`; both now sleep 1 ms. Startup `LOG_WARN` when the two options share a core. Any new push loop must wait when `sendAudio()` returns 0.

All three options are exposed via CLI and Web UI (CPU Affinity group, `cli_opts` config_type).

**Buffer configuration** (v1.3.0+): `--pcm-buffer-seconds`, `--dsd-buffer-seconds`, `--pcm-prefill-ms`, `--dsd-prefill-ms`. Zero/empty means "use defaults" from the `DirettaBuffer` namespace. The override is applied in `configureRingPCM()`, `configureRingDSD()`, and `calculateAlignedPrefill()`. Exposed via CLI and Web UI (Buffer Configuration group).

**Startup**: Both Diretta target discovery and LMS autodiscovery retry indefinitely:
- `discoverTarget()` retries every 2s (log every 5s) until found or cancelled. Pass `std::atomic<bool>* stopSignal` to `enable()` to activate retry mode.
- LMS autodiscovery (when no `-s` is specified) retries every 2s in a `while(g_running)` loop until LMS responds. Ctrl+C cancels cleanly.

**Key Components**:

| File | Purpose |
|------|---------|
| `src/main.cpp` | Entry point, CLI, signal handling, logging init |
| `src/Config.h` | Configuration struct |
| `src/PlayerController.cpp/h` | Orchestrator: state machine, thread coordination |
| `src/SlimprotoClient.cpp/h` | Slimproto TCP protocol client |
| `src/SlimprotoMessages.h` | Binary protocol message structs |
| `src/HttpStreamClient.cpp/h` | HTTP audio stream fetcher |
| `src/Decoder.h` | Decoder abstract interface |
| `src/FlacDecoder.cpp/h` | FLAC decoder (libFLAC) |
| `src/OggFlacDecoder.cpp/h` | Ogg FLAC unwrapper in front of the FLAC decoders (v1.4.31) |
| `src/PcmDecoder.cpp/h` | PCM/WAV/AIFF header parser |
| `src/Mp3Decoder.cpp/h` | MP3 decoder (libmpg123, optional) |
| `src/OggDecoder.cpp/h` | Ogg Vorbis decoder (libvorbisfile, optional) |
| `src/AacDecoder.cpp/h` | AAC decoder (fdk-aac, optional) |
| `src/FfmpegDecoder.cpp/h` | FFmpeg decoder backend (libavcodec, optional) |
| `src/DsdProcessor.cpp/h` | DSD conversions (interleaved->planar, DoP->native) |
| `diretta/DirettaSync.cpp/h` | Diretta SDK wrapper (shared with squeeze2diretta) |
| `diretta/DirettaRingBuffer.h` | Lock-free SPSC ring buffer |
| `diretta/globals.cpp/h` | Logging configuration |
| `diretta/LogLevel.h` | Centralized log level system |
| `diretta/FastMemcpy*.h` | SIMD memory operations |

**Web UI** (`webui/`):

| File | Purpose |
|------|---------|
| `webui/diretta_webui.py` | HTTP server (custom BaseHTTPRequestHandler, no framework) |
| `webui/config_parser.py` | Config parsers: `ShellVarConfig` (KEY=VALUE) and `CliOptsConfig` (CLI args) |
| `webui/profiles/slim2diretta.json` | Product profile defining settings groups and field types |
| `webui/templates/index.html` | HTML template with embedded JavaScript |
| `webui/static/style.css` | Minimal CSS styling |
| `webui/slim2diretta-webui.service` | Systemd service (port 8081) |

**Save-time normalization** (v1.4.2+): setting JSON declarations carry an optional `"normalize"` field; `save_settings()` in `webui/diretta_webui.py` builds a `{key: rule}` map from the active profile once and canonicalises each matching value before splitting between `CliOptsConfig.save` (CLI opts → `SLIM2DIRETTA_OPTS`) and `ShellVarConfig.save` (shell vars as separate `KEY=VALUE` lines) paths. Currently the only supported rule is `comma_list` (`re.sub(r'\s*,\s*', ',', value.strip())`, idempotent, safe for empty strings and non-string values). Marked fields: `cpu-audio`, `cpu-decode`, `cpu-other`, `IRQ_INTERFACE`, `IRQ_CPUS` (full profile); `cpu-audio`, `cpu-decode`, `cpu-other` (minimal). Functionally a no-op — the shell launcher trims defensively per-element via `tr -d ' '` — but the on-disk value now matches the documented form. Symmetric to DirettaRendererUPnP v2.5.3 (the two web UIs share an identical Python codebase).

**Startup & Install**:

| File | Purpose |
|------|---------|
| `start-slim2diretta.sh` | Startup wrapper: reads `/etc/default/slim2diretta`, applies priority, link tuning (`ethtool`), IRQ affinity, SMT toggle, then `eval exec` |
| `install.sh` | Interactive installer (binary, service, webui) — pulls `ethtool` as a base dep so the wrapper-level link tuning works out of the box |
| `slim2diretta.service` | Main systemd service |

**Wrapper-level audiophile tuning (v1.3.0, mirrored from DirettaRendererUPnP v2.4.0)**: three system-wide tweaks applied by `start-slim2diretta.sh` before launching the binary, all configured via shell vars in `/etc/default/slim2diretta` and exposed in the web UI under "Advanced System & Network Tuning":

- `TARGET_INTERFACE` / `TARGET_SPEED` / `TARGET_DUPLEX` → forces NIC link via `ethtool -s`. `ethtool` missing is a non-fatal warning.
- `IRQ_INTERFACE` / `IRQ_CPUS` → walks `/proc/interrupts`, writes each `/proc/irq/N/smp_affinity_list` for IRQs whose name contains any interface listed in `IRQ_INTERFACE` (single name or comma-separated, e.g. `"enp1s0,enp2s0"` for a host with one NIC for LMS upstream and one for the Diretta target). Matches MSI-X queues like `enpXsY-rx-0`. Kernel-managed IRQs that refuse runtime reassignment are reported as "skipped".
- `SMT` (`on` / `off` / `forceoff` / empty) → writes `/sys/devices/system/cpu/smt/control`. BIOS lock or unsupported control is a non-fatal warning. Toggle is non-persistent across kernel reboots; the wrapper re-applies it on each service start. Note: SMT changes the logical-CPU numbering, so `--cpu-audio` / `--cpu-other` values must be valid in the chosen state.

## Code Style

- **C++17** standard
- **Classes**: `PascalCase`
- **Functions**: `camelCase`
- **Members**: `m_camelCase`
- **Constants**: `UPPER_SNAKE_CASE`
- **Globals**: `g_camelCase`
- **Indentation**: 4 spaces

## Slimproto Protocol

Implemented from public documentation (wiki.lyrion.org, SlimDevices wiki). Reference implementations consulted: Rust slimproto crate (MIT), Ada slimp (MIT). **No code copied from squeezelite (GPL v3).**

Key messages: HELO (registration), STAT (status), strm (stream control), audg (volume - forced 100%), setd (device name).

## Dependencies

- **Diretta Host SDK v147 through v158** (proprietary, not committed, personal use). Current at time of writing: v158. v147→v150 are source/API-compatible at the compile level with no code changes needed (the only breaking API change between v149 and v150 was in `SyncBuffer`, a class this codebase never uses since it inherits `DIRETTA::Sync` directly), **but SDK 150 exposed a real runtime bug**: a ~50s connection stall, fixed in v1.4.21 — see "SDK 150.x connection stall fix" above. Auto-detected at CMake configure time via `Host/Release.hpp` parsing — newer releases that preserve the same header layout will be picked up automatically. v149+ ships each arch variant built with both GCC15 and GCC16 (`-DARCH_NAME=`); CMake warns if the system gcc is older than the selected variant's GCC major version (only for GCC16+, since GCC15-vs-older-system has years of proven field use — see build commands above and issue #10).

  **SDK 158 (v1.4.33)**: checked, no `DirettaSync` source changes needed. Every `Host/*.hpp` is identical to 157 except `Connection.hpp` (a second trailing defaulted parameter on `Connection::open()`, source-compatible, and moot here since this codebase never calls `Connection::open()` directly) and `Release.hpp` (version number only). Also replaced `CMakeLists.txt`'s hardcoded per-version SDK search path list (which needed a 6-path block added by hand on every SDK bump — missed once already, see "SDK 150 not found by auto-detection" above) with a generic glob: every `DirettaHostSDK_*` directory across the same 6 base locations is collected via `file(GLOB ...)`, and the one with the highest trailing version number wins — mirrors DRUP's Makefile (`find ... | sort -V | tail -1`), so a new SDK release needs no `CMakeLists.txt` change at all going forward. Verified: isolated test of the glob/version-pick logic alone, plus a full build against SDK 158 (explicit `DIRETTA_SDK_PATH` and bare auto-detect) and a reduced-search-base test confirming it correctly falls back to 150 when 158/157/155 aren't present.

  **Minimum SDK version: 155, as of v1.4.32** (ported from DirettaRendererUPnP v2.5.26, PR #100/Koala887). The `varpriotime` transfer mode calls `ProfileMaker::configTransferVarPrioTime()` / `Sync::configTransferVarPrioTime()`, which only exist from SDK 155 onward — absent from 147-150 — and, matching DRUP's PR as merged, the two call sites are not behind a version guard. Building against SDK 147-150 now fails outright (confirmed: `'class DIRETTA::ProfileMaker' has no member named 'configTransferVarPrioTime'`), not just the `varpriotime` mode. Deliberately left unguarded for the same reason as DRUP: self-installers already track current SDK releases closely, and AudioLinux/GentooPlayer's own package maintainers do too, so one more SFINAE compatibility shim wasn't judged worth it for this one optional mode.

  **SDK 155 broke source compatibility in four places** (v1.4.27, ported from DirettaRendererUPnP v2.5.23 — same root cause/fix, both projects inherit `DIRETTA::Sync` directly). Resolved at compile time via SFINAE/`if constexpr` (same pattern as DRUP's `sdkConnect()`/`sdkMsMode()`, newly introduced here for this), so `diretta/DirettaSync.cpp` builds unmodified against SDK 147 through 155 — no `#ifdef`, no version pinning:
  1. **`Sync::open()` gained a trailing `bool diswork`**, no default — new `sdkOpen()`/`SdkHasDiswork<S>`. Both call sites (`openSyncConnection()` and `reopenForFormatChange()`) now go through `sdkOpen(static_cast<DIRETTA::Sync&>(*this), ...)`, `false` for `diswork` on SDK 155 (what DRUP passes too). The explicit cast matters: `DirettaSync::open(const AudioFormat&)` hides `DIRETTA::Sync::open()` by name, so without it the SFINAE probe and the call inside `sdkOpen()` would both resolve against the wrong overload.
  2. **`Sync::Info::supportMSmode`** (bitmask field on SDK ≤150) **became three boolean methods** (`checkSinkSupportMSmode1()`/`2()`/`3()`) on SDK 155 — new `sdkMSmodeBitmask()`/`SdkHasMSmodeField<I>` reconstruct the bitmask either way; the three logging sites (`DirettaSync.cpp`) didn't need further changes.
  3. **`Find::Setting::Name` removed outright, no replacement** — found only by compiling against a real SDK 155 tree, not anticipated from the sibling projects. Purely cosmetic (3 of this file's 4 `Find::Setting` sites never set it anyway); new `setFindSettingNameIfPresent()`/`SdkHasFindSettingName<T>` set it only where the field exists.
  4. `SyncBuffer::setupBuffer()`/`connect()`'s callback-mode bool move — **not applicable here**, this codebase never uses `SyncBuffer`.

  **SDK 157 (v1.4.31)**: `Sync::open()` lost its `uint16_t ifno` parameter (we always passed 0) and gained two trailing optional `ACQUA::EthernetSocket*` (custom sockets, default `nullptr`). Handled by a third `sdkOpen()` branch, `SdkOpenWithoutIfno<S>`, probed first. Other 157 header changes don't affect us: `Find(const Setting&, EthernetSocket*, uint16_t=0)` (we only use `Find(const Setting&)`), and the new `Find::Setting::RequestMS` is initialised by `Setting()`. `DirettaHostSDK_157` is searched first. Builds verified against 157/155/150/149. **SDK licensing**: Yu Harada permits AI code assistance based on the SDK headers only; never load or inspect the SDK binaries (`lib/*.a`, `*.lib`) with an AI tool.

  `CMakeLists.txt`'s SDK search list also gained `DirettaHostSDK_155` candidates ahead of 150/149/148/147 (same 6-path pattern per version), so a fresh SDK-155-only install auto-detects without needing `DIRETTA_SDK_PATH`. Verified: clean build against SDK 149, 150 and 155 (both explicit `DIRETTA_SDK_PATH` and bare auto-detect).
- **libFLAC** (BSD-3-Clause) for FLAC decoding
- **POSIX threads** (pthreads)
- **C++17 runtime**
- **Optional**: libmpg123 (MP3), libvorbis (Ogg), fdk-aac (AAC)
- **Optional**: libavcodec + libavutil (FFmpeg decoder backend, `--decoder ffmpeg`)

SDK locations searched (in order, newest version preferred — each version's full path list is tried before falling back to the next, so builders who haven't updated their SDK yet keep working against whatever they actually have installed, no action needed):
1. `$DIRETTA_SDK_PATH`
2. `~/DirettaHostSDK_157`, `~/DirettaHostSDK_155`, `~/DirettaHostSDK_150`, `~/DirettaHostSDK_149`, `~/DirettaHostSDK_148`, `~/DirettaHostSDK_147`
3. `./DirettaHostSDK_157`, `./DirettaHostSDK_155`, `./DirettaHostSDK_150`, `./DirettaHostSDK_149`, `./DirettaHostSDK_148`, `./DirettaHostSDK_147`
4. `/opt/DirettaHostSDK_157`, `/opt/DirettaHostSDK_155`, `/opt/DirettaHostSDK_150`, `/opt/DirettaHostSDK_149`, `/opt/DirettaHostSDK_148`, `/opt/DirettaHostSDK_147`


## Audio Push Strategy

The audio thread (in `main.cpp`) handles HTTP reading, decoding, and ring buffer pushing in a single thread. Key constants and patterns:

- **MAX_DECODE_FRAMES = 1024**: Decoder reads (adapts to libFLAC frame sizes)
- **PUSH_CHUNK_FRAMES = 2048**: Push to DirettaSync in multi-chunk loop (up to 4×2048 = 8192 frames per iteration)
- **Multi-chunk push**: At high sample rates (176.4kHz DoP, 192kHz+), a single 1024-frame push per loop yields insufficient throughput; the loop pushes as many chunks as possible while buffer has space
- **sendAudio return value**: All push sites use the return value (input bytes consumed) to advance `decodeCachePos` — prevents data loss when ring buffer is near-full. The ring's PCM push helpers only ever write **whole frames** (v1.4.29, ported from DRUP v2.5.16 — `sendAudio()` passes the channel count / frame size): callers advance by whole frames, so a partial frame accepted by a nearly full ring would be re-sent and shift every following frame by one channel (L/R swap). Normal rates (≤176kHz) use single 1024-frame push per iteration; multi-chunk only for high rates
- **Flow control**: 1ms sleep when buffer >95% full, loop back to HTTP read to keep TCP pipeline flowing
- **Decode cache**: Up to 9.2M samples with compaction every 500k consumed samples
- **Prebuffer**: 500ms normal, 3000ms for ≥176.4kHz, recomputed per track. **LMS start threshold (v1.4.31)**: `strm-s`'s `outputThreshold` (tenths of a second, 2 s for Ogg FLAC radio) is captured into `g_trackOutputThresholdMs`, snapshotted per track like the ReplayGain, and used as a floor for the prebuffer and, via `AudioFormat::minPrefillMs` → `DirettaSync::m_minPrefillMs`, for the prefill (cap raised to 3/4 of the ring for it). The same-format quick resume recomputes the prefill through `computePcmPrefill()` since it skips `configureRingPCM()`. Never lowers defaults or `--pcm-prefill-ms`; ignored for DSD
- **Ring buffer sizing**: 3.0s normal (PCM_BUFFER_SECONDS, raised from 0.5s in v1.2.5 for CDN resilience), 6.0s for ≥176.4kHz (PCM_HIGHRATE_BUFFER_SECONDS). HIGHRATE_THRESHOLD = 176000
- **SDK prefill**: 500ms PCM (raised from 50ms in v1.2.5), 800ms compressed / 500ms uncompressed (raised from 200/100ms)
- **Adaptive rebuffering**: 50% refill threshold after underrun (raised from 20% in v1.2.5) — more resilient recovery when Qobuz/Tidal CDN delivery stalls. High-rate streams use the same 50% threshold for ~4.2s headroom
- **Drain loop safeguard (v1.2.5)**: Drain loop bails out when the Diretta target is no longer open (auto-released after 5s idle) to prevent 100% CPU spin. Defensive 5ms sleep on `framesWritten==0`
- **Format-detection stall safety net (v1.4.9)**: the audio thread's HTTP-read / format-detection loop has a 10s timeout (`FORMAT_DETECT_TIMEOUT_MS`). If a stream connects but never yields a decodable format within the window (LMS/CDN leaves the HTTP stream open but sends no data — observed after rapid seeks), the thread sends `STMn`, disconnects, clears any pending track, sets `audioThreadDone`, and returns — so the next `strm-s` cold-starts fresh instead of the loop spinning forever (which previously froze playback until a manual service restart). PCM/FLAC path only; unchanged behaviour, kept as-is since it's a proven fix for a specific bug (rapid seeks).
- **Mid-stream stall recovery (v1.4.15)**: closes the gap the entry above didn't cover — a stall *after* the format is known and playback has started (e.g. LMS relaying internet radio whose upstream hiccups without LMS closing the socket: the TCP connection stays alive via keepalives, `HttpStreamClient::readWithTimeout()` just keeps returning 0, and the old code spun forever with no recovery). Covers both PCM/FLAC and DSD (DSD previously had *no* stall protection at all, not even pre-format-detection — this entry adds a single unified 5s/3-attempt timer for DSD covering both phases). On >5s of silence, `HttpStreamClient::reconnect()` (new method — replays the same server IP/port/HTTP request LMS supplied in the original `strm-s`, remembered internally since the caller no longer has them in scope inside the audio thread) re-establishes the connection, up to 3 attempts; giving up funnels into the same clean-abort path as the entry above (`STMn`, disconnect, clear pending, `audioThreadDone`, return). What happens to the decoder/reader after a successful reconnect depends on whether the format has a container to reparse: raw PCM (`format=p`, headerless) keeps feeding the same `Decoder` instance — the reconnected response is just a byte-stream continuation. Compressed containers (FLAC/MP3/OGG/AAC) and DSD (DSF/DFF headers) get a **fresh** decoder/`DsdStreamReader` instance and re-run format detection, since the reconnected HTTP response starts a brand-new container the old instance's mid-stream parser state can't make sense of; `DirettaSync`/the ring buffer (`direttaOpened`) is left untouched throughout. A `skipGaplessCompareOnRedetect` flag suppresses the PCM path's gapless same-format/format-change comparison during this re-detection — it's the same logical track reconnecting, not a chained next track, so no spurious `STMl` resend or cache drain. **Regression fixed in v1.4.16**: resetting `formatLogged` on the fresh compressed-format decoder without also resetting `formatDetectStart` left the *separate* pre-format-detection stall net (`FORMAT_DETECT_TIMEOUT_MS`, above) holding a stale timestamp from track start — on the next loop iteration it immediately saw `!formatLogged` past its (already-expired) 10s window and aborted the just-reconnected stream before it ever got a byte. Broke any compressed-container stream that hit a mid-stream reconnect (e.g. BBC iPlayer via LMS transcoding to AAC); raw PCM was unaffected since it never resets `formatLogged`. Fix: reset `formatDetectStart = steady_clock::now()` alongside `formatLogged = false` when the decoder is recreated. **Second regression fixed in v1.4.17**: the 5s stall timer only measured elapsed time since the last raw HTTP socket read, with no awareness of `decodeCache`'s depth. Lyrion's relay for BBC iPlayer (and presumably other plugin-backed internet radio) delivers AAC in bursts with gaps that regularly exceed 5s — normal for that source — but each gap was treated as a dead stream: HTTP reconnect + full decoder/format re-detection, audible as a click, even with 10+ seconds of cache still buffered (711,680 frames / ~14.8s observed in the field report). Fixed by gating the reconnect on actual buffer health, not just socket timing: `MIDSTREAM_STALL_MIN_CACHE_SEC = 3.0` — only reconnect once `cacheFrames() / audioFmt.sampleRate` has drained to ≤3s, regardless of how long the HTTP side has been quiet. A bursty-but-healthy source now plays straight through; a genuinely dead stream still recovers once the cache actually runs low. DSD's stall path is deliberately left alone — no equivalent deep cache exists there (planar buffer is consumed directly, no `decodeCache`), so raw-timing is the appropriate signal for that path. **v1.4.30**: the gate now counts `decodeCache` plus the ring (`DirettaSync::getBufferedSeconds()`), and the recovery block keeps running while a recreated decoder re-detects with no data, so attempts 2/3 actually run on compressed streams; after the last attempt the format-detection net does the abort, which also starts the 5 s idle release timer so the target isn't held on silence if LMS doesn't react to `STMn`.
- **Non-blocking `HttpStreamClient::readRaw()` (v1.4.12)**: the streaming recv uses `MSG_DONTWAIT` (EAGAIN → "no data this tick"). `readRaw()` is reached only via `readWithTimeout()`, which already `poll()`s, so nothing is lost on the normal path. It is essential for correctness: `m_socket` is lock-free, and on a rapid seek the Slimproto thread's `disconnect()` closes the fd (and the next `connect()` may reuse the number) *between* the `poll()` and the `recv()`; a blocking `recv()` then wedged the audio thread on the swapped/empty socket forever → it never re-checked `audioTestRunning` → the unbounded `audioTestThread.join()` in the seek handler froze the whole Slimproto loop (restart required; only triggered by seeks <~2 s apart). Header reads (`getResponseHeaders`, ICY skip) use a separate blocking recv path, kept blocking (see v1.4.35 below for why that's fine) — only `readRaw()`'s steady-state path is non-blocking; do not revert *that* one to a blocking recv.

- **`HttpStreamClient::connect()` bounded against an unresponsive peer (v1.4.35)**. `connect()` runs inline on the single Slimproto command-dispatch thread (`SlimprotoClient::run()`), including for a gapless next-track pre-connect while a track is already playing (`STRM_START`'s gapless branch in `main.cpp`). Neither the TCP handshake nor the HTTP header read (`parseResponseHeaders()`, a byte-at-a-time blocking `recv()` loop) had any timeout at all — a relay that accepted the TCP connection and then sent nothing would stall this one thread indefinitely, and since it's the same thread that reads every subsequent Slimproto frame, no command (`Stop` included) would be processed until the peer responded or the kernel gave up on its own, with no bound either way. Found while checking whether DirettaRendererUPnP PR #101's fix (for the analogous "`Stop` waits on a stalled gapless preload" bug there) applied here too — it doesn't port directly, since slim2diretta has no background preload thread/shared future to attach a cancellation token to, but the underlying risk (an unbounded next-track network read blocking `Stop`) is the same category of problem. Fixed with a non-blocking `::connect()` bounded by `poll()` (`kConnectTimeoutMs` = 5s) before restoring blocking mode, and a `poll()`-gated header read against an overall deadline (`kHeaderTimeoutMs` = 10s, not just a per-recv one, so a peer trickling one byte every few seconds still eventually times out) — the recv() calls themselves stay blocking throughout, only now gated by a prior `poll()`, same pattern `readWithTimeout()` already uses for steady-state reads. Verified: a loopback listener that accepts and then goes silent now fails `connect()` after ~10s instead of hanging indefinitely; a normal fast response still connects in ~0ms with `icy-metaint` parsed correctly. Not yet confirmed against a real stalled relay in the field — found by inspection, no such report exists for slim2diretta.

This pattern was aligned with DirettaRendererUPnP's audio engine for consistent delivery characteristics across both projects.

## ReplayGain / Digital Volume (v1.4.19, fixed v1.4.20)

Opt-in via `--enable-replaygain` (off by default — default behaviour is unchanged and remains strictly bit-perfect). Reported repeatedly by users (Didier/ds21 among others) that LMS's ReplayGain had no effect and there was no way to control volume digitally. Root cause: LMS doesn't bake ReplayGain into the PCM bytes it sends, even when transcoding — it sends the gain as a separate value over Slimproto, expecting the *player* to apply it:
- **`strm-s`'s per-track ReplayGain field** (`StrmCommand::getReplayGain()`, 16.16 fixed-point) — the accessor already existed (reused elsewhere for `p`/`u`/`t` sub-commands, where the same wire offset means "interval"/"timestamp") but was never called for `STRM_START`; the value was silently dropped. Now captured into `g_trackReplayGain` on every `STRM_START`. 0 = no ReplayGain info sent = treated as unity (never multiply by zero).
- **`audg`'s live user-volume gain** (`AudgCommand::getNewGainLeft/Right()`, 16.16 fixed-point per channel) — already parsed and callback-wired (`onVolume`), but explicitly a no-op ("ignored - bit-perfect"). Now applied **only when LMS's `dvc` (digital volume control) flag is set** — `dvc=0` means the user has LMS configured for analog/hardware volume control, and applying gain on top of that would double-attenuate; slim2diretta respects that choice and leaves the signal alone in that case regardless of the `--enable-replaygain` setting.

Both factors combine (`combineGainQ16()`, a 16.16×16.16 fixed-point multiply) into one gain applied via `applyReplayGain()` — round-to-nearest (`+0x8000` before the `>>16`, avoids the extra quantization noise a plain truncating shift adds) with saturation to `INT32_MIN/MAX`. No floating point in the hot path, consistent with the rest of the codebase. Stereo gets independent left/right gains (so `audg` balance comes through); other channel counts fall back to the left gain for every channel. Unity gain is a no-op fast path, so enabling the feature costs nothing on a track/volume combination that doesn't actually need adjustment.

**DSD is never affected regardless of this setting** — there is no bit-perfect way to scale a 1-bit delta-sigma stream, and DSD tracks never pass through `decodeCache`/`prepareForSend()` (the only place gain is applied).

**Gapless-transition race (caught and fixed before v1.4.19 shipped)**: `STRM_START` for the *next* queued track arrives on the Slimproto thread and can overwrite `g_trackReplayGain` while the audio thread is still draining the *current* track's tail (the post-EOF drain loop, run after `httpEof` but before the decoder reports `isFinished()`) — a few dozen milliseconds of the outgoing track's tail could otherwise get the incoming track's gain. Fixed by snapshotting `trackGainSnapshot = g_trackReplayGain.load()` once at the top of each track's own `while(true)` chaining-loop iteration. User-volume gain (`g_userGainLeft/Right`) is deliberately **not** snapshotted the same way — it's read live so a mid-track volume change still applies, matching how a real Squeezebox client behaves.

**Regression #1, fixed same-day (v1.4.20): heavy distortion.** v1.4.19 applied gain when decoding into `decodeCache`, using a plain round-to-nearest multiply on the full 32-bit sample. Every decoder in this codebase outputs MSB-aligned int32 PCM (real audio in the upper 3 bytes, low byte always zero — see FlacDecoder.cpp/PcmDecoder.cpp/FfmpegDecoder.cpp), and `DirettaRingBuffer::detectS24PackMode()` auto-detects 24-bit alignment by checking that low byte is reliably zero across a probe window — its own comment already named this exact risk ("digital volume applied to MSB-aligned data, introducing non-zero noise in the LSB byte"). The rounding smeared real precision into that byte, and confirmed on real hardware: heavy distortion, with volume control also seeming inert (the corruption dominated regardless of level). Fixed in `scaleGainQ16()` by masking the result's low byte to zero after the multiply — costs nothing audible (24-bit output only ever transmits the upper 3 bytes regardless of alignment, so that byte is discarded either way) and keeps the zero-padding invariant intact so the ambiguous-detection path is never reached at all.

**Regression #2, fixed same-day (v1.4.20): live volume changes took up to a minute to land.** Once the distortion above was fixed, Dominique found that changing volume mid-track only became audible after stopping and restarting the track from the beginning. Cause: gain was applied at decode time, into `decodeCache` — which can buffer nearly an entire CD-quality track ahead of playback (`DECODE_CACHE_MAX_SAMPLES`), so a live `audg` change only affected samples decoded *after* it, lagging behind by however deep the cache already was. Track ReplayGain itself was unaffected by this (fixed per track, doesn't need to be live), but live user-volume was effectively unusable. Fixed by moving gain application from decode time to send time: `decodeCache` now always stays gain-free, and a new `prepareForSend()` helper applies gain (only when actually needed — returns the source pointer unchanged otherwise, zero copy/compute cost) to a small staging buffer (`gainStagingBuf`, sized `GAIN_STAGING_FRAMES = 2048` to cover the largest single chunk used by any call site) immediately before each of the 4 `sendAudio()` call sites in the PCM/FLAC chaining loop (prebuffer flush, format-change drain, Phase 4 regular push, post-EOF drain). This bounds the lag to `DirettaSync`'s own (much shallower) buffer depth instead of `decodeCache`'s. Safe against partial `sendAudio()` writes since `decodeCache` is never mutated — a retry just re-copies and re-gains the same still-clean source frames from the advanced position, so no risk of double-applying gain.

## Decoder Routing

`Decoder::create()` in `Decoder.cpp` routes format codes to decoder implementations:
- **`format=p` (PCM/WAV/AIFF)**: Always uses native `PcmDecoder`, even when `--decoder ffmpeg` is active. PcmDecoder parses WAV/AIFF headers to detect the true sample rate, which is critical for high-rate files (e.g., 705600 Hz). The Slimproto `rate` field cannot encode rates above ~192kHz (sent as `rate=3` → 44100 Hz).
- **`format=d` (DSD)**: Always uses native DSD path (raw bitstream, not decoded).
- **`format=o` (Ogg Vorbis)**: Always uses native `OggDecoder` when built in (`ENABLE_OGG`), even with `--decoder ffmpeg` (v1.4.31). `FfmpegDecoder` has no Ogg demuxer, so the Vorbis codec never receives its header packets ("Extradata missing").
- **`format=f` (FLAC), MP3, AAC, OGG**: Use FFmpeg when `--decoder ffmpeg` is active, native otherwise.
- **Ogg FLAC (v1.4.31)**: we advertise `ogf`, and LMS sends Ogg FLAC as `format=f` with pcm sample size `o`. Every FLAC decoder (native or FFmpeg) is wrapped in `OggFlacDecoder`, which sniffs `OggS` and otherwise passes bytes through untouched. It unwraps Ogg pages (CRC-checked, resync on loss) into a native FLAC stream: one `fLaC` + STREAMINFO (total samples and MD5 cleared, so libFLAC doesn't stop at the first song's sample count), then only FLAC frame packets. Chained links (a new Ogg logical stream per radio song) with the same format just continue into the same decoder — independent of libFLAC's own chained-Ogg support, which only exists from 1.5. A format change between links ends the stream (`hasError()` once drained). Without `ogf`, LMS transcodes with `flac --ogg | sox`, which stops after the first link.

## FLAC Decoder Notes

**ABORTED is sticky and `process_single()` hides it (v1.4.28, issue #14)**: libFLAC's `process_single()` returns `true` when the read callback aborts during the frame-sync search, and keeps returning `true` (doing nothing) while the state stays `ABORTED`. `FlacDecoder::readDecoded()` therefore checks the decoder state after *every* call, whatever it returns — checking only on `false` let the loop spin at 100% CPU once more input arrived. Do not revert to a return-value-only check.

## FFmpeg Notes

**Parser flush at EOF**: `av_parser_parse2()` buffers codec frames; must flush with `(NULL, 0)` before flushing the decoder (critical for gapless transitions). The FLAC parser consumes all input given but returns at most one frame per call, so many frames can be queued in it: flush **repeatedly until it returns nothing** (v1.4.31 — a single flush call lost every queued frame but one). Never call it with a zero-length non-NULL buffer mid-stream to drain it: that crashed libavcodec 60 in testing. `isFinished()`/`readDecoded()` must also wait for `m_outputBuffer` to be drained after the decoder's EOF (v1.4.31).

**Raw PCM pitfalls** (historical — FFmpeg no longer handles raw PCM since v1.2.1):
- `block_align` is 0 without a demuxer: must be set explicitly
- PCM parser splits without respecting `block_align`: force `m_parser = nullptr`

## Bit Depth Handling

All decoders output **MSB-aligned int32_t** samples (4 bytes per sample in the ring buffer):
- 24-bit FLAC (libFLAC): `sample << 8` → upper 24 bits set, LSByte = 0x00
- 16-bit FLAC (libFLAC): `sample << 16` → upper 16 bits set, lower 2 bytes = 0x00
- FFmpeg (S32/S32P): FFmpeg decoders already produce MSB-aligned S32 output (FLAC shifts internally by `32-bps`, float codecs scale to full 32-bit range). No additional shift is needed — `m_s32Shift` was removed in v1.2.1.

`audioFmt.bitDepth` in `main.cpp` reflects the **source bit depth** (24 for ≤24-bit content, 32 otherwise). This drives two things:
1. **Diretta format negotiation** (`configureSinkPCM`, ported from DirettaRendererUPnP v2.5.16/PR#95): tries the sink in source-depth-aware order and returns `bool` — an unsupported format fails the track cleanly (`open()` returns `false`) instead of `throw`ing through it. 32-bit input tries 32→24→16; 24-bit input tries 24→32→16; 16-bit input tries 24→16→32 (the historical 24→16, plus 32 as a genuine last resort). 32-bit is never offered *first* to a 16/24-bit source — prevents white noise/silence on DACs that report 32-bit support at the Diretta target level but are physically limited to 24-bit — but it's tried last rather than refused outright, since it's lossless for us (the ring holds S24 in an S32 container) and beats a 16-bit truncation on a sink that refuses 24-bit.
2. **Ring buffer input width** (`inputBps`): always 4 (int32_t), regardless of bit depth — derived from the `bitDepth == 32 || bitDepth == 24` formula.

`push24BitPacked` uses hybrid S24 auto-detection (MSB-aligned vs LSB-aligned), with `MsbAligned` hint always set for all our decoders (confirmed: every decoder in this codebase produces MSB-aligned data per the paragraph above, so `MsbAligned` is also the correct blind fallback if the hint and detection both come up empty — see `DirettaRingBuffer::clear()`/`resize()` below).

**S24 hint survives `clear()`** (ported from DRUP v2.5.16/PR#95): `clear()` — called on every `resize()` but also whenever playback resumes without a full `open()` — used to reset `m_s24Hint` to `Unknown` along with the rest of the S24 detection state. On a resume during a quiet passage, detection would time out with no hint to fall back on, defaulting to `LsbAligned` — full-scale noise once real audio returned, on a decoder that's actually always MSB-aligned. Fixed: the hint now survives `clear()` (`m_s24PackMode = m_s24Hint` instead of `Unknown`); only `resize()` forgets it, since that's a genuine new-format event and the caller re-sets it via `setS24PackModeHint()` right after. The blind default for a still-missing hint was also flipped from `LsbAligned` to `MsbAligned`, matching what every decoder here actually produces.

**FFmpeg bit depth detection**: `bits_per_raw_sample` from FFmpeg is authoritative when set. When it is 0, raw PCM uses `m_rawBitDepth` (from the Slimproto strm command) — do NOT fall back to the `sample_fmt` heuristic for raw PCM, as S32 maps to 24 by default which corrupts 32-bit WAV data.

## DoP (DSD over PCM) Handling

Roon (and some LMS DSD plugins) send DSD as **DoP** over Slimproto with format code `p` (PCM). `detectDoP()` in `main.cpp` inspects the top byte (bits [31:24]) of the MSB-aligned int32 samples: DoP carries an alternating `0x05`/`0xFA` **marker per frame** (shared across channels) with the DSD payload in the next two bytes. When detected, `main.cpp` sets `audioFmt.isDSD = false`, `bitDepth = 24`, **`isDoP = true`** — the intact DoP frames are passed straight through the 24-bit PCM path to the DAC (matches DirettaRendererUPnP). `isDoP` is reset per track (PHASE 2 format setup) and re-detected in PHASE 3, since `audioFmt` persists across gapless tracks.

**DoP-aware silence (v1.4.3+)**: a DAC locked in DoP needs *valid DoP silence* during gaps, not `0x00`. Plain `0x00` breaks DoP framing (marker byte ≠ `0x05`/`0xFA`) and is not DSD idle (`0x69`), so the DAC drops DoP lock and emits a crack. The `isDoP` flag propagates to `DirettaSync` via `configureRingPCM(..., isDoP)` and the quick-resume fast path (both set `m_dopSilence`; `configureRingDSD` and the reset path clear it). `getNewStream()` emits silence through `fillSilence()`, which — when `m_cachedDopSilence` is set — writes valid DoP silence (24-bit LE packed: payload `0x69`, alternating markers) instead of `memset(0x00)`. Covers every silence site: quick-resume, shutdown silence, 5 s idle release, underrun/rebuffering. Only `getNewStream`'s silence reaches the DAC; the ring's internal `0x00` fill never does (`pop()` only returns real data).

**DoP continuity — the actual crackle fix (v1.4.4 / v1.4.5+)**: v1.4.3's valid silence was necessary but **not sufficient** — the crack on *manual* track change / FF / rewind persisted (automatic gapless was always clean). Root cause: a DoP DAC auto-detects DoP from the *continuous* marker stream, so any interruption makes it re-lock → pop. The decisive interruption is **upstream** of the quick-resume: on a manual seek Roon sends `strm-q` → `stopPlayback()` → SDK `stop()`, which breaks the marker stream before the new track even opens. (Automatic gapless never calls `stopPlayback()`; LMS uses the gapless path — hence both were clean.) Three `isDoP`-gated fixes:
- **`stopPlayback()` does not stop the SDK for DoP (v1.4.5)** — the key fix. For DoP it discards buffered audio under `beginReconfigure()`/`endReconfigure()` (so a later resume can't replay stale data) but keeps the SDK running, so `getNewStream()` keeps emitting continuous DoP silence — the marker stream survives the whole seek. A genuine stop (no `strm-s` follows) is handled by the existing 5 s idle `release()` → `close()` (DoP-valid shutdown silence, then clean SDK stop). PCM / native DSD keep the `stop()` path.
- **`pausePlayback()` / `resumePlayback()` do not stop/restart the SDK for DoP (v1.4.6)** — same fix for the pause path. `pausePlayback()` just sets `m_paused` and keeps the SDK running; `getNewStream()` has a DoP pause branch (gated on `m_cachedDopSilence && m_paused`) that emits continuous DoP silence without popping, so the DAC holds DoP lock for the whole pause. `resumePlayback()` discards the stale buffer under the barrier and re-prefills without calling `play()`. PCM / native DSD keep the `stop()`/`play()` pause path. With v1.4.5 + v1.4.6, every manual transport action (seek, FF, stop, pause) preserves DoP lock. **PCM / native DSD pause keeps the ring (v1.4.37, Viking)**: `pausePlayback()` requests the shutdown fade + silence, waits for the first silence buffer, sets `m_paused`, then `stop()`s — no `dropRing()`; `getNewStream()`'s pause-hold branch (silence, no pop) is no longer DoP-gated, so a late callback can't replay music; `resumePlayback()` keeps the ring (prefill re-armed only if the ring is below `m_prefillTarget`), arms the fade-in, `play()`, then clears `m_paused`. Before, both calls emptied the ring and a pause skipped forward by the whole buffer.
- **No stream interruption in quick-resume (v1.4.4)** — the same-format fast path keeps the SDK running for DoP and swaps the ring under the reconfigure barrier instead of `stop()`→`clear()`→`play()`. It calls `play()` only if the SDK was actually stopped (`m_playing == false`), so it can never hang (the v1.4.4 hang regression: it had skipped `play()` unconditionally).
- **Continuous marker phase (v1.4.4)** — `writeDopMarkers()` rewrites every output frame's marker byte (24-bit MSB) to a strictly alternating `0x05`/`0xFA` sequence, for **both** silence (`fillSilence`) and popped audio (after `m_ringBuffer.pop`), via a persistent `m_dopMarkerParity` shared across all paths. Eliminates the one-frame phase break at silence↔audio junctions (the residual tick seen under LMS). Safe because the marker carries no audio (DSD is in the low 16 bits) and the ring is always frame-aligned (the producer pushes whole stereo frames from track start, `clear()` resets to frame 0, and every pop/`bytesPerBuffer` is a multiple of `channels×3`), so rewriting marker parity on real audio is bit-transparent. Walks frames using the consumer-cached `m_cachedBytesPerFrame` (= channels×3).

## Hot-Path Performance

- **PCM fades around cuts in the middle of the music (v1.4.25)**, ported from DirettaRendererUPnP PR #98 (herisson-88): `getNewStream()` used to jump straight from a music buffer to a zero silence buffer and back on Stop/Pause/track skip — a step in the waveform heard as a click. `diretta/PcmFade.h` (copied unchanged from DRUP) provides 10 ms smoothstep ramps, exact Q16 integer gain, no allocation. `requestShutdownSilence()` arms a fade-out (`m_fadeOutRequest`/`fadeOutBuffer()`) consumed by `getNewStream()` before the shutdown-silence branch; `playOutShutdownSilence()` (now shared by `close()`, `stopPlayback()`, `pausePlayback()` and the same-format quick-resume path in `open()`) also drops the ring as soon as the worker reaches actual silence, instead of leaving it full of stale music a late callback could replay at full level. Fade-in (`m_fadeInRequest`/`fadeInBuffer()`) runs on the first music buffers after `resumePlayback()` and at the end of a rebuffering. DoP is unaffected: it already bypasses this whole mechanism (SDK kept running to preserve the marker stream, see DoP Handling above), and `pcmFadeLayout()` additionally gates on `m_cachedDopSilence` as defense in depth. No `flushForSeek()` exists in this project (unlike DRUP), so that part of the upstream fix does not apply here.
- **`DIRETTA_LOG_ASYNC_FMT`**: RT-safe logging macro using `snprintf` on a stack-local `char[248]`. Used in `sendAudio` and `getNewStream` callbacks instead of `DIRETTA_LOG_ASYNC` (which uses `std::ostringstream` → heap allocation). The legacy `DIRETTA_LOG_ASYNC` is kept for non-critical paths.
- **Underrun/rebuffering events off the RT thread** (ported from DRUP v2.5.16/PR#95): `getNewStream()` (the SDK's real-time worker thread) used to call `LOG_WARN` directly — a `std::cout`, i.e. a mutex, a possible page fault and a `write(2)` to a journal pipe from inside the audio callback. It now only raises bits in an atomic mailbox (`DirettaSync::consumeRtEvents()`, `RT_EVENT_UNDERRUN`/`RT_EVENT_REBUFFER_COMPLETE`, `alignas(64)` on its own cache line); `main.cpp`'s `logRtEvents()` drains it and does the actual logging, called right after every `sendAudio()` in the playback loops (there is no single per-buffer consumer loop here, unlike DRUP's threaded `audioThreadFunc()`, so the drain call is repeated at each of the 6 `sendAudio()` call sites instead of once).
- **PcmDecoder read-offset**: `m_dataPos` advances through `m_dataBuf` instead of `vector::erase()` on every `readDecoded()` call. Compaction only when `m_dataPos >= 64KB` (`DATA_COMPACT_THRESHOLD`). Eliminates O(n) `memmove` from the decode hot path.

## Gapless Playback Strategy

- **Shared decode cache**: `decodeCache`, `decodeCachePos`, `direttaOpened`, `audioFmt` persist across gapless same-format tracks (outside the chaining `while(true)` loop)
- **Same-format continuation**: If next track has same sample rate and channels, skip Diretta close/reopen — just keep pushing to the ring buffer
- **Format change**: Drain remaining cache, close Diretta, reopen with new format
- **STMd timing**: Sent at HTTP EOF, but decode cache may still have seconds of audio buffered — LMS handles track counter advancement
- **Clean end-of-track**: with no next track, the audio thread waits for one while the ring plays out, then calls `stopPlayback(false)` (fade + silence) once ≤ 10 ms are left (`END_PLAYOUT_LEFT_SEC`, deadline buffered + 2 s, re-armed while paused) — just before the ring runs dry, so no underrun (Roon treats underruns as errors and won't start the next track; LMS tolerates them). Until v1.4.33 it stopped after a fixed 2 s, which cut off whatever the ring still held beyond that (up to ~10 s with large buffers; found by masakik).
- **open() failure in gapless**: If `open()` fails during a format change in gapless chaining, `openFailedInGapless` flag prevents STMu from being sent after STMn. Without this, LMS receives STMn+STMu and skips to the next track.
- **Format-change drain bounded to the previous track (v1.4.28, issue #15)**: PHASE 1b decodes the next track's first frames into the shared cache *before* PHASE 2 detects a format change, so the drain must not empty the whole cache. `prevTrackCacheEnd` (sample index, set when chaining, adjusted on PHASE 6 compaction) marks where the old track ends; `oldFrames()` bounds the drain to it, and the new track's frames stay for the reopened sink's prebuffer.
- **Old track plays out before a format-change reopen (v1.4.34, masakik)**: `open()` with a new rate closes the SDK (`stop()`/`close()`), and any format change clears the ring, so reopening right after the cache drain threw away everything still buffered — up to the whole ring (3 s, 6 s at ≥176 kHz, rounded up to a power of two, or `--pcm-buffer-seconds`). PHASE 3 now waits (`waitOldTrackPlayout`, deadline = buffered time + 1 s, re-armed while paused) until `getBufferedSeconds()` ≤ 10 ms, then calls `stopPlayback(false)` (fade + silence, no underrun — the same sequence as a user stop followed by a track in another rate) before `open()`; it keeps reading/decoding the new track meanwhile via `continue` (HTTP keeps flowing, stall gate sees a full cache). The DSD chaining loop does the same (`dsdPlayoutChecked`), refreshing `lastDataTime` while the DSD reader is full so the raw-timing stall net doesn't fire.
- **Timed worker join**: `joinWorkerWithTimeout(1000ms)` replaces bare `m_workerThread.join()` in all format transition paths to prevent indefinite blocking when the SDK worker is unresponsive.

## Web UI

- Python 3 HTTP server on port 8081 (no external dependencies)
- Reads/writes `/etc/default/slim2diretta` (EnvironmentFile for systemd)
- Config format: `SLIM2DIRETTA_OPTS="--server 192.168.1.10 --name \"My Player\" -v"`
- **Player names with spaces** must be quoted in SLIM2DIRETTA_OPTS; `start-slim2diretta.sh` uses `eval exec` to preserve quoting
- `config_parser.py` has two parsers:
  - `ShellVarConfig`: KEY=VALUE lines (shared with DirettaRendererUPnP)
  - `CliOptsConfig`: single variable with CLI args (slim2diretta)
- Settings profile in `webui/profiles/slim2diretta.json`
- Install via `./install.sh --webui` or option 7 in interactive menu

## Important Notes

- Requires root/sudo for real-time thread priority
- Linux only
- Diretta protocol uses IPv6 link-local for target communication
- Diretta SDK is personal-use only - never commit SDK files
- Volume forced to 100% for bit-perfect playback
- The `diretta/` folder is shared code with squeeze2diretta and DirettaRendererUPnP
- No automated tests - manual testing with LMS + DAC
