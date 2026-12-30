# Changelog

All notable changes to slim2diretta are documented in this file.

## v1.4.39 (2026-12-30)

### Fixed

- **`RingAccessGuard`/`beginReconfigure()` handshake could let an audio read and a ring resize/clear run concurrently**, ported from DirettaRendererUPnP v2.5.32 (issue #103/PR #104, carlosqwqqwq — same shared `diretta/DirettaSync.cpp` bridge architecture, identical bug). Both sides announce intent by writing their own atomic and then reading the other's (`RingAccessGuard`'s `users_.fetch_add()` then re-checking `reconfiguring`; `beginReconfigure()`'s `m_reconfiguring.store(true)` then spinning on `m_ringUsers`) — a Dekker-style pattern that `acquire`/`release` alone does not protect against StoreLoad reordering on x86-64 TSO, ARM64 or RISC-V: each side could observe the other's pre-write state and believe it had exclusive access at the same time. Fixed by raising both sides of the handshake to `memory_order_seq_cst`; the bail-out and destructor decrements don't carry the exclusion guarantee and are correctly left alone, same as in DRUP's fix. Verified: clean build. No unit test suite in this repo to run against DirettaSync (same as prior ports of this file) — the race itself was reproduced and confirmed fixed in DRUP's own isolated repro against the identical pattern.

## v1.4.38 (2026-12-16)

### Fixed

- **Pause took effect only once the buffer had run dry, with `--cpu-decode` on the same core as `--cpu-other`** (Viking: Pi 5, AudioLinux confining slim2diretta to cores 2-3, `--cpu-decode 2 --cpu-other 2`; the watchdog logged `strm-p (pause) unresponsive for 4030 ms`, then a buffer underrun, music playing on for the whole buffer after Pause). As soon as a pause starts, `DirettaSync` refuses new audio; the audio thread's main push (PHASE 4) then got nothing accepted and looped straight back without waiting — and with a full decode cache the HTTP read doesn't wait either — so the thread spun at 100%. With `--cpu-decode` it runs at real-time priority, so on a core shared with the Slimproto thread it starved the very thread that was executing the pause, which could only finish once the ring had played out. The push now waits 1 ms when nothing was accepted, as it already did when the ring was full; same for the format-change cache drain. Not specific to v1.4.37: the spin existed before, and only blocks when the decode thread shares a core with the Slimproto thread.

### Added

- **Startup warning when `--cpu-decode` and `--cpu-other` share a core.** `--cpu-decode` raises the decode thread to real-time priority; on the Slimproto thread's core it can delay server commands (pause, stop…) while it fills the buffer. The warning suggests separate cores, or leaving `--cpu-decode` out so decoding follows `--cpu-other` at normal priority.

## v1.4.37 (2026-12-09)

### Fixed

- **Pause then Play skipped forward by the whole buffer** (reported by Viking: the skip matched his `--pcm-buffer-seconds`). For PCM and native DSD, `pausePlayback()` played the fade-out and then emptied the ring, and `resumePlayback()` emptied it again: everything buffered after the pause point — up to the whole ring, 3 s by default, 6 s at 176 kHz and above, or whatever `--pcm-buffer-seconds` sets — was never played. The ring was emptied so that a late SDK callback could not replay music at full level after the shutdown silence. The pause now keeps the ring: once the 10 ms fade-out has gone out, `m_paused` is set before `stop()`, and `getNewStream()` holds silence without popping whenever `m_paused` is set (previously DoP only), which covers that same late-callback window. Resume keeps the ring, re-arms the prefill only if it no longer covers it, and fades back in. Playback resumes where it paused, minus the 10 ms of the fade-out. DoP pause/resume is unchanged. Released without a hardware test.

## v1.4.36 (2026-12-08)

### Added

- **Startup warning for a CPU layout that starves slim2diretta's own threads** (found in Viking's logs: Pi 5, AudioLinux, `--thread-mode 23 --cpu-other 1`). The first `--cpu-other` core is used both for slim2diretta's Main/Slimproto threads and, passed to the SDK, for its secondary threads. With a no-sleep thread mode (2 NoShortSleep, 4 NoSleep4Core or 2048 NoSleepForce), those SDK threads spin at real-time priority, so a single shared core starves the control threads: startup stalled in the boot warmup before registering with the server (kernel `rcu_preempt self-detected stall` on that core; Roon found the player only after a minute or two) and Stop was handled about a second late. slim2diretta now logs a warning at startup in that case, suggesting a second `--cpu-other` core (e.g. `--cpu-other 1,0`; the SDK keeps the first one) or dropping the no-sleep modes. No behaviour change otherwise.

## v1.4.35 (2026-11-29)

### Fixed

- **Unbounded blocking in `HttpStreamClient::connect()` could freeze the whole Slimproto command loop.** Both the TCP handshake and the HTTP header read ran with no timeout at all — a relay that accepted the connection and then sent nothing would stall the single Slimproto command-dispatch thread indefinitely, since this `connect()` runs inline on it (including for a gapless next-track pre-connect while a track is already playing). Because that same thread reads every subsequent Slimproto frame, no command — `Stop` included — would be processed until the peer either responded or the TCP stack gave up on its own, with no bound either way. Found while checking whether DirettaRendererUPnP's PR #101 (a stalled-gapless-preload fix for `Stop`) applied here too — it doesn't directly (slim2diretta has no background preload thread or shared future to port that fix onto), but the underlying risk — an unbounded next-track network read blocking `Stop` — is the same category of problem. Fixed with a non-blocking `connect()` bounded by `poll()` (5s) and a `poll()`-gated header read with an overall deadline (10s, not just a per-byte one, so a peer trickling bytes slowly still eventually times out). Verified: a loopback listener that accepts and then stays silent now fails after ~10s instead of hanging; a normal fast HTTP/ICY response still connects in ~0ms with headers and `icy-metaint` parsed correctly; full build and manual smoke test clean. Not yet confirmed against a real stalled relay in the field — no such report exists for slim2diretta, this was found by inspection while reviewing the DRUP fix.

## v1.4.34 (2026-11-23)

### Fixed

- **End of the previous track cut off on a gapless sample-rate change** (reported by masakik, Fedora 44 / N150 / SDK 158, with Qobuz and with files from a NAS). When the next track had a different format, slim2diretta emptied its decode cache into the ring and then reopened the Diretta output as soon as the new track's prebuffer was ready. A rate change closes the SDK (`stop()`/`close()`), which threw away everything still in the ring — up to the whole ring: 3 s below 176 kHz, 6 s at or above (more after rounding to a power of two), or whatever `--pcm-buffer-seconds` sets. That is why a larger buffer made it worse (192→44.1 kHz cut with the default 6 s but not with 3 s; 96→44.1 kHz cut with 10 s), and why a short cut could go unnoticed in a quiet or reverberant ending. The PCM chaining loop now holds the reopen until the previous track has played out of the ring, while it keeps reading and decoding the new track (so the HTTP stream keeps flowing and the stall detection stays quiet). Once about 10 ms are left, it does the same clean stop as a user stop (`stopPlayback(false)`: 10 ms fade + silence, no underrun), then reopens in the new format. The wait is bounded (buffered time + 1 s, extended during a pause) and stops on a seek or stop. The same fix applies to gapless DSD rate changes (e.g. DSD64→DSD128), which lost up to the DSD ring (0.8 s by default). Transitions between PCM and DSD already went through the normal end-of-track path and were not affected. Confirmed on hardware by masakik for PCM (192→44.1→96→44.1→192 kHz, default buffer and `--pcm-buffer-seconds 10`); the DSD part is not yet tested.
- **End of the last track cut off when the queue ends** (found by masakik while testing the fix above, confirmed in his logs). With no next track, slim2diretta pushed the rest of the track into the ring, waited a fixed 2 s for a next track, then stopped (`stopPlayback(false)`, which fades and empties the ring). Everything beyond 2 s still in the ring was lost: about 1.8 s at 44.1 kHz with the default 3 s buffer, about 4 s at 192 kHz (default 6 s, rounded up to 7.3 s), about 10 s at 192 kHz with `--pcm-buffer-seconds 10`. The fixed wait dates from when the ring was 0.5 s. It now waits for a next track while the ring plays out and stops once about 10 ms are left — still just before it runs dry, so Roon (which treats an underrun as an error) is unaffected. A next track arriving during that wait is chained gapless as before. Bounded by buffered time + 2 s, extended during a pause. PCM only: the DSD path does not call `stopPlayback()` at the end of the queue and is unchanged. Confirmed on hardware by masakik (single 192 kHz track, and the 5-track rate-change sequence, default buffer; no underrun logged).

## v1.4.33 (2026-11-15)

### Added

- **Diretta Host SDK 158 compatibility check.** Every `Host/*.hpp` is identical to 157 except `Connection.hpp` (a second trailing defaulted parameter on `Connection::open()`, source-compatible and never called directly by this codebase) and `Release.hpp` (version number only) — no `DirettaSync` source changes needed.

### Changed

- **`CMakeLists.txt`'s SDK auto-detection no longer needs a `DirettaHostSDK_<version>` path list hand-maintained on every SDK release.** The previous hardcoded list (6 candidate paths per supported version) missed SDK 150 once already (see the "SDK 150 not found by auto-detection" fix below) and needed another 6-line block added for 158. Replaced with a generic glob across the same 6 base locations (`$HOME`, project dir, its parent, `/opt`, `$HOME/audio`, `/usr/local`): every `DirettaHostSDK_*` directory found is compared by its trailing version number, highest wins — the same approach DirettaRendererUPnP's Makefile already uses (`find ... | sort -V | tail -1`). A future SDK release needs no `CMakeLists.txt` change at all.

## v1.4.32 (2026-11-11)

### Added

