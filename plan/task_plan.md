# Task Plan: C++ RTC Video Client (Phased Build)

## Goal
Build a runnable C++20 RTC video client prototype: UDP/RTP H.264 receive → FFmpeg decode → OpenGL render, developed phase by phase with real build verification.

## Environment Facts (verified 2026-11-12)
- Toolchain: MSVC 14.52.37025 via `call G:\VS\Common7\Tools\VsDevCmd.bat -arch=amd64` (no MSVC on C:, F: VS dirs are empty shells)
- CMake 4.3.1 (bundled in `G:\VS\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin`), Ninja bundled alongside
- vcpkg: `G:\vcpkg`; manifest mode; packages already installed in `build/vcpkg_installed` (ffmpeg 9.0.2, glfw3, glad) — MSVC x64-windows ABI, reuse them (do NOT wipe build/vcpkg_installed)
- Python 3.11.5 (Anaconda), no ffmpeg.exe/ffprobe.exe on PATH
- MinGW GCC 8.1 exists (F:\MinGW) but has no C++20 — not used
- FFmpeg 9 headers have no `extern "C"` guards → all FFmpeg includes must be wrapped by us
- **Build layout (Phase 2):** the Visual Studio IDE owns and reconfigures `G:\WebRTC\build` with the
  "Visual Studio 18 2026" generator. Our Ninja build therefore lives in **`G:\WebRTC\build-ninja`**
  (`temp\configure.bat` / `temp\build.bat` target it, reusing `G:/WebRTC/build/vcpkg_installed`).
  Correct executable: **`G:\WebRTC\build-ninja\rtc_video_engine.exe`**
  (`build\Debug\rtc_video_engine.exe` is a stale IDE binary, title "Step 1: Triangle").
- vcpkg FFmpeg has no libx264; test media is generated with the native `mpeg2video` encoder wrapped in MPEG-TS
  (`tools/make_reschange_media.cpp`); there is no external ffmpeg.exe to make RTP test streams in Phase 3.

## Phases
- [x] Phase 0: Recon + architecture design (docs, CMake rework, project skeleton)
- [x] Phase 1: OpenGL static first-frame render from local MP4
- [x] Phase 2: Local MP4 continuous decode with PacketQueue/FrameQueue, decoder + render threads
- [x] Phase 3: UDP/RTP receive (parser, H.264 depacketizer, jitter buffer) wired to decoder (verified 2026-11-13)
- [x] Phase 4: Low-latency tuning (queue bounds, stale-frame drop, metrics, graceful shutdown) (verified 2026-11-13)
- [x] Phase 5: Unit tests (RTP reorder/loss/dup, incomplete FU-A, thread shutdown) + extension points

## Key Questions
1. Does the mixed MSVC/vcpkg toolchain build cleanly after clearing the stale CMake cache (old cache points to F:/WebRTC)?
2. Does FFmpeg 9.0.2 send/receive API behave as expected for the first-frame decode (avcodec_send_packet/receive_frame)?
3. What color range/matrix does the test.mp4 actually use (affects BT.709 limited-range default)?

## Decisions Made
- Toolchain: MSVC 14.52 + Ninja single-config, Debug for phase work.
- Reuse existing `build/vcpkg_installed`; delete only generated cache/project files (never the installed packages).
- Queue strategy: mutex + condition_variable BoundedQueue for PacketQueue/FrameQueue first (Task §3: correctness first). Existing `LFQueue.hpp` retained as an unused candidate.
- FFmpeg includes wrapped in `extern "C"` inside our own RAII wrapper header.
- Phase 1 render path: decode first frame → ensure YUV420P (swscale when needed) → 3 GL_R8 textures → BT.709 limited-range shader (matrix/offset/range as uniforms).
- Phase 2 threading: source loop on `std::jthread` → `PacketQueue` (capacity 24) → decoder loop on `std::jthread` → `FrameQueue` (capacity 3, drop-oldest) → render loop on the main thread. All shutdown via `std::stop_token` + queue `close()`; no detach.
- Phase 2 timing: `PlaybackClock` maps media pts to wall time; source pacing enabled by default (`--unpaced` disables it for queue stress tests). Render branch waits only when the queue is empty (`glfwWaitEventsTimeout`), otherwise polls frames non-blocking.
- Phase 2 test hooks live in `Config` (`pace_source`, `pause_after_frame`/`pause_ms`, `screenshot_path`, `display_frame_limit`) so verification is scriptable from the CLI rather than manual.

## Errors Encountered
- `cmake` not on PATH → use `G:\VS\...\CMake\bin\cmake.exe` after VsDevCmd.
- MinGW g++ cannot link vcpkg MSVC `.lib` import libs for C++ (mangled C names) and lacks `<stop_token>` → superseded by MSVC toolchain.
- Stale `build/CMakeCache.txt` references `F:/WebRTC` → cache must be regenerated.
- FFmpeg 9 headers have no `extern "C"` → wrapped includes in `av_raii.hpp`.
- Fragment shader clamped 0..255 RGB against 0..1 → white screen; fixed by normalizing before clamp.
- Screenshot captured after swap → undefined back buffer; capture moved before swap.
- POST_BUILD shader copy did not run on shader-only edits → `runtime_assets` ALL target.
- Accessor/member name typo (`video_w_` vs `video_width_`).
- Phase 2: `Config` was parsed in `main.cpp` but never applied (client always ran defaults) → added
  `RtcClient::set_config()` called before `open_media`/`open_window`.
- C2664: `av_guess_frame_rate` rejects `const AVStream*` → keep the non-const `AVStream*`.
- "Hang" on a 120-frame run: wrong binary (`build\Debug\rtc_video_engine.exe`, stale IDE build). Ninja output is
  `build-ninja\rtc_video_engine.exe`.
- Generator selected `h264_d3d12va` (hardware, D3D12-only frames) and failed → name lookup `libx264` → `mpeg2video` → `mpeg4`.
- **"Stack around the variable 'client' was corrupted" on the failed-open path** → `ninja -t deps` showed
  `src/main.cpp.obj: #deps 0`; the object predated a `rtc_client.hpp` change, so `Config` had two different
  layouts (ODR violation). Fixed by deleting that one object and rebuilding; after the rebuild main.cpp.obj
  lists 181 deps including the header. Lesson: when a struct layout changes and behavior looks impossible,
  check `ninja -t deps` before debugging logic.
- CMake reconfigure failed with "generator: Ninja does not match the generator used previously" because the
  VS IDE reconfigured `build/` → separate `build-ninja/` configured with `-DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed`.
- C4244 from `libavutil/common.h` / missing `libavcodec/avcodec.h` after dropping FFmpeg include dirs → re-added
  `${FFMPEG_INCLUDE_DIRS}` as `SYSTEM` includes on every target.
- `dump_first_frame` failed to compile under MSVC `/W4` (`fopen` C4996) → switched PGM writing to `std::ofstream`.
- **Phase 3: UDP loss on localhost (71 lost packets, 28 dropped AUs, 64 malformed).** Windows' default UDP
  receive buffer (~64 KB) overflows during a 1080p burst of ~30-40 datagrams; `UdpReceiver::open` now requests
  `SO_RCVBUF = 4 MiB` (non-fatal if capped). Rerun: lost=0, malformed=0.
- **Phase 3: WM_CLOSE hung in RTP mode.** `UdpReceiver::receive(..., timeout_ms=0)` skipped `select` and called
  `recvfrom` on a blocking socket, so the network thread never saw the stop token and `join()` never returned.
  Fixed by always calling `select` with a zero timeval (poll) when the timeout is 0.
- **Phase 3: sender `--reorder-every` never actually reordered.** The pending older packet was sent before its
  successor; fixed the swap so the newer packet is sent first. Duplicate injection also had to use a non-aligned
  interval (`--dup-every=99`) to be visible in the reorder slots.
- **Phase 3: depacketizer counted normal post-loss FU-A continuations as malformed (733 in the loss run).**
  Continuations of an AU already marked corrupt are expected; they are now skipped without incrementing
  `malformed_packets`. Loss run now reports malformed=0.
- **Phase 3: late-joining receiver killed playback.** When the sender started first, the client forwarded P-frames
  that referenced SPS/PPS it never received; FFmpeg returned an error and the decoder thread stopped. The
  depacketizer now starts in resync mode and delivers only IDR AUs (plus parameter-set-only AUs to prime the
  decoder) until the first IDR. Verified: late join drops 2 AUs, resyncs at the next IDR, no decoder stderr.