- **`varpriotime` transfer mode**, ported from DirettaRendererUPnP v2.5.26 (PR #100, Koala887/Daniel). A variable-cycle transfer mode specified by priority cycle frequency in Hz instead of target cycle time in µs: exposes `Sync::configTransferVarPrioTime(std::uint32_t)` / `ProfileMaker::configTransferVarPrioTime(std::uint32_t)`. New `--prio-time <Hz>` CLI flag (default 300 Hz), wired through both the direct-`Sync` and `TargetProfile` code paths in `applyTransferMode()` and both WebUI profiles — same plumbing as every other `--transfer-mode` option.

### Changed

- **Minimum supported Diretta Host SDK raised to 155.** `configTransferVarPrioTime()` only exists from SDK 155 onward (absent from 147-150), and matching the DRUP PR as merged, the two call sites aren't behind the SFINAE/`if constexpr` compatibility guard this project normally uses for version-conditional SDK calls — so a build against SDK 147-150 now fails outright, not just the new mode. Left unguarded for the same reason as DRUP: self-installers already track current SDK releases closely, and AudioLinux/GentooPlayer's own package maintainers do too. Anyone still building against SDK 150 or earlier needs to download SDK 155+ first.

## v1.4.31 (2026-11-08)

### Added

- **Native Ogg FLAC support, chained radio streams included.** Lossless internet radio stations sending Ogg FLAC (e.g. Riverside Radio) stopped after the first song, or partway through one (reported by Auke): slim2diretta did not advertise `ogf`, so LMS transcoded the stream with its stock `flac --ogg | sox` rule, and `flac` stops at the end of the first logical Ogg stream, while these stations start a new one with every song. Squeezelite advertises `ogf` and gets the stream passed through untouched, which is why it was not affected (confirmed by Auke with `ps` on the LMS host). slim2diretta now advertises `ogf`; LMS sends it with the FLAC format code `f`, and the new `OggFlacDecoder` in front of the FLAC decoders (native and FFmpeg) recognises the Ogg capture pattern and unwraps the pages into a native FLAC stream, written from RFC 3533 and the Xiph FLAC-to-Ogg mapping. New links with the same format keep feeding the same decoder, so this works with any libFLAC version (libFLAC only decodes chained Ogg from 1.5). Total samples and MD5 are cleared from the emitted STREAMINFO so the decoder does not stop at the first song's length. A link with a different format ends the stream cleanly for now (logged). Plain FLAC is passed through unchanged. Verified offline, bit-exact, with libFLAC-encoded test streams (single link, 3 chained links, 16-bit/44.1 kHz, random chunk sizes), through both the native and the FFmpeg backends; verified on a live station by Auke (hours of Riverside Radio).
- **Start threshold requested by LMS is now honoured.** The `outputThreshold` field of `strm-s` (tenths of a second) was parsed but ignored. LMS sets it for live streams — 2 s for Ogg FLAC radio — because a real-time source never refills the buffer faster than it plays: the cushion built before starting is all there is. slim2diretta started after about 0.8 s and could underrun straight away (seen by Auke right after a restart). The threshold is now a minimum for both the prebuffer and the `DirettaSync` prefill (allowed up to 3/4 of the ring, instead of the usual 1/4 cap), including on a same-format quick resume. It never lowers the defaults or `--pcm-prefill-ms`; DSD is unaffected. The value is shown in the `strm-s` log line.

- **Diretta Host SDK 157 support.** SDK 157 removed the `ifno` (host interface number) parameter of `Sync::open()` — slim2diretta always passed 0 — and appended two optional custom-socket pointers, so the build failed (reported by Auke). `sdkOpen()` now detects that signature at compile time (SFINAE, same pattern as the SDK 155 port) and calls it without `ifno`, leaving the socket pointers at their `nullptr` defaults. The other header changes in 157 (`Find` socket constructor now takes a pointer, new `Find::Setting::RequestMS` initialised by the SDK's own `Setting()` constructor) do not affect this codebase. The CMake search list gained `DirettaHostSDK_157` ahead of 155. Clean build verified against SDK 157, 155, 150 and 149, and auto-detection of 157; confirmed on hardware by Auke.

### Fixed

- **FFmpeg backend (`--decoder ffmpeg`) lost decoded audio at the end of every stream.** Two bugs, found while testing the Ogg FLAC support offline: (1) FFmpeg's FLAC parser consumes all the input it is given but returns at most one frame per call, so frames pile up inside it, and `FfmpegDecoder` flushed it only once at EOF — every frame but one still in the parser was dropped; it now flushes until the parser returns nothing. (2) Once the decoder reported EOF, `readDecoded()` returned nothing and `isFinished()` was already true, even with decoded samples still waiting in the output buffer; both now wait for that buffer to be read. How much was lost depended on how fast the stream arrived (in the offline test, from 2048 to 22528 of 48000 frames reached the output); after the fix every frame comes out, bit-exact. Applies to every codec decoded through FFmpeg, not only FLAC. The native decoders were not affected.
- **Ogg Vorbis did not play at all with `--decoder ffmpeg`.** `FfmpegDecoder` has no Ogg demuxer: it handed the raw Ogg pages to the Vorbis codec, which never got its header packets and failed with `Extradata missing` / `Decoder error`. Since `ogg` is advertised to LMS whenever libvorbisfile is built in, LMS sent Ogg Vorbis untouched and playback stopped (seen by Auke when LMS moved from a dead Ogg FLAC radio stream to an Ogg Vorbis one). Ogg Vorbis now always goes to the native `OggDecoder` when it is built in, as raw PCM already does. Verified offline with a libvorbis-encoded stream fed in random chunk sizes.

## v1.4.30 (2026-11-01)

### Fixed

- **Mid-stream reconnect on compressed streams only ever tried once.** A reconnect that recreates the decoder (FLAC/MP3/OGG/AAC) clears `formatLogged`, which also disabled the stall-recovery block, so attempts 2 and 3 never ran and the 10 s format-detection net aborted the stream. The block now keeps running during that re-detection; once all attempts are used, the format-detection net does the same clean abort as before.
- **Reconnect decision ignored audio in the ring buffer.** The 3 s buffer-health gate from v1.4.17 only counted `decodeCache`, so a stream was hung up after 5 s of silence even with a large `--pcm-buffer-seconds` still holding plenty of audio. It now counts `decodeCache` plus the ring (new `DirettaSync::getBufferedSeconds()`).
- **Diretta target stayed held after a stalled stream was abandoned.** After the format-detection abort sends `STMn`, LMS may never follow up, so the SDK kept playing silence and the 5 s idle release never started until the user pressed Stop or Next. The abort now starts the idle release timer (`lastStopTime` became atomic, since the audio thread now writes it too).
- **`FlacDecoder` recreated the libFLAC decoder on every poll while no data arrived** during metadata detection (about 330 times per second, and that many retries logged with `-v`). It now retries only when new input has arrived.
- **Format-detection abort message reported the track's byte total** instead of the bytes received since the last reconnect. The value sent to LMS is unchanged.
- **Documented buffer defaults were wrong** in the README, `--help` and the web UI: PCM buffer is 3 s (6 s above 176 kHz), not 0.5 s; PCM prefill is 500 ms, 800 ms for compressed sources (1000/1500 ms above 176 kHz), not 80 ms; DSD prefill is 150 ms, not 200 ms. No behaviour change.

### Removed

- Unused `APP_VERSION` variable in `install.sh`.

## v1.4.29 (2026-10-30)

### Fixed

- **Left/right channels could end up swapped after a partial ring-buffer write**, ported from DirettaRendererUPnP v2.5.16 (PR #95, "whole-frame ring pushes" — the one part of that PR the v1.4.22 port had left out). The PCM push helpers in `DirettaRingBuffer` (`push24BitPacked()`, `push16To32()`, `push16To24()`, `push()`) limited a write to what fit in the ring per *sample* (per byte for the direct copy), and `getFreeSpace()` keeps one byte in reserve, so a nearly full ring could accept an odd number of samples on a stereo stream. Callers in `main.cpp` advance only by whole frames, so the leftover sample was sent again on the next push and every following frame came out shifted by one channel — left and right swapped until the next `open()`. Unlikely with the default 3 s buffer (every push is gated on a ≤95% buffer level, which leaves far more than one chunk of room), but reachable with a small `--pcm-buffer-seconds`. Fixed: the helpers take the channel count (frame size for `push()`) and only ever write whole frames; `DirettaSync::sendAudio()` passes it. Raised while investigating a channel-swap report (Meridimac, RPi5 Host + RPi4 target on diretta-alsa-target 148_21); whether this is the cause there is still unconfirmed.

## v1.4.28 (2026-10-14)

### Fixed

- **FLAC decode loop could spin at 100% CPU and let playback drain to silence** (issue #14, masaki-k1968). `FLAC__stream_decoder_process_single()` returns `true` when the read callback aborts during the frame-sync search, and keeps returning `true` without doing anything while the decoder stays in `FLAC__STREAM_DECODER_ABORTED`. `FlacDecoder::readDecoded()` only checked for `ABORTED` when `process_single()` returned `false`, so this case went unhandled: once more HTTP data arrived, the loop spun forever with input available but no output, the PCM buffer drained to 0% and LMS kept advancing over silence. Intermittent, seen after many hours of continuous playback. Fixed: the decoder state is now checked after every `process_single()` call regardless of its return value, so `ABORTED` always takes the existing rollback-to-last-confirmed-frame + `flush()` path. Decoded PCM is bit-identical on the normal path. Verified by the reporter: 24 h of continuous playback with no stop. Not applicable to `--decoder ffmpeg`, which has no equivalent sticky state.
- **Gapless transition with a sample-rate change cut off the start of the next track** (issue #15, masaki-k1968). PHASE 1b decodes the next track's first frames into the shared `decodeCache` before PHASE 2 detects the format change, so the format-change drain pushed those new-format frames to the old-format sink as if they were the previous track's tail — up to ~1.15 s at 96 kHz observed on 44.1 ↔ 96 kHz transitions, lost when the sink was reopened. Fixed: the end of the previous track's audio in the cache is recorded when chaining (`prevTrackCacheEnd`, kept in step with PHASE 6 compaction), and the drain stops there; the new track's frames stay in the cache for the reopened sink's prebuffer. Decoder-agnostic (native and FFmpeg backends alike). Verified by the reporter on 44.1 → 96 kHz and 96 → 44.1 kHz transitions.

## v1.4.27 (2026-10-07)

### Fixed

- **SDK 155 source compatibility**, ported from DirettaRendererUPnP v2.5.23 — same root cause and fix (both projects inherit `DIRETTA::Sync` directly). Four breaking API changes in Diretta Host SDK revision 155, resolved at compile time via SFINAE/`if constexpr`, so `diretta/DirettaSync.cpp` builds unmodified against SDK 149, 150 and 155 — no version pinning needed: (1) `Sync::open()` gained a trailing `bool diswork` parameter, no default (two call sites here, `openSyncConnection()` and `reopenForFormatChange()`, both need the explicit `static_cast<DIRETTA::Sync&>(*this)` since `DirettaSync::open(const AudioFormat&)` hides the SDK's `open()` by name); (2) `Sync::Info::supportMSmode` (a bitmask field on SDK ≤150) became three separate boolean methods (`checkSinkSupportMSmode1()`/`2()`/`3()`); (3) `Find::Setting::Name` was removed outright with no replacement — purely cosmetic (3 of 4 construction sites in this codebase never set it anyway). Verified: clean build against SDK 149, 150 and 155.

## v1.4.26 (2026-09-30)

### Fixed

- **WebUI: `_send_redirect()` could 500 on a non-ASCII flash message, and Restart/Stop never worked on OpenRC** (issue #99 on DirettaRendererUPnP, harmonyosnews — this project shares the identical `webui/diretta_webui.py` codebase). Two independent bugs: (1) `http.server` encodes response headers as latin-1, so any accented character in a save/restart/stop message raised `UnicodeEncodeError`, turning the 303 redirect into a 500 — now percent-encoded via `urllib.parse.quote()`, keeping `/?&=` unescaped so the query string stays intact; (2) `restart_service()`/`stop_service()` were hardcoded to `systemctl`, so the buttons silently did nothing on GentooPlayer/Gentoo/Alpine (OpenRC) — ported slim2UPnP's already-proven `shutil.which()`-based systemd/rc-service detection. Same two fixes ported to DirettaRendererUPnP.

## v1.4.25 (2026-09-22)

### Fixed

- **Clicks when PCM playback is cut or restarted in the middle of the music**, ported from DirettaRendererUPnP PR #98 (herisson-88) — same root cause, same architecture (`getNewStream()` inherits `DIRETTA::Sync` directly in both projects), same fix. `getNewStream()` used to jump straight from a music buffer to a zero silence buffer and back on Stop, Pause and a track skip — a step in the waveform, heard as a click. New `diretta/PcmFade.h` (copied unchanged from DRUP): 10 ms smoothstep ramps, exact Q16 integer gain, no allocation in the callback thread. Fade-out now runs before every shutdown silence (`close()`, `stopPlayback()`, `pausePlayback()`, the same-format quick-resume path in `open()`) via `requestShutdownSilence()`/`fadeOutBuffer()`; a companion fix, `playOutShutdownSilence()`, drops the ring as soon as the worker reaches actual silence instead of leaving it full of stale music that a callback landing in a narrow timing window could replay at full level. Fade-in runs on the first music buffers after a resume from pause and at the end of a rebuffering. DoP is untouched: `pausePlayback()`/`stopPlayback()`/`resumePlayback()` already bypass this whole mechanism for DoP (the SDK is kept running to preserve the marker stream), and the new `pcmFadeLayout()` additionally gates on `m_cachedDopSilence` as defense in depth. No seek-flush equivalent to `flushForSeek()` exists in this project, so that part of the DRUP fix does not apply here. `kill -USR1`/`dumpStats()` now reports fade-out/fade-in counters. Verified: clean build against SDK 149 and SDK 150.

## v1.4.24 (2026-09-09)

### Fixed

- **`install.sh`'s `get_libdir()` sent Fedora aarch64 hosts (Raspberry Pi) to the wrong FFmpeg library directory**. Fedora/RHEL use `/usr/lib64` on every 64-bit architecture they ship — x86_64, aarch64, ppc64le — not just x86_64, but `get_libdir()` only routed there when `uname -m = x86_64`; on aarch64 a from-source FFmpeg build installed to `/usr/lib` instead, where `pkg-config` (which only searches `/usr/lib64/pkgconfig` on Fedora) can't find it. Same bug found and fixed in DirettaRendererUPnP's `install.sh` (reported there by simonhiggs, where it additionally tripped a false "FFmpeg version mismatch" build abort — no equivalent guard exists in this project's CMake build, so the practical effect here is just `pkg-config`/downstream tooling not finding the library, not a build failure). `get_libdir()` now checks only for `/usr/lib64`'s existence; Debian/Ubuntu, which don't have a real `/usr/lib64` on any arch, are unaffected.

## v1.4.23 (2026-09-08)

### Added

- **`install.sh` now offers building FFmpeg from source with the full DSD decoder set**, instead of only ever installing the distro package (`ffmpeg-free-devel` on Fedora). slim2diretta itself never needs FFmpeg's DSD decoders — DSD is parsed natively — but that package installs a system-wide shared library, and any other program on the same host that links against system FFmpeg (`DirettaRendererUPnP` included) inherits whatever decoder set it was built with. Root cause of a same-day incident: Fedora's `ffmpeg-free-devel` omits `dsd_lsbf_planar`/`dsd_msbf_planar` (the ones a real `.dsf` file actually needs); installing it via this script silently replaced a complete FFmpeg that had been built from source, breaking DSD playback in DirettaRendererUPnP on the same machine. `build_ffmpeg_8_minimal()` is ported from DirettaRendererUPnP's own `install.sh` (same decoder/demuxer list on purpose), offered as the default choice, with an explicit warning before falling back to the distro package.

## v1.4.22 (2026-09-08)

### Fixed

- **Three bugs ported from DirettaRendererUPnP v2.5.16 (PR #95)** — found while checking whether DRUP's latest release could also affect this codebase, since the shared `diretta/` layer (`DirettaSync.cpp/h`, `DirettaRingBuffer.h`) is a copy of DRUP's, not a symlink, and had not been re-synced against these particular fixes:
  1. **S24 alignment hint didn't survive `clear()`** — `clear()` (called on every `resize()`, but also on any resume that doesn't go through a full `open()`) reset `m_s24Hint` to `Unknown` along with the rest of the S24 detection state. A resume during a quiet passage could then time out into the wrong alignment with no hint left to fall back on — full-scale noise once real audio returned, on a codebase where every decoder is actually always MSB-aligned. Fixed: `clear()` now keeps the hint (`m_s24PackMode = m_s24Hint` instead of `Unknown`); only `resize()` forgets it, since a new format is the one case where the caller genuinely re-sets it via `setS24PackModeHint()` right after. The blind fallback default (when even the hint is unset) was also flipped from `LsbAligned` to `MsbAligned`, matching what every decoder here produces.
  2. **`configureSinkPCM()` crashed the whole process on total negotiation failure** — `throw std::runtime_error("No supported PCM format found")`, uncaught by any of the three `open()` call sites in `main.cpp`. Now returns `bool`; `open()` returns `false` and the existing per-track failure handling takes it from there, same as `configureSinkDSD()` already did. Also switched from the old flat 32→24→16 fallback order to one that depends on the source depth (32-bit source: 32→24→16; 24-bit: 24→32→16; 16-bit: 24→16→32) — 32-bit is still never offered *first* to a 16/24-bit source (the existing guard against DACs that announce 32-bit but are physically 24-bit), but it's now tried as a genuine last resort instead of refused outright, which is lossless for us and beats a 16-bit truncation on a sink that refuses 24-bit.
  3. **`getNewStream()` (the SDK's real-time worker thread) called `LOG_WARN` directly** for underrun/rebuffering-complete — a `std::cout`, i.e. a mutex, a possible page fault and a `write(2)` syscall from inside the audio callback. It now only raises bits in a new atomic mailbox (`DirettaSync::consumeRtEvents()`), drained by a new `logRtEvents()` helper in `main.cpp` called right after every `sendAudio()` in the playback loops (6 call sites — this codebase doesn't have a single per-buffer consumer thread the way DRUP's `audioThreadFunc()` does).

  Verified: clean rebuild with zero warnings against SDK 150 (`cmake .. && make`), and each fix checked directly against the equivalent, already-shipped DRUP code before porting — no unit test suite in this repo to run against (DRUP's `DirettaRingBuffer.h`/`DirettaSync.cpp` tests don't apply to this codebase's own copy).

## v1.4.21 (2026-09-06)

### Fixed

- **~50s connection stall on Diretta Host SDK 150.x** (PR #11). Ported from the confirmed fix on `DirettaRendererUPnP` v2.5.15 (PR #89) — same Diretta bridge architecture, down to identical function/variable names, so both of the bugs Yu Harada root-caused there were present here too. Two distinct bugs:
  1. **`DirettaSync::statusUpdate() override` was an empty stub** (`{}`), silently swallowing the base class's notification that `Sync::connectWait()` waits on — the actual cause of the stall. Confirmed on DRUP via a live packet capture during a stall: the real UDP negotiation with the target completed and streamed normally within ~1s the entire time; `connectWait()` was simply never woken up despite the connection already being good, and sat out its full internal timeout every time. Fixed by chaining to the base class: `void statusUpdate() override { DIRETTA::Sync::statusUpdate(); }`.
  2. **`configureSinkPCM()`/`configureSinkDSD()` called `setSinkConfigure()` before `setSink()`** — the wrong order per Yu's explicit guidance ("if you call `Sync::setSink`, you must also call `Sync::setSinkConfigure`" — after, not before). SDK 149's own uninitialized-flag bug apparently tolerated the wrong order; SDK 150 fixed that flag, exposing it. A separate, also-real correctness bug regardless of whether it contributes to the stall. The format `configureSinkPCM()`/`configureSinkDSD()` determine via `checkSinkSupport()`'s trial-and-error is now stashed in a new `m_pendingSinkFormat` member and applied via `setSinkConfigure()` once, right after `setSink()` succeeds in `open()`.

  Both fixes live in the shared `diretta/` layer (`DirettaSync.h`/`.cpp`), so they also apply to any other front-end built on it. **Confirmed working on real hardware by Dominique** — same fix DRUP verified independently (SDK 150_4, DDC-0 target firmware 150_1).

- **SDK 150 not found by auto-detection** — the hardcoded SDK search path list only checked for `_149`/`_148`/`_147` by exact directory name, so SDK 150 required setting `DIRETTA_SDK_PATH` explicitly. Added the same 6 path patterns for `_150` ahead of `_149`, keeping every older version as a fallback. Verified: full clean build (configure + compile + link) against SDK 150 with no env var override — the only breaking SDK API change (`SyncBuffer`) doesn't affect this codebase, which inherits `DIRETTA::Sync` directly.

## v1.4.20 (2026-08-27)

### Fixed

- **ReplayGain (v1.4.19) caused heavy distortion on real hardware** — reported by Dominique the same day v1.4.19 shipped. Root cause: every decoder in this codebase outputs MSB-aligned int32 PCM (real audio in the upper 3 bytes, low byte always zero), and `DirettaRingBuffer::detectS24PackMode()` auto-detects 24-bit alignment by checking that low byte is reliably zero across a probe window — the ring buffer's own comment already named this exact risk ("digital volume applied to MSB-aligned data, introducing non-zero noise in the LSB byte"). The gain multiply's round-to-nearest smeared real (if individually inaudible) precision into that byte, and whatever this did to the detector's confidence in some cases was enough to land the ring buffer on the wrong alignment — audible as heavy distortion, with volume control also seemingly inert since the same corruption dominated regardless of level. Fixed by masking the low byte to zero after the gain multiply: costs nothing audible (24-bit output only ever transmits the upper 3 bytes regardless of alignment, so that byte is discarded either way) and keeps the zero-padding invariant intact so the ambiguous-detection path is never reached at all.
- **User-volume changes took up to a minute or more to become audible, only really landing after stopping and restarting the track** — reported by Dominique once the distortion above was fixed. Root cause: gain was applied when decoding into `decodeCache`, which can buffer nearly an entire CD-quality track ahead of actual playback (`DECODE_CACHE_MAX_SAMPLES`) — a live `audg` volume change only affected samples decoded *after* the change, so its audible effect lagged behind by however deep the cache already was. Track ReplayGain itself was unaffected (fixed per track, doesn't need to be "live"), but the live user-volume half of the feature was effectively unusable. Fixed by moving gain application to all 4 `sendAudio()` call sites instead, via a new `prepareForSend()` helper: `decodeCache` now stays gain-free at all times, and gain is applied to a small staging buffer immediately before each push, bounding the lag to `DirettaSync`'s own (much shallower) buffer depth. Safe against partial `sendAudio()` writes since `decodeCache` itself is never mutated — a retry just re-copies and re-gains the same still-clean source frames from the advanced position.

## v1.4.19 (2026-08-27)

### Added

- **ReplayGain / digital volume control (opt-in, `--enable-replaygain`)** — reported repeatedly by users (Didier/ds21 among others) that LMS's ReplayGain simply had no effect through slim2Diretta, and there was no way to control volume digitally either. Both are by design in strict bit-perfect mode: LMS doesn't bake ReplayGain into the PCM bytes it sends, even when transcoding — it sends the gain as a separate value over Slimproto (`strm-s`'s per-track ReplayGain field, and `audg`'s live user-volume gain) expecting the *player* to apply it, which slim2diretta deliberately never did. This adds an opt-in feature (off by default — default behaviour is completely unchanged) that applies both: the per-track ReplayGain LMS computes (previously parsed by nothing — the accessor existed but was never called in the `STRM_START` handler) combined with the live user-volume gain from `audg`, but only when LMS signals digital volume control via the `dvc` flag (respecting a user's choice of analog/hardware volume control when `dvc=0`, rather than double-attenuating). Applied to decoded PCM as a single 16.16 fixed-point multiply with round-to-nearest and saturation — no floating point in the hot path, consistent with the rest of the codebase. **DSD is never affected regardless of this setting** — there is no bit-perfect way to scale a 1-bit delta-sigma stream, and DSD tracks don't pass through the code path this touches at all. A gapless-transition race was caught and fixed during implementation: the next track's `STRM_START` can arrive (on the Slimproto thread) while the audio thread is still draining the *current* track's tail (the post-EOF drain loop), which could apply the wrong track's gain to a few dozen milliseconds of audio at the boundary — fixed by snapshotting the track's ReplayGain once at the start of its own processing loop, while still reading live user-volume gain per chunk so mid-track volume changes keep working normally. Enable via `--enable-replaygain` CLI flag, `SLIM2DIRETTA_OPTS` config, or the Web UI's new "ReplayGain / Digital Volume" section.

## v1.4.18 (2026-08-26)

### Added

- **GCC16-built SDK variant support + toolchain compatibility check** — sheviks (GitHub issue #10) reported that Diretta SDK v149's GCC16-built static libraries (`libDirettaHost_x64-linux-16v3.a` etc., alongside the existing GCC15 ones) measurably improved sound quality on his setup, and asked whether a system-GCC-version check would be worth adding given the untested risk of mixing a GCC16-built static lib with an older host toolchain. `-DARCH_NAME=x64-linux-16v3` (and the aarch64/riscv64 GCC16 equivalents) already worked with no code change — CMake's variant selection was already generic. What was missing was the safety check: CMake now parses the GCC major version embedded in the selected variant name and compares it against the system's actual `gcc -dumpversion`, warning (non-fatal) when the system toolchain is older than a **GCC16+** variant, since a static lib built with a newer GCC can reference `libstdc++` symbol versions the installed runtime doesn't have — a failure that would surface at runtime (`GLIBCXX_3.4.xx not found`) rather than at build time, and independent of whether slim2diretta itself is built with gcc or clang (`LLVM=1` still links against the system libstdc++). The check is deliberately silent for the existing GCC15-vs-older-system combination, which has years of proven field use with no reported issues — only the new GCC16 territory is unverified. Auto-detection still defaults to GCC15 variants; GCC16 remains opt-in via `-DARCH_NAME=`.
- **`install.sh` ARCH_NAME passthrough** — the CMake-level GCC16 support above had no way through the installer script: `build_slim2diretta()` only forwarded `LLVM=1`, so anyone using `install.sh` (the primary path for most users) had no supported way to try the new variant without bypassing the installer and invoking `cmake` by hand. Added an `ARCH_NAME` environment-variable passthrough mirroring the existing `LLVM=1` convention — `env ARCH_NAME=x64-linux-16v3 ./install.sh -b` — wired into the single `build_slim2diretta()` function shared by every entry point (`--full`, `--build`, `--update`, interactive menu), so one change covers them all.

## v1.4.17 (2026-08-18)

### Fixed

- **Mid-stream stall recovery false-positived on bursty sources, causing audible clicks (regression, v1.4.15/v1.4.16)** — reported by simonhiggs: after v1.4.16 fixed BBC iPlayer's outright playback failure, the stream played but with frequent tiny skips and clicks, roughly every 6-17s. Logs showed the mid-stream stall recovery reconnecting on a clockwork cycle even though the ring buffer never dropped below ~95% full — right before the first "stalled 5001ms" warning, the decode cache alone held 711,680 frames (~14.8s of buffered audio). Root cause: the stall timer only measured elapsed time since the last raw HTTP socket read, with no awareness of how much already-decoded audio was still buffered ahead. Lyrion's relay for this particular internet-radio plugin delivers AAC data in bursts with gaps regularly exceeding the 5s timeout — normal behaviour for that source, not a stall — but every gap was treated as dead-stream recovery: HTTP reconnect plus a full decoder/format re-detection, each one an audible glitch, even though the local cache had 10+ seconds of margin and needed nothing. Fixed by gating the reconnect on actual buffer health: only reconnect once the decode cache has drained to ≤3s of remaining audio (`MIDSTREAM_STALL_MIN_CACHE_SEC`), regardless of how long the HTTP side has been quiet. A source that bursts within its cache margin now plays straight through with no reconnect; a genuinely dead stream still recovers once the cache actually runs low, same as before. DSD's stall path is unaffected — it has no equivalent deep cache to check against, so its raw-timing heuristic remains appropriate there.

## v1.4.16 (2026-08-16)

### Fixed

- **v1.4.15's mid-stream reconnect broke compressed-format streams (regression)** — reported by simonhiggs: BBC iPlayer via Lyrion (LMS-transcoded to AAC) failed to play on v1.4.15, while plain relay radio stations were unaffected; reverting to v1.4.14 fixed it. Root cause: when a FLAC/MP3/OGG/AAC stream hit the v1.4.15 mid-stream stall recovery, the audio-read loop reset `formatLogged = false` to force re-detection of the fresh container from the reconnected HTTP response, but never reset `formatDetectStart` — the timestamp the *separate* pre-format-detection stall safety net (`FORMAT_DETECT_TIMEOUT_MS`, 10s) measures against. That timestamp was still set to when the track originally started, already stale by the time a mid-stream reconnect happens (the mid-stream path only triggers once format detection has *already* succeeded once). So on the very next loop iteration after any successful mid-stream reconnect, the stall safety net saw `!formatLogged` with an already-expired 10s window and aborted the stream immediately — before the fresh decoder had a chance to see a single byte of the new connection. Only hit compressed containers (raw PCM keeps its decoder, never resets `formatLogged`) and only when a mid-stream stall/reconnect actually occurred, which is why plain relay stations were unaffected but BBC iPlayer's transcoded stream (apparently prone to brief upstream hiccups) tripped it reliably. Fixed by resetting `formatDetectStart` alongside `formatLogged` when the decoder is recreated post-reconnect, giving the fresh container a real 10s detection window. DSD's reconnect path was not affected — it uses a single unified stall timer for both phases, correctly reset on reconnect already.

## v1.4.15 (2026-08-11)

### Fixed

- **Mid-stream stall recovery for PCM/FLAC and DSD** — playing internet radio relayed through LMS could hang silently forever if the upstream source hiccupped without LMS closing the TCP connection: the keepalive kept the socket looking "connected", `HttpStreamClient::readWithTimeout()` just kept returning 0, and neither the PCM/FLAC nor the DSD audio-read loop had any protection once the format had already been detected and playback had started (the existing `FORMAT_DETECT_TIMEOUT_MS` safety net only covers the window *before* format detection — DSD had no protection at all, not even in that window). Fixed by adding a 5s/3-attempt stall timer to both loops: on prolonged silence, `HttpStreamClient::reconnect()` (new method, replays the original LMS-provided server/port/HTTP request from the initial `strm-s`) re-establishes the connection. Raw PCM keeps feeding the same decoder (no container to reparse); FLAC/MP3/OGG/AAC and DSD (DSF/DFF) get a fresh decoder/reader instance and re-run format detection, since the reconnected response starts a new container — `DirettaSync`/the ring buffer stay open and untouched throughout, so there's no audible glitch beyond the reconnect gap itself. After 3 failed attempts, falls back to the existing clean-abort behaviour (`STMn`, disconnect, let the next `strm-s` cold-start). Found and fixed following review of the equivalent DirettaRendererUPnP fix (PR #84 by hoorna/Alfred, v2.5.11) — the two projects share the same class of bug but not the same architecture (no FFmpeg `av_read_frame()`/`AVIOInterruptCB` here; LMS is the sole upstream, not an arbitrary proxied URL), so this is an independent implementation adapted to `HttpStreamClient`/Slimproto rather than a port.

## v1.4.14 (2026-07-21)

### Fixed

- **Heartbeat log was never actually throttled** — the "once per minute" guard was keyed on the LMS server timestamp (`if (ts == 0 || ts >= lastLoggedTs + 60000)`), but LMS commonly sends `ts=0` continuously, so the first branch matched every time and *every* heartbeat was logged. Throttling now uses `steady_clock`, so it really is one line per minute regardless of what the server puts in the timestamp field. Log-only change — no functional impact on playback. (Same approach already used in slim2UPnP.)

### Changed

- **Licence made explicit per file** — the sources under `src/` carried no licence marker. Added the standard SPDX header (`SPDX-License-Identifier: MIT`) plus the copyright line to the 25 files under `src/`, and normalised the holder in `LICENSE` to the official form `Dominique COMET (cometdom)` (previously just "Dominique"), consistent with the sibling projects. **Licence terms are unchanged (MIT)** — this only makes the existing terms explicit. `diretta/` is deliberately left untouched: it wraps the proprietary Diretta Host SDK (personal use only), so a blanket MIT header there would be misleading.
- Version updated to 1.4.14

## v1.4.13 (2026-07-05)

### Added

- **Freeze diagnostic watchdog (rapid-seek freeze investigation)** — v1.4.12's non-blocking `recv()` fix helped (the audio thread now reaches the HTTP-connect stage that earlier builds froze before) but did **not** fully close the rapid-seek freeze. Two fresh logs show playback still wedges right after `[HTTP] Stream connected`, before the format is decoded — and, decisively, the 10 s format-detection stall timeout never fires, which proves the thread is **blocked** (not spinning) *before* it reaches that loop. The remaining stuck call is one of a small set of candidates that asynchronous logging cannot disambiguate, and the affected user runs GentooPlayer (no SSH, no gdb), so a normal backtrace isn't available. This release adds a self-contained diagnostic: a low-priority watchdog thread times how long each Slimproto stream-command handler has been running and, if one stalls beyond 4 s (a handler never legitimately runs that long), dumps **every thread's backtrace straight into the log** — the same output stream the normal logs use — so the exact frozen frame is captured with no external tooling. Built with `-rdynamic` so application and library frames are named directly in the dump. The watchdog has **no effect on the audio path** and only acts on an actual stall; it can be turned off at configure time with `-DENABLE_FREEZE_WATCHDOG=OFF`. There is no functional change to playback in this release — it exists to capture the final piece of the freeze diagnosis.

## v1.4.12 (2026-07-03)

### Fixed

- **Playback freeze after rapid seeks — the actual root cause (blocking `recv()` racing `disconnect()`)** — v1.4.11's SDK-control serialization was a real fix but did **not** stop PEETR's freeze (confirmed on v1.4.11). Two fresh logs re-pointed the diagnosis: `[DirettaSync] ========== OPEN ==========` is logged synchronously (`std::endl`, always flushed), yet the frozen audio thread never logged it → it was stuck **before `open()`**, in the HTTP-read phase, not in SDK control. Root cause: `HttpStreamClient::readRaw()` did a **blocking** `recv(m_socket, …, 0)`. It is only ever reached via `readWithTimeout()`, which already `poll()`ed the socket — but `m_socket` has no lock, so on a rapid seek the Slimproto thread's `STRM_STOP` handler calls `httpStream->disconnect()` (closes the fd) and the next `connect()` can reuse that fd number, all **between** the `poll()` and the `recv()`. The blocking `recv()` then wedges on the swapped/empty socket forever, so the audio thread never returns to check `audioTestRunning`, and the unbounded `audioTestThread.join()` in the seek handler froze the whole Slimproto loop (log ends on `[Seek] Waiting for audio thread to finish...`), requiring a service restart. This is an HTTP-socket race entirely separate from the v1.4.11 SDK-control race — both were real, but only this one caused the freeze — which is exactly why the trigger is seeks **< ~2 s apart** (the only way to hit the close/reuse window). Fix: `readRaw()` now uses `recv(…, MSG_DONTWAIT)` and treats `EAGAIN`/`EWOULDBLOCK` as "no data this tick, retry". Since `readRaw()` is reached only after a successful `poll()`, this never loses data on the normal path; it simply guarantees the call can no longer block, so the audio thread always returns promptly to observe a stop. Header reads (`getResponseHeaders()`) use a separate recv path and are unchanged. (A poll-gated read should be non-blocking regardless — the blocking `recv()` was a latent bug.)

## v1.4.11 (2026-07-02)

### Fixed

- **Playback freeze after rapid seeks — the real fix (serialize SDK control)** — the v1.4.9 format-detection timeout did **not** resolve PEETR's freeze (confirmed on v1.4.10, LMS 9.1.1 + Qobuz). Two real logs pinned the true cause. It is **not** a stalled stream — it is a **concurrency race with no serialization**: on a manual seek the `STRM_STOP` handler runs in the Slimproto thread and calls `httpStream->disconnect()` + `stopPlayback(true)` (SDK `stop()`) **while the just-started audio thread is concurrently inside `DirettaSync::open()`** doing SDK `stop()`/`clear()`/`play()`. `open()` and `stopPlayback()` shared no lock, so two threads drove the SDK control state at once → a deadlocked/stuck SDK call → the audio thread never returned → the unbounded `audioTestThread.join()` in the seek handler then froze the whole Slimproto loop (log ends on `[Seek] Waiting for audio thread to finish...`), requiring a service restart. The trigger is exactly what PEETR reported: seeks **less than ~2 s apart** (fast enough to interleave the two threads); slower seeks never froze. Fix: a `std::recursive_mutex m_controlMutex` in `DirettaSync` held by every playback-control entry point (`open`, `stopPlayback`, `pausePlayback`, `resumePlayback`, `startPlayback`, `release`), so the SDK's control state is never mutated by two threads at once — a concurrent `stopPlayback()` now waits for an in-progress `open()` instead of racing it. Recursive so internal calls between these paths don't self-lock; the control mutex is the outermost lock and the SDK worker / ring-access barriers never take it, so worker joins and reconfigure barriers always complete (no new deadlock). This lives in the shared `diretta/` layer, so it also hardens any other front-end (e.g. DirettaRendererUPnP) against the same class of concurrent-control race. The v1.4.9 format-detection timeout is retained as an independent safety net.

## v1.4.10 (2026-07-01)

### Fixed

- **CPU affinity: cores silently rejected as invalid on AMD Ryzen with HT/SMT disabled** (reported by Kiran on a Ryzen 7730U running AudioLinux). `std::thread::hardware_concurrency()` returns the *count* of online CPUs (8 on a Ryzen 7730U with HT off), which slim2diretta incorrectly used as the maximum valid CPU ID. With SMT disabled, Linux takes odd-numbered logical CPUs offline and keeps even-numbered ones active (0, 2, 4, ..., 14) — so cores 10, 12, 14 are perfectly valid but were rejected as `>= 8`. The validation silently cleared `config.cpuAudio/Decode/Other`, meaning per-thread `pthread_setaffinity_np` calls were never made; only the AudioLinux cpuset slice provided coarse confinement. New `getOnlineCpus()` helper reads `/sys/devices/system/cpu/online` (e.g. `"0,2,4,6,8,10,12,14"`) and validates against actual set membership instead. Falls back to `0..N-1` if the file is unreadable (containers, older kernels). Error message now shows the real online CPU list. Same fix applied to DirettaRendererUPnP v2.5.8.

## v1.4.9 (2026-06-25)

### Fixed

- **Playback freeze after repeated rapid seeks (required a service restart)** — reported by PEETR (Roon/LMS + GentooPlayer rpi5, FLAC 96 kHz). After fast-forwarding / rewinding a few times, playback would stop and only a `slim2diretta` service restart recovered it. Root cause: the audio thread's HTTP-read / format-detection loop had **no overall timeout**. On a rapid seek, LMS occasionally leaves the new HTTP stream connected but delivers no data (`isConnected()` stays true, `readWithTimeout()` returns 0), so `httpEof` never trips and no format is ever detected — the loop spins forever waiting for data that never arrives. `open()` is never reached (no audio), and any tracks queued by subsequent seeks pile up unconsumed, so playback appears frozen. The log signature is telling: it stops right after `[HTTP] Stream connected (status 200)`, before `[FLAC] Format`. Fix: a stall safety net in the format-detection phase — if no decodable format is produced within 10 s of connecting, the thread logs a warning, sends `STMn` (so LMS knows the stream failed), disconnects the dead HTTP stream, clears any pending track, and exits cleanly. The next `strm-s` then cold-starts fresh, so the player self-recovers instead of needing a manual restart. The window is large enough never to false-trigger on normal playback (a working stream yields its format in well under a second) and only fires on a genuinely dead stream. Applies to the PCM/FLAC path (where it was reported); the native-DSD path has the same latent gap and can get the same guard later if needed.

## v1.4.8 (2026-06-24)

### Fixed

- **Boot hang: Target stuck in stale idle-mode when powered on before slim2diretta** — port of DirettaRendererUPnP PR #79 (by hoorna/Alfred). When a Diretta Target has been idle for more than a few minutes before slim2diretta starts, it can enter a stuck idle-mode: it accepts the SDK connection but never reaches a streaming-capable state — LEDs blink fast indefinitely and no LMS renderer can claim it. Unlike DirettaRendererUPnP (which had a boot warmup since commit `0d1279b`), slim2diretta performed no boot pre-connect at all, so the first `open()` on the first play request would find the Target stuck. The fix adds the same boot warmup pattern: `open(PCM 44.1kHz/24-bit/2ch)` → `stopPlayback()` → `sleep(6 s)` → `release()`, giving the Target time to exit its stuck state before the first LMS play command arrives. The first real play then does a fresh cold connect. Trade-off: boot is ~6 s longer, and the first play pays a small cold-connect cost; both are acceptable vs. a renderer that cannot claim the Target at all.
- **Version string in binary was stuck at 1.4.6** — the v1.4.7 version bump updated `CMakeLists.txt` but not `src/main.cpp`; the `--version` flag and startup log therefore still showed `1.4.6`. Fixed as part of this bump to 1.4.8.

## v1.4.7 (2026-06-17)

### Fixed

- **Web UI: duplicate `KEY=VALUE` lines accumulating in the config on every save** — symmetric port of DirettaRendererUPnP PR #75 (by hoorna/Alfred); the two projects share a byte-identical `webui/config_parser.py`. `ShellVarConfig.save()` matched assignment lines with `^#?\s*([A-Z_][A-Z0-9_]*)=`, so a commented-out *example* line such as `#NICE_LEVEL=-10` was treated as an active setting and rewritten as active; and with no `key not in written_keys` guard, every occurrence of a key was rewritten rather than just the first — so repeated web-UI saves of the shell-var (process-priority) settings could grow duplicate active lines. The fix matches only active (uncommented) assignments, updates the first occurrence per key, drops later active duplicates, and preserves commented example lines untouched. New `webui/test_config_parser.py` adds stdlib-`unittest` regression coverage (5/5 pass, no new deps). slim2diretta's `install.sh` does not do DirettaRendererUPnP's per-key migration `sed` (it copies the shipped default wholesale with a `.bak` backup), so the second half of PR #75 (the bounded migration `sed`) does not apply here — only the `config_parser.py` fix was needed.

### Fixed

- **DoP: extend the no-interruption fix to pause/resume** — v1.4.5 fixed the crackle on manual seek / fast-forward / stop (confirmed by daniellyk8: "the Roon fast forward cracking is gone now"), but **pause then play still cracked**. Same root cause, different code path: `pausePlayback()` called the SDK `stop()` and `resumePlayback()` called `play()`, so a pause broke the continuous DoP marker stream exactly like the seek used to → the DAC dropped DoP lock → crack on resume. Now both are DoP-aware (gated behind `isDoP`, like `stopPlayback()` in v1.4.5):
  - **`pausePlayback()`** no longer stops the SDK for DoP — it just sets the paused flag and keeps the SDK running. `getNewStream()` gained a DoP pause branch that emits continuous DoP silence (no ring pop) for the whole pause, so the DAC holds DoP lock.
  - **`resumePlayback()`** no longer calls `play()` for DoP — the SDK was never stopped. It discards the stale paused buffer under the reconfigure barrier and lets it re-prefill; the marker stream stays continuous through the gap (DoP silence), so there is no crack.
  - PCM / native DSD keep the existing `stop()`/`play()` pause-resume path. With this, all manual transport actions under Roon (seek, FF, stop, pause) preserve DoP lock; LMS remains clean.

## v1.4.5 (2026-06-09)

### Fixed

- **DoP: the real fix for the manual-seek crackle (Roon), and a v1.4.4 regression** — testing of v1.4.4 (daniellyk8) showed LMS was now clean but Roon still cracked **and** playback could hang after a manual fast-forward (ring stuck at the 3035 ms prefill, needing a fresh track to recover). Root cause analysis: on a manual seek / FF / stop, Roon sends `strm-q` (→ `stopPlayback()`) then `strm-s`. `stopPlayback()` called the SDK `stop()`, which **breaks the continuous DoP marker stream before the quick-resume even runs** — so no quick-resume change could save it. That upstream stop, not the silence content, was the crack. (Automatic gapless never calls `stopPlayback()`, which is why it was always clean; LMS uses the gapless path, so LMS was unaffected. The v1.4.4 hang was its own bug: the DoP quick-resume skipped `play()`, so when the SDK *had* been stopped upstream nothing restarted it.) Fixes, all gated behind `isDoP`:
  - **`stopPlayback()` is now DoP-aware**: for DoP it no longer stops the SDK. It discards buffered audio under the reconfigure barrier (so a later resume can't replay stale data) while keeping the SDK running, so `getNewStream()` keeps emitting continuous DoP silence and the marker stream **never breaks across a seek**. A genuine stop (no `strm-s` follows) is handled by the existing 5 s idle `release()` → `close()`, which stops the SDK cleanly (its shutdown silence is DoP-valid). The DAC therefore never drops DoP lock on manual track changes → no crack.
  - **Quick-resume hang fixed**: the DoP fast path now restarts the SDK with `play()` only if it was actually stopped (`m_playing == false`), so it can never hang, while preserving the uninterrupted path when the SDK is still running.
  - Retains the v1.4.4 **continuous marker phase** (`writeDopMarkers()`), which already eliminated the residual tick under LMS.
- PCM and native DSD playback paths are unchanged.

## v1.4.4 (2026-06-08)

### Fixed

- **DoP: eliminate the crackle on manual track change / fast-forward / rewind** — follow-up to v1.4.3, which made transition silence valid DoP but did **not** stop the crack (confirmed by daniellyk8 on the v1.4.3 binary). Since the silence was then byte-identical to real DoP audio yet still cracked, the cause was an **interruption of the continuous DoP stream**, not byte content. A DoP DAC auto-detects DoP from the *continuous* alternating `0x05`/`0xFA` marker stream; any break makes it drop DoP lock and re-acquire → pop. (Native DSD is immune: the Diretta layer signals "DSD" out-of-band, so the DAC never auto-detects.) Confirmed by the user: the crack happens **only** on manual stop/skip/fast-forward (which restart the stream), **never** on automatic gapless album playback (which keeps streaming) — and was much milder under LMS than Roon. Two fixes, both strictly gated behind `isDoP` (no change to PCM / native DSD):
  1. **Transition without interrupting the stream.** The same-format quick-resume path used `stop()` → `clear()` → `play()` on every manual transition, halting frame delivery and breaking the marker stream. For DoP, the SDK is now kept running and the ring is swapped under the reconfigure barrier instead: while reconfiguring, `getNewStream()` emits continuous DoP silence without touching the ring, so `clear()` stays race-free **and** the marker stream never breaks. PCM and native DSD keep the proven `stop()/play()` sequence.
  2. **Continuous marker phase.** Every output frame's marker byte (the 24-bit MSB) is now rewritten to a strictly alternating `0x05`/`0xFA` sequence — for **both** silence and popped audio — via a persistent parity shared across all `getNewStream` paths. This removes the one-frame marker phase break that occurred at every silence↔audio junction (the residual faint tick heard under LMS). The marker carries no audio (DSD is in the low 16 bits) and the ring stays frame-aligned (whole stereo frames from track start), so rewriting the parity of real audio is safe and bit-transparent.

## v1.4.3 (2026-06-06)

### Fixed

- **DoP: valid DoP silence at track transitions (no more crackle)** — reported by daniellyk8 (Roon + slim2diretta → licensed Diretta target, on Audiolinux). With a DoP source (Roon sends DSD as DoP over Slimproto, format code `p`), a crack/pop was intermittently audible *just before* the next track started on track change, stop, or fast-forward. Root cause: DoP is carried through the **24-bit PCM** path (`isDSD=false`, matching DirettaRendererUPnP), but the silence buffers injected at every transition — the quick-resume flush, shutdown silence, the 5 s idle release, underrun/rebuffering — were filled with plain `0x00`. For a DAC locked in DoP that is **not** valid silence: the `0x00` marker byte breaks DoP framing (markers must alternate `0x05`/`0xFA`) and `0x00` is not DSD idle (`0x69`), so the DAC briefly drops DoP lock and emits a full-scale crack. It was intermittent because the crack only occurs when a silence buffer actually reaches the DAC while it is still in DoP lock (timing-dependent). The fix makes the silence path **DoP-aware**: when the stream is DoP, `getNewStream()` now fills silence with a valid DoP idle pattern (24-bit LE packed, payload `0x69`, marker alternating `0x05`/`0xFA` per frame — exactly the form `detectDoP()` validates) instead of `0x00`. Plain PCM and native DSD paths are unchanged (PCM still uses `0x00`, native DSD still uses `0x69`), so there is no behavioural change for non-DoP playback. The DoP idle pattern is generated worker-thread-locally from the cached channel count (no shared buffer, no extra locking on the real-time path) and rebuilt only when the format changes.

## v1.4.2 (2026-06-05)

### Fixed

- **Web UI: comma-separated values are canonicalised at save time** — symmetric mirror of DirettaRendererUPnP v2.5.3 (the two web UIs share an identical Python codebase). A user typing `enp1s0, enp2s0` in the web UI used to persist that literal string with the space — natural for free-text input but cosmetically inconsistent with the documented `enp1s0,enp2s0` form. The shell launcher already trims defensively per-element (`tr -d ' '`), so this was not a functional bug; IRQ pinning and CPU affinity worked the same. The fix eliminates the cosmetic divergence on disk and protects any future consumer of `/etc/default/slim2diretta` that reads the file without trimming. Applied to the five known comma-list fields: `cpu-audio`, `cpu-decode`, `cpu-other`, `IRQ_INTERFACE`, `IRQ_CPUS` (full profile); `cpu-audio`, `cpu-decode`, `cpu-other` (minimal profile — IRQ tuning belongs to the downstream distro on that flavour). Idempotent: values that are already canonical pass through unchanged, so configs only get rewritten when the user explicitly opens and saves the form.

### Changed

- **Profile-driven normalization machinery in the web UI save handler** — setting JSON declarations gain an optional `"normalize"` field. The currently supported rule is `comma_list` (`re.sub(r'\s*,\s*', ',', value.strip())`), but the structure is in place for any future per-field input canonicalisation. Adding a future comma-list field to either profile is one line of JSON; no Python change needed. `save_settings()` builds the rule map from the active profile once, then normalises values before splitting between the CLI-opts (`CliOptsConfig.save`) and shell-vars (`ShellVarConfig.save`) paths — so both codepaths get clean values without each having to know about the rule.

## v1.4.1 (2026-06-04)

### Changed

- **`install.sh`: `--allowerasing` on the optional codec / FFmpeg `dnf install`**. Small UX improvement, no functional change to the slim2diretta binary itself. Fedora ships `ffmpeg-free` / `ffmpeg-free-devel` by default; users who have switched to `ffmpeg` / `ffmpeg-devel` from RPM Fusion (or vice-versa) used to hit a "conflicting requests" error when re-running `install.sh` with the codec install option enabled. `dnf` can now retire the conflicting package on its own, making the optional-codec step idempotent across FFmpeg flavours. Mirrors the equivalent change in DirettaRendererUPnP v2.5.2.

---

## v1.4.0 (2026-05-23)

### Added

- **`mlockall` at startup**: slim2diretta now calls `mlockall(MCL_CURRENT | MCL_FUTURE)` early in `main()` (just past the immediate-exit cases `--version` / `--list-targets`, before any DirettaSync setup or thread creation). All of the process's pages — code, heap, stack, and every page allocated thereafter — are locked into RAM for the lifetime of the process. No page of slim2diretta can be swapped out, evicted from the page cache, or trigger a major/minor page fault that would otherwise stall the audio thread despite SCHED_FIFO + CPU pinning + isolcpus. This is the same memory-locking discipline JACK and PipeWire perform in RT mode, and it closes the last non-deterministic source of stalls (memory pressure / cache reclaim) for a CONFIG_PREEMPT_RT + isolated-CPU host. Requires `CAP_IPC_LOCK` (running as root via the systemd unit suffices) and `LimitMEMLOCK=infinity` in `slim2diretta.service` — both already in place since v1.0. On `EPERM` (e.g. CLI run without privileges), a `LOG_WARN` is emitted and the binary continues; no behavioural change otherwise. RSS becomes a hard floor for the process — on this binary that's a few MiB and entirely negligible on any host running slim2diretta. The "Memory locked in RAM (mlockall MCL_CURRENT|MCL_FUTURE)" line is visible in the journal on every successful startup.

## v1.3.3 (2026-05-08)

### Added

- **`--cpu-decode` option** (mirrored from DirettaRendererUPnP v2.4.2 PR #68 by Daniel/Koala887): a third CPU-affinity granularity that pins the audio/decode thread (HTTP receive → decode → push to ring buffer) to its own dedicated core, separate from the Diretta SDK worker (`--cpu-audio`) and from the lighter main + slimproto threads (`--cpu-other`). When `--cpu-decode` is set, the audio/decode thread is also raised to `SCHED_FIFO` real-time priority (using `RT_PRIORITY`), since the dedicated core makes that safe. Falls back to `--cpu-other` when `--cpu-decode` is empty (no behavioural change for existing setups). Also exposed in the web UI (full and minimal profiles) under "CPU Affinity" as "Decode Core(s)". This brings slim2diretta in line with the same three-tier model now available in DirettaRendererUPnP.

### Fixed

- **Install script: stop service before replacing binary** (mirrored from DirettaRendererUPnP PR #69 by Daniel/Koala887): `install.sh` now detects whether `slim2diretta.service` is currently running, stops it before copying the new binary into `$INSTALL_BIN`, and restarts it once the install completes. Same root cause as the DRUP fix — `cp` cannot overwrite a file held open by systemd, so reinstalling on top of a running service silently left the old binary in place until the next reboot.

## v1.3.2 (2026-05-05)

### Changed

- **Diretta Host SDK 149 support**: Added `DirettaHostSDK_149` paths to the CMake auto-detection list (149 is preferred over 148, then 147 as fallback) and reworked the SDK version detection to parse `Host/Release.hpp` instead of hard-coding "148" / "147". The build now reports the actual `ReleaseNo` from the SDK headers (e.g. `SDK 149 headers detected`) and will keep working transparently with future SDK releases that preserve the same header layout. **No source code change was required** — the API differences in 149 (new `MACtype` enum, breaking signatures on `Connection` / `Find` 2-arg constructor / `sendMulti`, additive `clearExtFormat()`) do not impact the patterns used by slim2diretta, which constructs `DIRETTA::Find` via the unchanged 1-arg overload and never instantiates `Connection` directly.

## v1.3.1 (2026-05-03)

### Added

- **Minimal web UI profile** (`webui/profiles/slim2diretta_minimal.json`): An alternative profile alongside the existing `slim2diretta.json`, intended for downstream distributions that manage system-level tuning through their own framework (GentooPlayer, AudioLinux, etc.). The minimal profile drops everything that's wrapper-level system tuning — the entire "Advanced System & Network Tuning" group (SMT toggle, NIC link tuning, IRQ affinity) and the wrapper-level Process Priority shell vars except `RT_PRIORITY` (which is application-level via `--rt-priority` and remains exposed). It keeps everything that's strictly slim2diretta application configuration: target, server, name, decoder, verbose, CPU affinity, buffer sizes, RT priority, and Diretta SDK options. Distributions can simply point their packaging at the `_minimal.json` profile instead of the default one. The full profile remains the default for self-install on a generic Linux distribution.
- **2.5 GbE option in `TARGET_SPEED`**: The "Advanced System & Network Tuning" web UI dropdown now includes a `2500 Mbit (2.5 GbE)` choice alongside the existing 10 / 100 / 1000 options, for hosts equipped with 2.5 GbE NICs (Realtek RTL8125, Intel I225/I226, etc.). `ethtool` will refuse the value if the underlying NIC doesn't support it, and the launcher already logs a warning in that case — no functional change to the wrapper itself. The `slim2diretta.default` comment is updated accordingly.
- **Minimal tarball release script** (`scripts/make-minimal-tarball.sh`): At release time, this script produces a `*-minimal.tar.gz` source archive from the current HEAD (or any tag passed as argument) where `webui/profiles/slim2diretta.json` is the minimal profile content and `slim2diretta_minimal.json` is removed. Intended to be uploaded as an additional asset on each GitHub Release alongside the standard tarball, so downstream distributors who ship by consuming the source archive (GentooPlayer, AudioLinux, etc.) can pick the minimal flavor without any packaging-side modification. By default the script also strips the " (Minimal)" suffix from `product_name` for a clean web UI label; set `STRIP_SUFFIX=0` to keep it.

## v1.3.0 (2026-04-30)

### Added

- **Multi-core CPU affinity**: `--cpu-audio` and `--cpu-other` now accept a comma-separated list of cores (e.g., `--cpu-audio 3,4`). When multiple cores are provided, the kernel scheduler may distribute the thread between them. Single-core syntax (e.g., `--cpu-audio 3`) remains fully supported. The SDK itself still receives only the first core of the list (SDK limitation). Aligned with DirettaRendererUPnP v2.3.0.
- **Configurable buffer settings**: New CLI options to tune the Diretta ring buffer and prefill duration, exposed in the web UI under a new "Buffer Configuration" section:
  - `--pcm-buffer-seconds <s>` — PCM buffer size in seconds (default 0.5s)
  - `--dsd-buffer-seconds <s>` — DSD buffer size in seconds (default 0.8s)
  - `--pcm-prefill-ms <ms>` — PCM prefill duration in ms (default 80ms)
  - `--dsd-prefill-ms <ms>` — DSD prefill duration in ms (default 200ms)
- **Advanced System & Network Tuning** (mirrored from DirettaRendererUPnP v2.4.0): three wrapper-level audiophile-tuning features grouped in a new web UI section, all exposed as shell vars in `/etc/default/slim2diretta` and applied by `start-slim2diretta.sh` before launching the binary:
  - **Target NIC link tuning** — `TARGET_INTERFACE` / `TARGET_SPEED` (10/100/1000) / `TARGET_DUPLEX` force the host NIC speed/duplex via `ethtool`. Some audiophile users perceive a sound-quality difference when constraining the link. The wrapper logs a warning and skips link tuning if `ethtool` is missing. Web UI and `.default` comments include a bandwidth-vs-format reminder so users don't pick a link speed too narrow for hi-res PCM or DSD512+. `ethtool` is added to the base dependency list installed by `install.sh` (dnf/apt/pacman).
  - **IRQ affinity** — `IRQ_INTERFACE` / `IRQ_CPUS` pin all hardware IRQs (including MSI-X queues) of one or more NICs to a specific CPU list at service start. `IRQ_INTERFACE` accepts a single name (e.g. `enp1s0`) or a comma-separated list (e.g. `enp1s0,enp2s0`) to cover hosts with separate NICs for the upstream LMS source and the Diretta target. Pairs naturally with `--cpu-audio` to keep network IRQ activity off the audio worker core, a known source of jitter on busy LANs. Kernel-managed IRQs that refuse runtime reassignment are reported as "skipped" in the launcher log without failure.
  - **SMT (Hyper-Threading) toggle** — `SMT` accepts `on` / `off` / `forceoff` / empty. The wrapper writes the chosen value to `/sys/devices/system/cpu/smt/control` before launching slim2diretta, so any subsequent `--cpu-audio` / `--cpu-other` pinning sees the right topology. System-wide setting; non-persistent across kernel reboots (wrapper re-applies on each service start). BIOS lock or kernel-restricted control is detected and reported as a warning rather than a failure.

### Changed

- Config fields `cpuAudio` and `cpuOther` are now strings (previously `int`). Existing single-core values keep working unchanged.

## v1.2.8 (2026-04-18)

### Added

- **Web UI Stop button**: Added a Stop button alongside the existing Save & Restart and Restart Only buttons. Useful for users running slim2diretta on their own Linux distributions to stop the service directly from the web UI — e.g., to release the Diretta target for another player or before maintenance. Includes a confirmation dialog.

---

## v1.2.7 (2026-04-16)

### Added

- **Main thread CPU affinity**: The main thread is now also pinned to the `--cpu-other` core when CPU affinity is configured. Previously it was the only thread left unpinned, still managed by the OS scheduler. (PR #9, contributed by sheviks)

---

## v1.2.6 (2026-04-14)

### Added

- **Resilient Diretta target discovery at startup**: Instead of exiting when the target is not found, the player now retries every 2s and logs every 5s until the target becomes available (or the process is cancelled with Ctrl+C). Makes the player robust to targets that start later, are temporarily unavailable, or are restarted — especially important on systems without systemd auto-restart (e.g., GentooPlayer with OpenRC). (Suggested by Filippo, GentooPlayer)

- **Clang + LTO build option**: New `ENABLE_LTO` CMake option enables `-flto` on compile and link flags. Recommended combination for best audio quality — multiple testers report a clearly preferable sound with clang+LTO builds. Three ways to enable:
  ```bash
  # Single-switch shortcut (clang + LTO + lld linker):
  env LLVM=1 ./install.sh -b
  #   or: LLVM=1 cmake ..

  # Manual CMake flags:
  CC=clang CXX=clang++ cmake -DENABLE_LTO=ON -DUSE_LLD=ON ..

  # Interactive prompt (auto-detects clang):
  ./install.sh
  ```
  The `LLVM=1` shortcut mirrors the convention used by the Linux kernel and DirettaRendererUPnP's Makefile. It automatically sets `CC=clang`, `CXX=clang++`, enables LTO, and uses the `lld` linker via `-fuse-ld=lld`. (Inspired by PR #8 from sheviks)

- **Verbose build output**: Set `VERBOSE=1` or `V=1` to make `install.sh` pass `VERBOSE=1` to make, showing the full compiler command lines. Useful for debugging build issues. (Inspired by PR #8 from sheviks)

- **CPU affinity (thread pinning)**: Two new CLI options and Web UI fields pin critical threads to specific cores, reducing jitter on systems with CPU isolation.
  - `--cpu-audio <core>`: pins the Diretta SDK worker thread (hot path). Automatically adds the `OCCUPIED` flag (bit 16) to the SDK thread mode and also pins the worker manually via `pthread_setaffinity_np` (belt-and-suspenders, because SDK pinning doesn't always work — e.g., on RPi 4).
  - `--cpu-other <core>`: pins the audio/decode thread (HTTP reader + decoder + ring buffer push) and the Slimproto TCP receive thread.
  - Exposed in the Web UI under a new "CPU Affinity" section.
  - Default: no pinning (-1). Aligns with the existing implementation in DirettaRendererUPnP.

- **Graceful fallback when DAC doesn't support native DSD**: Previously slim2diretta crashed with an unhandled exception when the Diretta target reported no DSD support. It now logs an error and skips the track instead of crashing. Users should configure LMS/Roon to send DoP (DSD over PCM) when native DSD is unavailable. (Reported by lalekuku)

## v1.2.5 (2026-04-11)

### Fixed

- **100% CPU spin in drain loop when target is auto-released**: When the audio thread was draining the decode cache after HTTP EOF and the Diretta target got auto-released (5s inactivity), `sendAudio` returned 0 forever and the drain loop spun at 100% CPU. The audio thread never terminated, blocking subsequent track transitions indefinitely. Fixed with two safeguards: bail out of the drain loop when the target is no longer open, and add a 5ms sleep on `framesWritten==0` as a defensive measure for any other transient zero-write conditions. (Reported by cmr75)

### Changed

- **Larger PCM buffer for CDN resilience**: Multiple users (katywu, Hoorna, Progman, Ikyo) reported intermittent buffer underruns when playing Qobuz streams via LMS or Roon, even for standard CD quality (16/44). Unlike DirettaRendererUPnP, slim2diretta cannot distinguish remote from local streams (both look like local Slimproto streams), so the larger buffer is applied to all PCM playback.
  - `PCM_BUFFER_SECONDS`: 0.5s → 3.0s (6x larger buffer)
  - `PCM_PREFILL_MS`: 50ms → 500ms
  - `PREFILL_MS_COMPRESSED`: 200ms → 800ms
  - `PREFILL_MS_UNCOMPRESSED`: 100ms → 500ms
  - `REBUFFER_THRESHOLD_PCT`: 20% → 50% (more resilient recovery after underrun)
  - Trade-off: ~500ms slower initial track start and longer recovery after CDN hiccups. Acceptable for streaming where latency doesn't matter like it does for local playback.

## v1.2.4 (2026-03-31)

### Fixed

- **Tracks skipping during gapless format transitions**: When `open()` failed during a gapless PCM format change (e.g., 44.1kHz→96kHz), slim2diretta sent STMn (error) followed by STMu (track ended), causing LMS to skip to the next track prematurely. STMu is now suppressed after an open failure. (Reported by Jeep972)

- **Worker thread join timeout**: Replaced bare `m_workerThread.join()` calls (which could block indefinitely) with `joinWorkerWithTimeout(1000ms)` in all format transition paths. Prevents hangs when the SDK worker thread is unresponsive during format changes.

## v1.2.3 (2026-03-21)

### Fixed

- **Roon: next track not starting after gapless transition**: When the decode cache drained and no next track arrived within the 2-second gapless wait, the ring buffer would underrun. Roon interprets underruns as errors and refuses to start the next track. Now stops playback gracefully with silence buffers before the ring buffer drains, so Roon receives a clean end-of-track signal (STMu) instead of an underrun. (Reported by PatrickW)

## v1.2.2 (2026-03-20)

### Performance

- **RT-safe async logging**: Hot-path logging in `sendAudio` and `getNewStream` callbacks now uses `snprintf` on a stack-local buffer (`DIRETTA_LOG_ASYNC_FMT`) instead of `std::ostringstream` which heap-allocates on every call. Zero heap allocation on the audio critical path. (Inspired by leeeanh's RT jitter reduction work)

- **PcmDecoder read-offset**: Replace `O(n)` `vector::erase` on every `readDecoded()` call with a read-offset (`m_dataPos`). Compaction only occurs when the offset exceeds 64 KB. Eliminates `memmove` from the PCM decode hot path. (Inspired by leeeanh's RT jitter reduction work)

### Fixed

- **install.sh: SDK path broken after `cd build`**: `find` could return relative paths (e.g., `./DirettaHostSDK_148`) which became invalid after `cd build`. Now resolved to absolute paths via `realpath`. (Reported by sheviks, [#6](https://github.com/cometdom/slim2Diretta/issues/6))

- **install.sh: "Failed to stop inactive.service"**: Option 4 (Update binary) tried to stop `inactive.service` when the service was already stopped, because `systemctl is-active` returns the text "inactive". Now uses `--quiet` flag to check exit code only.

- **install.sh: uninstall did not remove web UI**: The uninstall function now also stops/disables `slim2diretta-webui.service` and removes `/opt/slim2diretta/webui/` when installed.

- **No sound on 16-bit FLAC with 24-bit DACs**: The bit depth formula mapped 16-bit sources to 32-bit Diretta connections (`== 24` only matched 24-bit). DACs that report 32-bit support but physically only handle 24-bit produced no sound. Changed to `<= 24` so both 16-bit and 24-bit sources open at 24-bit. Only true 32-bit content opens at 32-bit.

## v1.2.1 (2026-03-18)

### Changed

- **Resilient LMS autodiscovery**: When no LMS server is specified (`-s`) and the server is not immediately discoverable, slim2diretta now retries indefinitely (every 2 seconds) instead of exiting with an error. This is consistent with the Diretta target discovery behavior and prevents startup failures when LMS is temporarily offline or still booting. Press Ctrl+C to cancel. (Suggested by Filippo/GentooPlayer)

### Fixed

- **32-bit WAV playback broken with FFmpeg decoder**: `FfmpegDecoder` bit depth detection fell back to 24-bit when FFmpeg did not populate `bits_per_raw_sample` for raw PCM codecs, causing `m_s32Shift = 8` which corrupted the audio data. For raw PCM, `m_rawBitDepth` (from the Slimproto strm command) is now used as the authoritative source, making 32-bit WAV files play correctly via FFmpeg. (Reported by Mani)

- **White noise on 24-bit DACs with FFmpeg decoder**: Two root causes fixed: (1) `audioFmt.bitDepth` was hardcoded to 32, causing the Diretta connection to open at 32-bit even for 24-bit sources — `main.cpp` now passes the actual source bit depth, and `configureSinkPCM` in DirettaSync now only offers 32-bit negotiation when the source is actually 32-bit; (2) FFmpeg's S32/S32P output is sign-extended (LSB-aligned), whereas all other decoders produce MSB-aligned int32_t — `FfmpegDecoder` now applies a left-shift (`32 - bitsPerRawSample`) to MSB-align samples before writing to the ring buffer. libFLAC was unaffected because its MSB-aligned output survived ALSA's 32→24-bit truncation correctly. (Reported by progman)

- **High-rate WAV files wrong sample rate with FFmpeg decoder**: WAV files at non-standard rates (e.g., 705600 Hz) were played at 44100 Hz when using `--decoder ffmpeg`. The FFmpeg raw PCM path relied on the Slimproto `rate` field which cannot encode rates above ~192kHz, while the native PcmDecoder correctly reads the WAV header. PCM/WAV/AIFF format (`format=p`) now always uses the native PcmDecoder regardless of `--decoder` setting. FFmpeg is only used for compressed formats (FLAC, MP3, AAC, OGG). (Reported by abase)

## v1.2.0 (2026-03-15)

### Added

- **Resilient target discovery**: When the Diretta target is not available at startup, the player now retries every 2 seconds (with status logged every 5 seconds) instead of exiting immediately. This is especially important on systems without systemd auto-restart (e.g., GentooPlayer with OpenRC). (Suggested by Filippo/GentooPlayer)

- **Graceful DSD fallback**: DACs that do not support native DSD via Diretta no longer cause a crash. The error is logged and the track is skipped, with a suggestion to configure LMS for DoP output. (Reported by lalekuku)

- **FFmpeg decoder backend** (`--decoder ffmpeg`): Alternative audio decoder using FFmpeg's libavcodec. Users can switch between the native backend (libFLAC/libmpg123/libvorbis) and FFmpeg for a different sonic signature. The native backend offers a brighter, more detailed sound; FFmpeg provides a warmer, more enveloping presentation with a wider soundstage. Both are lossless and theoretically bit-identical — the perceived difference likely stems from internal processing patterns (memory allocation, frame buffering, decode timing).
  - Parser-based architecture (no avformat needed) — lightweight, only libavcodec + libavutil
  - Supports FLAC, MP3, AAC, OGG, ALAC, PCM via a single unified decoder
  - DSD remains handled natively (raw bitstream, not decoded)
  - Selectable via CLI (`--decoder ffmpeg`) or Web UI (Decoder Backend dropdown)
  - Build-time optional: auto-detected, graceful fallback to native if FFmpeg not installed

- **Startup codec listing**: Build capabilities now show all available codecs and FFmpeg availability at startup

### Fixed

- **DSD64 DoP playback**: Fixed continuous ~485 Hz whistle tone when playing DSD64 via Roon (DoP). DoP frames are now passed through as 24-bit PCM to the Diretta Target, which handles DoP marker detection and DAC forwarding natively. Previously, `convertDopToNative()` destroyed the DoP markers causing frame misalignment. This matches the working behavior of squeeze2upnp→DirettaRendererUPnP. (Credit: hoorna, PR #4)

- **DSD128 DoP underruns**: Fixed systematic buffer underruns when Roon downsamples DSD128 to DSD64 DoP (176.4 kHz carrier). Ring buffer increased from 0.5s to 6.0s (12MB) for rates ≥176.4kHz, adaptive rebuffer threshold set to 50% (vs 20% normal) providing ~4.2s headroom after underrun, prebuffer increased to 3000ms for high-rate streams. The high-rate threshold was lowered from 192kHz to 176kHz to capture DSD64 DoP's 176.4kHz carrier. Roon's DSD128→DoP transcoding has a cold-start phase where throughput is ~35% of real-time; second play is fine. (Reported by hoorna)

- **FFmpeg 24-bit PCM decoding**: Fixed continuous decode errors (`Invalid PCM packet, data has size 2 but at least a size of 6 was expected`) when playing 24-bit content via FFmpeg backend. Three-part fix: (1) align raw PCM packets to `block_align` — for stereo 24-bit, 8192 % 6 = 2 remainder rejected by FFmpeg; (2) disable FFmpeg's PCM parser which splits data without respecting `block_align`; (3) explicitly set `block_align = channels × bytes_per_sample` before opening the codec, as FFmpeg leaves it at 0 when no demuxer is used. 16-bit was unaffected (8192 % 4 = 0). (Reported by progman)

- **Audio data loss in push loop**: Fixed `sendAudio` return value being ignored, causing `decodeCachePos` to advance past data that wasn't actually written to the ring buffer. Multi-chunk push (4×2048 frames) is now limited to high sample rates (>176kHz) where it's needed; normal rates use single 1024-frame push like v1.2.0.

- **FFmpeg gapless click**: Fixed audible click at gapless track transitions when using FFmpeg decoder. The FFmpeg parser (`av_parser_parse2`) buffers partial codec frames internally; at stream EOF, this buffered data was never flushed, losing the last few samples of each track. Now flushes the parser with `(NULL, 0)` before flushing the decoder, recovering the final frame.

### Build Dependencies

New optional dependency for FFmpeg backend:

| Distribution | Command |
|-------------|---------|
| **Fedora** | `sudo dnf install ffmpeg-free-devel` |
| **Ubuntu/Debian** | `sudo apt install libavcodec-dev libavutil-dev` |
| **Arch** | `sudo pacman -S ffmpeg` |

To disable FFmpeg backend: `cmake -DENABLE_FFMPEG=OFF ..`

---

## v1.1.1 (2026-03-11) — internal release, not published

### Fixed

- **Seek causes track skip with Roon**: When seeking within a track, Roon (Squeezebox mode) would skip to the next track instead of seeking. The audio thread was sending STMu (track ended) on forced stop (`strm-q`), which Roon interpreted as the new stream ending. Now STMu is only sent on natural end-of-track (HTTP EOF). LMS tolerated the spurious STMu; Roon's stricter state machine did not.

- **High sample rate buffer underruns (>192kHz)**: Adaptive buffer sizing for sample rates above 192kHz (352.8kHz, 384kHz, 768kHz, 1536kHz). LMS streams at ~1x real-time at these rates, leaving no margin with the previous 0.5s ring buffer. New behavior:
  - Ring buffer: 0.5s → 2.0s for rates >192kHz
  - Prebuffer: 500ms → 1500ms for rates >192kHz
  - SDK prefill: 1000-1500ms for rates >192kHz (vs 100-200ms)
  - MAX_BUFFER raised to 32MB (accommodates 1536kHz/32bit/2ch @ 2s)
  - Decode cache raised to 9.2M samples (~3s at 1536kHz stereo)
  - No change for rates ≤192kHz (identical behavior to v1.1.0)

- **FLAC metadata log spam**: FLAC format information was logged repeatedly (dozens of times) for tracks with large metadata blocks (album art). The STREAMINFO callback was re-triggered on each metadata retry. Now logged only once per track.

- **Player name with spaces ignored (webui)**: When the player name contained spaces (e.g. "Devialet Target"), the startup script lost the quoting and the second word became an unknown option. Fixed with `eval exec` to preserve quoted arguments from `SLIM2DIRETTA_OPTS`.

### Added

- **Build capabilities log at startup**: Displays architecture (x86_64/aarch64/arm) and SIMD support (AVX2/NEON/scalar) for easier remote diagnostics

---

## v1.1.0 (2026-03-06)

### Added

- **Gapless playback**: Seamless track transitions without audio gaps
  - PCM/FLAC: gapless chaining with format change detection
  - DSD (DSF/DFF): gapless chaining with automatic format negotiation
  - Audio thread stays alive between tracks — no Diretta reconnection needed

- **Seek support**: In-track seeking via LMS progress bar
  - FLAC: seek to any position (format detection from frame header when STREAMINFO absent)
  - DSD: seek to any position
  - Correct thread lifecycle management (seek vs gapless path detection)

- **Web Configuration UI (diretta-webui)**: Browser-based settings interface
  - Accessible at `http://<ip>:8081` — no SSH needed to configure slim2diretta
  - Edit all settings: LMS server, player name, verbose mode
  - Advanced Diretta SDK settings: thread-mode, transfer-mode, cycle-time, info-cycle, target-profile-limit, MTU
  - Save & Restart: applies settings and restarts the systemd service in one click
  - Zero dependencies beyond Python 3 (stdlib only)
  - Separate systemd service (`slim2diretta-webui.service`) — transparent for audio quality
  - Installable via `install.sh` option 7 or `./install.sh --webui`
  - Port 8081 to avoid conflict with DirettaRendererUPnP web UI (port 8080)

### Fixed

- **DSF padding silence**: Replace zero-padding in last DSF block with DSD silence (0x69) to eliminate click at track transitions
- **FLAC seek without header**: Fallback format detection from FLAC frame header when LMS sends seek streams without STREAMINFO metadata
- **Config parser**: Handle missing `/etc/default/slim2diretta` file (create on first save instead of crash)
- **Config parser**: Skip duplicate uncommented `SLIM2DIRETTA_OPTS=` lines on save

---

## v1.0.0 (2026-02-28)

### Added

- **ICY metadata handling**: Transparent stripping of ICY metadata from internet radio streams
  - Automatic detection of `icy-metaint` header in HTTP responses
  - Metadata blocks filtered out before audio data reaches decoders
  - Supports both `HTTP/1.x` and `ICY` protocol responses

- **Advanced Diretta SDK options**: Fine-tuning of the Diretta transport layer
  - `--transfer-mode <mode>`: Transfer scheduling mode (`auto`, `varmax`, `varauto`, `fixauto`, `random`)
  - `--info-cycle <us>`: Info packet cycle in microseconds (default: 100000)
  - `--cycle-min-time <us>`: Minimum cycle time for RANDOM mode
  - `--target-profile-limit <us>`: Target profile limit (0=SelfProfile, default: 200)
  - RANDOM transfer mode support with configurable min cycle time
  - TargetProfile / SelfProfile dual-path transfer configuration

- **Auto-release of Diretta target**: Coexistence with other Diretta applications
  - Automatically releases the Diretta target after 5 seconds of idle
  - Transparent re-acquisition on next play command from LMS/Roon
  - Allows DirettaRendererUPnP or other Diretta hosts to use the same target

- **Extended sample rate support**: PCM up to 1536kHz, DSD up to DSD1024
  - `MaxSampleRate` reported to LMS raised from 768kHz to 1536kHz
  - Extended Slimproto sample rate table: 705.6kHz, 768kHz, 1411.2kHz, 1536kHz
  - DSD1024 (45.2MHz) support (already handled by decoder, now documented)

- **SDK improvements**:
  - Changed from `MSMODE_MS3` to `MSMODE_AUTO` for better device compatibility
  - Correct info cycle parameter passed to `DIRETTA::Sync::open()` (was using cycle time)

---

## v0.2.0 - Test Version (2026-02-27)

### Added

- **MP3 decoding** via libmpg123 (LGPL-2.1)
  - Full streaming support for internet radio
  - Automatic ID3v2 tag handling
  - Error recovery with auto-resync (robust for radio streams)

- **Ogg Vorbis decoding** via libvorbisfile (BSD-3-Clause)
  - Streaming with custom non-seekable callbacks
  - Chained stream support (format changes between tracks)
  - OV_HOLE gap handling (normal for radio streams)

- **AAC decoding** via fdk-aac (BSD-like license)
  - ADTS transport for internet radio streams
  - HE-AAC v2 support (SBR + Parametric Stereo)
  - Automatic sample rate detection (handles SBR upsampling)
  - Transport sync error recovery

- **Optional codec system**: All new codecs are compile-time optional via CMake
  - `ENABLE_MP3=ON/OFF` (default: ON, auto-disabled if libmpg123 not found)
  - `ENABLE_OGG=ON/OFF` (default: ON, auto-disabled if libvorbis not found)
  - `ENABLE_AAC=ON/OFF` (default: ON, auto-disabled if fdk-aac not found)

- **LMS capabilities**: Player now advertises mp3, ogg, aac support to LMS
  - LMS sends native format streams instead of transcoding
  - Internet radio stations play directly

### Build Dependencies

New optional dependencies (install for full codec support):

| Distribution | Command |
|-------------|---------|
| **Fedora** | `sudo dnf install mpg123-devel libvorbis-devel fdk-aac-free-devel` |
| **Ubuntu/Debian** | `sudo apt install libmpg123-dev libvorbis-dev libfdk-aac-dev` |
| **Arch** | `sudo pacman -S mpg123 libvorbis libfdk-aac` |

---

## v0.1.0 - Test Version (2026-02-27)

Initial test release for validation by beta testers.

### Features

- **Slimproto protocol**: Clean-room implementation from public documentation (no GPL code)
  - Player registration (HELO), stream control (strm), volume (audg), device settings (setd)
  - LMS auto-discovery via UDP broadcast
  - Heartbeat keep-alive, elapsed time reporting
  - Player name reporting to LMS/Roon

- **Audio formats**:
  - FLAC decoding via libFLAC
  - PCM/WAV/AIFF container parsing with raw PCM fallback (Roon)
  - Native DSD: DSF (LSB-first) and DFF/DSDIFF (MSB-first) container parsing
  - DSD rates: DSD64, DSD128, DSD256, DSD512
  - DoP (DSD over PCM): automatic detection and passthrough as 24-bit PCM to Diretta Target
  - WAVE_FORMAT_EXTENSIBLE support for WAV headers

- **Diretta output** (shared DirettaSync v2.0):
  - Automatic sink format negotiation (PCM and DSD)
  - DSD bit-order and byte-swap conversion (LSB/MSB, LE/BE)
  - Lock-free SPSC ring buffer with SIMD optimizations
  - Adaptive packet sizing with jumbo frame support
  - Quick resume for consecutive same-format tracks

- **Operational**:
  - Systemd service template (`slim2diretta@<target>`) for multi-instance
  - Interactive installation script (`install.sh`)
  - Prebuffer with flow control (500ms target, adaptive for high DSD rates)
  - Pause/unpause with silence injection for clean transitions
  - SIGUSR1 runtime statistics dump

### Known Limitations (v0.1.0)

- Linux only (requires root for RT threads)
- No MP3, AAC, OGG, ALAC support (FLAC and PCM/DSD only)
- No volume control (bit-perfect: forced to 100%)
- No automated tests (manual testing with LMS + DAC)