- FFmpeg 9's `avcodec_send_packet` failure still stops the decoder thread (no per-packet error recovery yet);
  the initial-IDR gate removes the observed trigger. Per-packet recovery is a Phase 4/5 item.
- The planned `--loop` sender flag was never implemented (not needed for the phase tests); documentation now
  lists only the flags that exist.
- **Phase 4: build failed with `cannot open stdint.h` / `cstdint`.** The PowerShell session had not loaded the
  MSVC environment. Builds now run as
  `cmd /c 'call "G:\VS\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 && cmake --build G:\WebRTC\build-ninja'`
  (single-quoted for PowerShell; the vswhere warning during vcvars is harmless).
- **Phase 4: applying the playout deadline to overflow packets regressed loss handling.** With per-packet
  `arrival_us` tracked on overflow entries, a normal `--drop-every=500` run reported lost=1001 and
  overflow_dropped=1001 because keyframe bursts under render backpressure waited out the 30 ms delay in the
  overflow deque. Fix: deliver overflow packets immediately once they are the lowest sequence (the deque
  itself is the latency bound); the unused field was removed. Retest: lost=0 overflow=0 in clean runs.
- **Phase 4: UdpReceiver zero-filled 64 KiB per datagram.** `buffer->resize(kMaxDatagramSize)` followed by
  shrinking to the received size made every next call value-initialize the whole buffer. Now the vector is
  grown once and the valid length is returned via `received_size`; this was the only avoidable per-packet copy.
- **Phase 4: SO_REUSEADDR hid a stale client.** On Windows two processes could bind UDP 5004; datagrams went
  to one socket and the other saw nothing. Replaced with `SO_EXCLUSIVEADDRUSE`; a second client now fails
  `bind failed (WSA error 10048)` and exits 1.
- **Phase 4: first wrap run exited with zero frames.** The client closed before the sender started (wall
  <1 s, displayed=0) — a test-sequencing flake, not a pipeline defect. Re-running with the sender started
  first produced displayed=332, exit 0. Zero-frame runs now intentionally return 2 so this is visible.
- **Phase 4 review: IDR gate cleared without SPS/PPS.** The depacketizer used to end resync on any IDR; with
  no extradata, an IDR that carried neither parameter set nor a preceding parameter-set AU failed in FFmpeg.
  Now SPS and PPS must each have been forwarded (`sps_delivered_`/`pps_delivered_`) before an IDR resync.
- **Phase 4 review: lost head of an AU emitted as complete.** A gap at an AU boundary left the following AU
  looking complete at its marker. Added `gap_before_au_`: the next assembled AU is discarded, without forcing
  another IDR wait (the existing resync state is preserved).
- **Phase 4 review: worker failure could still exit 0; bind happened after window creation.** `run()` now
  returns 2 on a worker error or zero displayed frames, and `open_rtp()` binds before `open_window()`, so a
  port conflict fails fast. The error string is mutex-guarded.
- **Phase 4 review: unbounded sender-controlled buffers and unvalidated NAL payloads.** Added the 8 MiB AU /
  4 MiB fragment caps, STAP-A inner-type checks and FU-A type checks; all overflow paths mark the AU corrupt
  and require a keyframe. SSRC/payload-type mismatches are counted as `foreign` instead of corrupting the
  stream; RTP-parse and depacketizer malformed counts are reported separately.

## Phase 2 verification evidence (build-ninja, zero warnings)
| Run | Command | Result |
|---|---|---|
| A 120 frames | `rtc_video_engine.exe test.mp4 shaders 120` | packets=129, decoded=120, displayed=120, dropped=0; wall=3.601 s; media_span=3.372 s; drift=+0.065 s; startup=0.143 s; textures verified |
| B queue stress | `--unpaced --packet-capacity=4 --frame-capacity=2` limit 240 | packets=340, decoded=340, displayed=32, frame_queue_dropped=308, wall=0.690 s, no deadlock |
| C pause | `--pause-after=60 --pause-ms=1000` | drift=+1.113 s, clock resumed, playback continued |
| D full playback | no frame limit | displayed=334 (6 dropped), wall=9.652 s, drift=-0.083 s, exit 0, queues drained |
| E graceful window close | WM_CLOSE after ~2 s | "render loop finished (displayed=49)", drift=-0.039 s, exit 0 |
| F resolution change | `make_reschange_media.exe reschange.ts` then play it | "[decoder] resolution changed to 1280x720", "[render] video size changed to 1280x720", screenshot written, drift=-0.033 s |

## Phase 3 implementation plan

Goal: replace the file source with a real UDP/RTP source, reusing PacketQueue → decoder → FrameQueue → render unchanged.
Acceptance: an H.264 RTP sender (in-repo tool, since no ffmpeg.exe exists here) → client receives, reorders,
depacketizes complete AUs, decodes and displays; loss/duplicate/reorder/sequence-wrap are exercised.

New modules (`namespace rtc::network`, built as the `rtc_network` static library so Phase 5 tests can link it):

- `udp_receiver.{hpp,cpp}` — bound UDP socket, `select`-based timeout receive, RAII, no blocking forever.
- `rtp_packet.{hpp,cpp}` — RFC 3550 header parse: version, CSRC count, extension, padding, payload bounds.
- `h264_depacketizer.{hpp,cpp}` — Single NAL / STAP-A / FU-A → Annex B access unit on the RTP marker bit;
  sequence gap inside an AU marks it corrupt and discards it; after corruption wait for an IDR AU;
  never submits a partial AU.
- `jitter_buffer.{hpp,cpp}` — bounded map keyed by extended sequence (wrap-safe), playout delay,
  duplicate/ late / reordered / lost counters, overflow flushes lowest instead of growing without bound.

Client wiring:
- `RtcClient::Config` gains `rtp_port`, `jitter_capacity`, `jitter_delay_ms`.
- `RtcClient::open_rtp(port, error)` builds an H.264-only `AVCodecParameters` (no extradata; SPS/PPS arrive in-band)
  and time base `{1, 90000}`; queues are created exactly as in file mode.
- `rtp_loop(stop_token)` = receive → parse → jitter push → pop_due → depacketize → PacketQueue.
  The network thread never blocks indefinitely: `try_push_for` with a bounded retry, else count an AU drop.
  PlaybackClock anchors on the first RTP timestamp; the renderer scheduling is unchanged.
- CLI: `--rtp=PORT`, `--jitter-capacity=N`, `--jitter-delay-ms=N`.

Test sender (`tools/rtp_sender.cpp`, `rtp_sender` target): demuxes an H.264 file (test.mp4 is `avc1`), converts AVCC
length-prefixed NALs to RTP with Single NAL, STAP-A (SPS/PPS) and FU-A for large NALs, real-time pacing, and
fault injection: `--drop-every=N`, `--dup-every=N`, `--reorder-every=N`, `--seq-start=N` (wrap test), `--unpaced`,
`--mtu=N`. Also documented: the equivalent FFmpeg command for machines that have ffmpeg.exe.

Verification checklist:
- [x] Build `rtc_video_engine`, `rtp_sender`, `probe_media` with zero warnings
- [x] Normal RTP run: client displays ≥ 200 frames, decoded/displayed counters sensible, drift small
- [x] Sequence wrap (`--seq-start=65530`) + duplicates + reordering: counters match, AUs still decoded
- [x] Packet loss (`--drop-every=…`): client counts lost packets, drops corrupt AUs, recovers on the next IDR,
      never submits an incomplete AU
- [x] WM_CLOSE during RTP receive: exit 0, all threads joined
- [x] Screenshot from RTP playback shows decoded video (no corruption/color/letterbox errors)
- [x] Docs: README (run commands for both sender paths), architecture §9, notes, `plan/phase3_report.md`

## Phase 3 verification evidence (build-ninja, zero warnings, 2026-11-13)

All runs use `rtc_video_engine.exe test.mp4 shaders <limit> --rtp=5004` plus the in-repo sender
`rtp_sender.exe test.mp4 127.0.0.1 5004 <flags>`. Statistics are the client's final `[rtp]`/`[stats]` lines.

| Run | Sender flags | Client result |
|---|---|---|
| A normal (200 frames) | none | sender sent 12093; received=7454 delivered=7427 lost=0 dup=0 reordered=0 aus=213 dropped_aus=0 malformed=0 queue_drops=0; decoded=205 displayed=200; drift=−0.063 s; startup=0.245 s; exit 0 |
| B wrap+dup+reorder (150) | `--seq-start=65530 --dup-every=99 --reorder-every=50` | sender sent 12213 (120 dup, 241 reorder); received=5585 delivered=5514 lost=0 duplicates=54 reordered=110 aus=162 dropped_aus=0 malformed=0; displayed=150; drift=−0.078 s; exit 0 |
| C loss (no limit, WM_CLOSE) | `--drop-every=500` | sender sent 12069, dropped 24; client received=12069 delivered=12069 lost=24 (= injected) aus=99 dropped_aus=241 malformed=0 keyframe_waits=9; log shows 9 loss→IDR resync pairs; displayed=90; drift=−0.051 s; exit 0 |
| D mid-stream join (100) | sender started 1.2 s first | log `IDR received at seq 1661; resuming`; aus=113 dropped_aus=2 malformed=0; no decoder stderr; displayed=100; exit 0 |
| E WM_CLOSE during live receive | sender paced, close after 2 s | displayed=63; all worker threads joined; exit 0; 415 ms from WM_CLOSE to process exit |
| F screenshot | `rtp_phase3b.ppm` → `plan/phase3_rtp.png` | 1280x720 frame shows the decoded game video; texture verification passed in every run |

Counter identities that confirm the design: in run C, `received == sender sent` (12069), `lost == sender dropped`
(24), and `aus + dropped_aus == sender frames` (99 + 241 = 340). In run A, no loss/duplicate/reorder was
injected and every counter is zero. Run B proves 16-bit sequence wrap from 65530, duplicate suppression and
jitter reordering with zero AUs lost.

## Status at the end of Phase 3
UDP/RTP receive, RFC 3550 parsing, RFC 6184 depacketization, bounded jitter buffer, in-repo RTP sender,
CLI wiring, and all differential tests were verified on 2026-11-13. Phase 4 followed (see below).

## Phase 4 implementation plan (implemented)

Goal: bound latency under backlog and make the receive/decode/render timing measurable and reproducible.

Implemented:
- Render-side staleness: a frame scheduled >150 ms in the past is replaced by the newest queued
  frame (`try_pop_latest`, `render_stale_skipped`); a lag >250 ms (or an RTP timestamp jump) also
  re-anchors the media clock (`render_late_resyncs`, `render_reanchors`). Frames presented >50 ms
  after their due time are counted with a max-lateness value.
- Timing metrics: per-second `[rtp]` receive rate + jitter depth + PacketQueue depth, per-second
  decoder FPS/avg decode time, per-second render FPS, per-run queue high-water marks, decode totals,
  startup, playback drift and video FPS.
- Bounded queues: PacketQueue (24), FrameQueue (3), jitter map (64) + overflow deque (64) and
  depacketizer AU/fragment caps (8 MiB / 4 MiB). A burst test configured 8/2 and hit exactly 8/2.
- Sender disruption: `--pause-at-frame` / `--pause-ms` in the sender; abnormal sender kill test;
  client `--idle-exit-ms` for scripted termination after the first frame once the stream goes silent.
- Shutdown: bind moved to `open_rtp()` before the window; WM_CLOSE under pressure joins both
  workers; exit codes 0/1/2 distinguish normal, open failure, and worker/zero-frame failure.
- Decoder recovery: `DecodeStatus::{Ok,Dropped,Fatal}`; EAGAIN/INVALIDDATA drop the packet and
  continue, persistent failure stops the thread and makes `run()` return 2.
- Copy audit: `UdpReceiver` now grows its 64 KiB datagram buffer once and returns the valid size
  separately (no per-packet zero-fill). Remaining copies are ownership transfers required by the
  jitter buffer, Annex B assembly and FFmpeg's `AVPacket` API.
- Network hardening: SSRC/payload-type latch (`foreign`), RTP-parse vs depacketizer malformed
  counters, first-three malformed datagrams logged with size/parse error, exclusive bind on Windows.

## Phase 4 verification evidence (build-ninja, zero warnings, 2026-11-13)

Client: `rtc_video_engine.exe test.mp4 shaders [limit] --rtp=5004 ...`;
sender: `rtp_sender.exe test.mp4 127.0.0.1 5004 ...`. Final client `[rtp]`/`[stats]` lines.

| Run | Setup | Result |
|---|---|---|
| A normal 200 frames | none | sender sent 12093; received=7403 delivered=7376 lost=0 dup=0 reordered=0 aus=211 dropped_aus=0 malformed=0 keyframe_waits=0 queue_drops=1 overflow=0 foreign=0; decoded=202 displayed=200; packet_queue_max=2 frame_queue_max=2; avg decode 0.16 ms; video_fps=35.02 drift=+0.095 s; exit 0 |
| B wrap+dup+reorder | sender `--seq-start=65530 --dup-every=100 --reorder-every=50`; client `--idle-exit-ms=1500` | sender sent 12213 (120 dup, 241 reorder); received=12213 delivered=12093 lost=0 duplicates=120 reordered=241 aus=340 dropped_aus=0 malformed=0; displayed=332; queue max 3/3; avg decode 0.17 ms; video_fps=35.02; exit 0 |
| C pause/resume | sender `--pause-at-frame=100 --pause-ms=2000`; client `--idle-exit-ms=3000` | received=12093 delivered=12093 aus=340 dropped_aus=0; displayed=332; render_late_resyncs=2, late_max=1.952 s; drift=+2.078 s (media time did not advance during pause); exit 0 |
| D loss `--drop-every=500` | client `--idle-exit-ms=2000` | sender sent 12069, dropped 24; received=12069 lost=24 aus=99 dropped_aus=241 malformed=0 keyframe_waits=9; displayed=81; render_stale_skipped=8; exit 0 |
| E unpaced burst caps | `--unpaced --packet-capacity=8 --frame-capacity=2 --idle-exit-ms=1500` | received=6940 lost=4782 (OS socket overflow, expected unpaced); packet_queue_max=8 frame_queue_max=2 exactly; dropped_aus=61 keyframe_waits=3; displayed=9; no deadlock; exit 0 |
| F abnormal sender exit | kill sender ~mid-stream, close window | client alive; displayed=121; received=4773 delivered=4773 lost=0 aus=139; WM_CLOSE joined workers; exit 0 |
| G bind conflict | second client on the same port | `bind failed (WSA error 10048)` before window creation; exit 1 |

Counter identities: B `received == sent` (12213), `delivered + duplicates == received`; D
`lost == sender dropped` (24) and `aus + dropped_aus == 340` frames; E queue maxima equal the
configured capacities exactly.

## Status
**Phase 4 complete (2026-11-13).** Queue bounds, stale-frame dropping, decode/render timing,
memory-copy reduction, sender pause/resume/abnormal-exit resilience, graceful shutdown and exit
codes are implemented and verified. Final hygiene: the three worker loops were split out of
`src/app/rtc_client.cpp` into `src/app/rtc_client_loops.cpp` (622 + 378 lines, both under the
800-line limit); rebuild plus a 60-frame RTP smoke run passed (`displayed=60`, exit 0). Phase 5 is
next: unit tests for RTP reorder/loss/duplicate,
incomplete FU-A, thread shutdown, plus extension interfaces (audio/RTCP/sync/hardware decode).

## Phase 5 scope

P0:
- Add a test executable (or CTest targets) linking `rtc_network`; cover sequence wrap, reorder,
  duplicate, loss, AU-boundary gap, incomplete FU-A, STAP-A validation, overflow policy.
- Feed the depacketizer hand-built RTP packets; assert exact stats and Annex B output.
- Thread-shutdown test: open queues, fill them, close, verify blocked pops return and join completes.
- Optionally run sender→client in a loop from CTest with a frame limit (sanity integration).

P1:
- Reserve interfaces: `RequestKeyframeCallback` (PLI/FIR hook), audio track placeholder, explicit
  sender-clock/SR hook for true end-to-end latency, hardware-decoder factory.
- Document which copies are inherent vs removable if jitter/depacketizer are fused later.

### Phase 5 execution

- [x] Register CTest cases for jitter order, wrap, duplicates, loss and overflow,
  exact H.264 output and recovery, and queue close and thread join.
- [x] Add extension interfaces at the RTP and decoder boundaries and document
  buffer ownership and copies.
- [x] Build with MSVC, run CTest, and smoke-test local playback and the localhost RTP path.

See [Phase 5 report](phase5_report.md) for build paths and verification details.
