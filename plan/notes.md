# Notes: Phase 1 Findings

## Environment
- VS at `G:\VS` (MSVC 14.52.37025, CMake 4.3.1, Ninja). Traditional VS paths (`C:\Program Files\Microsoft Visual Studio\2022`,
  `F:\Microsoft Visual Studio\2022`) exist but are empty; vswhere finds nothing.
- vcpkg at `G:\vcpkg`, manifest mode; existing packages under `build/vcpkg_installed` (ffmpeg 9.0.2, glfw3, glad).
  Reusing them after clearing the CMake cache avoided a multi-minute ffmpeg source rebuild (config took ~7 s).
- MinGW GCC 8.1 (`F:\MinGW`) exists but cannot compile C++20 (`<stop_token>` missing) and cannot link vcpkg
  MSVC `.lib` import libraries for C++ symbols → not used.

## Toolchain / linking facts
- FFmpeg 9 headers contain **no `extern "C"` guards**. All FFmpeg includes are wrapped in `extern "C"` inside
  `include/common/av_raii.hpp`; without it MSVC/GCC look for C++-mangled names and fail to link.
- `vcpkg_installed/x64-windows` provides `FindFFMPEG.cmake` + wrapper, so plain `find_package(FFMPEG REQUIRED)`
  gives `FFMPEG_INCLUDE_DIRS` and `FFMPEG_LIBRARIES`. vcpkg applocal-deps copies ffmpeg/glfw DLLs next to the exe.
- Stale `build/CMakeCache.txt` pointed at `F:/WebRTC`; only generated files were removed, `vcpkg_installed` kept.

## Phase 1 debugging log
1. **White screen (all pixels ~255).** Decoded Y mean was 82 (verified with `dump_first_frame` + PGM), textures
   verified byte-identical via `glGetTexImage` readback, Y sampling rendered correctly, U/V sampling correct,
   uniforms (offset/scale/matrix) all delivered correctly.
   Root cause: the fragment shader computed `rgb` in **0..255 sample units** but then did `clamp(rgb, 0.0, 1.0)`
   → everything clipped to white. Fix: normalize `yuv` by 255 before the matrix multiply and clamp after.
2. **Screenshot garbage.** Capturing after `glfwSwapBuffers` reads an undefined back buffer. Capture moved to
   after `draw()` and before `glfwSwapBuffers()`. Verified by a red-clear test that read back exactly (255,0,0).
3. **Shader edits not picked up by build.** `add_custom_command(TARGET ... POST_BUILD)` only runs on relink;
   replaced with an `ALL` custom target (`runtime_assets`) that always copies `shaders/` and `test.mp4`.
4. Compile error: accessor returned `video_w_` while the member is `video_width_` (typo).

## Verified measurements (Phase 1)
- test.mp4 first frame: 1920x1080 YUV420P, strides Y=1920 U=960 V=960 (tightly packed, direct upload path).
- Decoded Y plane mean 82.127, min 8, max 244.
- GL readback of Y plane mean 82.11 (matches decode; residual difference is GL_LINEAR minification in the
  1280x720 window, not an upload error).
- Final rendered frame mean RGB ≈ (92.5, 73.6, 64.0), center pixel (65,57,45) — consistent with the source
  frame's warm/red palette. Screenshot kept at `plan/phase1_screenshot.png`.

## Phase 2 items identified during Phase 1 (all implemented — see the Phase 2 section below)
- `VideoDecoder` module: FFmpeg send/receive loop, `av_frame_move_ref` into `VideoFrame`,
  `AVERROR(EAGAIN)`/`AVERROR_EOF` handling, sws conversion only when needed.
- `BoundedQueue<T>` (mutex + condition_variable, close semantics) — the pre-existing
  `include/common/ThreadSafeQueue.hpp` (lock-free, no blocking pop/close) is not used yet.
- Queue depth / decode time / FPS metrics; drop-oldest policy in FrameQueue.
- Chroma location + color space should be derived from stream metadata instead of defaulting to BT.709.

# Notes: Phase 2 Findings

## Build environment change
- The Visual Studio IDE reconfigured `G:\WebRTC\build` (its CMake integration rewrites the cache with the
  "Visual Studio 18 2026" generator), which makes any Ninja configure in that directory fail. The Ninja
  build was moved to `G:\WebRTC\build-ninja` and reuses the already-installed packages:
  `-DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed` (configure ~5 s, no FFmpeg rebuild).
- `temp\configure.bat` / `temp\build.bat` are the canonical build entry points.

## MSVC/Ninja dependency tracking (important)
- `ninja -t deps` lists one record per object with `#deps N` and the included headers.
- After adding fields to `rtc_client.hpp`, `src\main.cpp.obj` still reported `#deps 0` and kept the old
  `sizeof(Config)`. Result: a runtime stack-corruption dialog (`Run-Time Check Failure #2`) only on paths that
  touched the struct. Deleting that single object forced a real recompile; the record then showed 181 deps.
- Rule for future phases: when a header layout changes and the runtime behavior looks impossible, check
  `ninja -t deps` for objects with `#deps 0` before chasing logic bugs.

## Timing model and metrics
- `PlaybackClock`: media pts → wall-time mapping with a pause shift. `start()` is called on the first packet
  dts, `wait_until_due()` blocks the source thread until the next frame is due. `--unpaced` skips both, which
  makes the queue limits observable in a fraction of a second.
- Drift is split into two numbers so a slow start is not confused with a broken clock:
  - `startup` = wall time from clock start to the first displayed frame,
  - `playback_drift` = (wall span between first and last displayed frame) − (media pts span).
- Pause test (`--pause-after`/`--pause-ms`) shows the shift directly: +1.113 s drift after a 1 s pause, i.e.
  the clock stops while wall time keeps running, and the render loop resumes at the right media time.

## Queue semantics actually exercised
- PacketQueue capacity 4 / FrameQueue capacity 2 with no pacing: 340 packets produced and consumed, only
  32 frames reached the screen, 308 were dropped as stale (`frame_queue_dropped`). No deadlock, no unbounded
  growth, source thread observes the stop token while blocked on a full queue (20 ms `try_push_for` retry).
- Full playback drains to EOF: producer closes the packet queue, decoder sees EOF, closes the frame queue,
  render loop ends on the closed-queue predicate instead of spinning.

## Resolution change
- `VideoDecoder::receive_frames` compares new frame width/height with the last emitted frame and reports
  `resolution_changed_` once. `GLRenderer::upload_frame` reallocates textures when the view size differs.
- No external ffmpeg.exe exists on this machine and the vcpkg build has no libx264, so
  `tools/make_reschange_media.cpp` generates the test clip itself with the native `mpeg2video` encoder in
  MPEG-TS: 60 frames at 640x360, then 60 frames at 1280x720, chroma swapped between segments.
- Verified log lines: `[decoder] resolution changed to 1280x720` and `[render] video size changed to 1280x720`;
  screenshot `plan/phase2_reschange.png` shows the 1280x720 segment filling the letterboxed window.

## Screenshot pipeline
- The app writes PPM (P6) rows bottom-up (GL order). The PowerShell converter that produced the PNG maps
  source row `h-1-y` into bitmap row `y`; without that the image is upside-down.

## Phase 3 inputs (facts for the next phase)
- There is no ffmpeg.exe/ffprobe.exe on PATH, so the RTP test sender cannot be an external command. Options:
  a small in-repo sender tool built from the same FFmpeg libs (avformat `rtp` muxer, `h264`/`mpeg2video`
  payload), or a synthetic depacketizer test that feeds hand-built RTP packets into the receiver.
- FFmpeg 9 `FindFFMPEG.cmake` from vcpkg already provides `avformat` (needed for the sender only, not the client).

# Notes: Phase 3 Findings

## Network receive path
- `UdpReceiver` binds `0.0.0.0:<port>`, sets `SO_REUSEADDR`, and requests `SO_RCVBUF = 4 MiB`. The 4 MiB
  buffer was necessary: with the Windows default (~64 KB), a 1080p frame burst (~30-40 datagrams) overflowed
  and the client lost 71 packets / 28 AUs on localhost. With the larger buffer, loss is zero unless injected.
- The receive call **always** uses `select` with a zero timeval for polling. The first version skipped `select`
  when `timeout_ms == 0` and called `recvfrom` directly; on a blocking socket that blocked forever once the
  sender stopped, so `request_stop()` + `join()` hung the process after the window closed. The zero-timeval
  poll is the fix; the network thread now observes the stop request within the 5 ms first wait.
- `rtp_loop` drains up to 64 datagrams per outer iteration (first wait 5 ms, then polls), so a burst is consumed
  without sleeping between packets, but the loop still checks the stop token at least every 5 ms.

## Jitter buffer
- Sequence numbers are extended to 64 bits with an `int16_t` delta, so `65535 -> 0` is +1. The `--seq-start=65530`
  run exercises this on the first few packets of the stream; no packet is counted lost across the wrap.
- The buffer is a `std::map` keyed by extended sequence, capacity 64. When capacity is exceeded, the oldest packet
  moves to a bounded `overflow_` deque rather than being destroyed; `pop_lowest` merges the two by sequence.
  This keeps late-but-still-useful packets available while never growing without bound.
- Playout delay is 30 ms from arrival per packet; `pop_due` returns the lowest sequence once its delay has
  elapsed. A gap advances `next_expected_` and counts exactly the missing sequence numbers as `lost`.
- Before the first delivery, reordering is absorbed by lowering `next_expected_`; after delivery, any extended
  sequence ≤ `last_delivered_` is a duplicate and is dropped.

## Depacketizer
- AU boundary is the RTP marker bit. Supported payloads: Single NAL (types 1-23, including IDR 5), STAP-A (24)
  with 2-byte lengths, FU-A (28) with start/end/type checks. STAP-B/MTAP/FU-B are rejected as malformed.
- A sequence gap while an AU or fragment is in progress discards the AU and enters resync mode; a gap between
  AUs only loses that AU (no forced IDR wait). AUs are only emitted after the marker and are never partial.
- Resync mode starts **on** at receiver creation: a client that joins mid-stream must not forward P-frames
  whose SPS/PPS it never saw. Parameter-set-only AUs (SPS/PPS, no slice) are allowed through to prime the
  decoder; any AU containing a slice waits for an IDR. This was verified by starting the sender 1.2 s before
  the client: it dropped 2 AUs, resynced at the next IDR (seq 1661), and had no decoder stderr.
- Post-loss FU-A continuation packets belong to an AU that is already discarded; they are skipped without
  counting as malformed. The first version counted each of them, producing `malformed=733` in the loss run;
  after the classification fix the same run reports `malformed=0` and `lost=24`.
- Counter identity in the loss run: sender generated 340 frames → client `aus=99` + `dropped_aus=241`.
  `received=12069` equals the sender's `sent=12069`; `lost=24` equals the sender's `dropped=24`.

## RTP test sender
- `tools/rtp_sender` demuxes the MP4 with FFmpeg, converts AVCC length prefixes to Annex B, extracts SPS/PPS from
  extradata, and emits parameter sets before every IDR. Leading non-VCL NALs are aggregated as STAP-A; large
  NALs are split as FU-A; timestamps are 90 kHz and pacing follows the media time.
- Injection order: drop → reorder → duplicate. Reordering originally sent the pending older packet before the
  current newer one, so capture order was unchanged. Fixed `emit()` to send the newer packet first, then the
  older one, which makes the jitter buffer observe a real reorder. Duplicate injection is only observable if
  it does not land on the same slots as reordering; `--dup-every=99` with `--reorder-every=50` was used.
- Counters in run B (client stops at 150 frames, so only part of the stream is received):
  `duplicates=54`, `reordered=110`, `lost=0`, `aus=162`, all AUs decoded.

## Playback and shutdown
- Playback clock anchors on the first delivered RTP timestamp (90 kHz → microseconds). Measured drift is
  −0.051 to −0.086 s; startup is 0.20-0.29 s with a 30 ms jitter delay.
- WM_CLOSE during a live RTP stream exits cleanly: all worker threads join, `exit code 0`; measured 415 ms
  from the posted close message to process exit (includes decoder flush and GL teardown).
- The screenshot path (`plan/phase3_rtp.png`, converted from `rtp_phase3b.ppm`) shows a full, correctly
  rendered game frame, confirming RTP → depacketizer → decoder → GL output end to end.

## Phase 4 inputs
- Add per-packet decoder error recovery: a failed `avcodec_send_packet` currently stops the decoder thread.
- Add decode/render timing and a real end-to-end latency basis (the sender's media clock is not currently
  communicated to the client; RTP timestamps only provide relative playback timing).
- Exercise sender stop/restart, prolonged no-packet periods, and window close under a full packet queue.
- Consider an RTCP PLI/FIR hook (Phase 5) instead of the current "wait for the next IDR" recovery only.

# Notes: Phase 4 Findings

## Queue bounds and burst behavior
- Bounds in the verified build: PacketQueue 24, FrameQueue 3 (`push_drop_oldest`), jitter map 64,
  jitter overflow deque 64 (hard max 128 packets), depacketizer AU 8 MiB, FU-A fragment 4 MiB.
- The unpaced burst run used `--packet-capacity=8 --frame-capacity=2`; the measured maxima were exactly
  `packet_queue_max=8` and `frame_queue_max=2`. The network thread never blocked indefinitely: it used
  a 20 ms retry per AU and counted `queue_drops` when the retry budget expired.
- Under the unpaced burst the kernel dropped 4782 packets (`lost=4782` at playout) even with a 4 MiB
  `SO_RCVBUF`; this is the expected OS-level overflow when ~12k packets are sent as fast as possible. The
  client stayed responsive, decoded 132 AUs, displayed 9 frames, and exited via `--idle-exit-ms=1500`.

## Render-side staleness
- Two thresholds (`src/app/rtc_client.cpp`):
  - `kRenderStallThresholdUs = 150 ms`: the display is mildly behind; `try_pop_latest` replaces the pending
    frame with the newest queued one and counts `render_stale_skipped`. It does not re-anchor.
  - `kDiscontinuityThresholdUs = 250 ms`: the schedule is far behind or the RTP timestamp jumps; the renderer
    jumps to the newest frame if one is queued and re-anchors the clock (`render_late_resyncs` /
    `render_reanchors`).
- Observed: loss run re-anchored 8 times and skipped 8 stale frames; abnormal-exit run skipped 5; a 2 s
  sender pause produced 2 late resyncs (queue empty, so skipped=0) with `render_late_max=1.952 s`. No run
  deadlocked or kept a growing queue.
- `display_late_frames` counts frames presented >50 ms after their due time; `display_late_max_us_` keeps
  the worst lateness. These are diagnostic, not corrective.
- `try_pop_latest` adds the discarded queue entries to the FrameQueue's `dropped_count`, so
  `frame_queue_dropped` includes both `push_drop_oldest` evictions and render-side stale skips. The
  `render_stale_skipped` statistic is the render-side view (skipped queued frames plus the replaced
  pending frame); it is not an additional drop beyond the queue total.

## Pause/resume semantics
- Pausing the sender stops the media timeline, not the client clock. When packets resume, the next frame's
  PTS is ~2 s older relative to wall time, so the renderer sees a late schedule; it re-anchors and playback
  continues. The reported `playback_drift=+2.078 s` after a 2 s pause is expected: media PTS span still
  covers 9.364 s while wall span covers 11.442 s. This is not a clock bug.
- Sender flags `--pause-at-frame=N --pause-ms=N` trigger the pause; the client `--idle-exit-ms` is a
  diagnostic stop and is not used for the pause test (the pause is shorter than the idle threshold).

## Decode/render timing
- Per-second decoder line reports decode FPS and average `avcodec_send_packet` + `receive_frame` time; per-run
  totals: `decode_samples`, `dropped_aus`, `avg_decode`. The measured decoder-thread wall time averaged
  0.15–0.17 ms here. That number is surprisingly low for 1080p because `thread_count=0` lets FFmpeg use
  frame threading: decode work can overlap across worker threads, so this is per-call wall time, not CPU
  time or full-frame decode cost. The burst run averaged 1.90 ms under backpressure. The value excludes
  render/upload.
- Render line reports displayed FPS and FrameQueue depth; per-run `video_fps` divides displayed frames by
  wall span between first and last display. Clean runs measured 35.02 FPS (the source is 30 fps; the
  1080p clip's first frames are denser) and the loss run measured 8.78 FPS.
- Caveat: under RDP or an occluded window, `glfwSwapBuffers` can block and the FPS numbers collapse
  independent of receive/decode. The performance table uses local, visible-window runs; a number captured
  over RDP is not a pipeline measurement.

## Memory-copy audit
- Fixed: `UdpReceiver` previously resized its 64 KiB datagram buffer to the packet size after every receive,
  which made the next `resize(kMaxDatagramSize)` value-initialize (zero) 64 KiB per datagram. It now grows
  once, keeps the capacity, and returns `received_size` separately. This was the only avoidable copy found.
- Still required:
  - Jitter `push` copies the payload because the datagram buffer is reused and packets must survive
    reordering; `BufferedPacket` later moves the payload into the depacketizer path.
  - Depacketizer `append_nal` copies NAL fragments into the Annex B access unit (aggregation by nature).
  - `AVPacket` construction for FFmpeg owns its buffer; `avcodec_send_packet` requires that lifetime.
  - Decoder output is moved, not copied: `av_frame_move_ref` into `VideoFrame`, then moved into FrameQueue
    and out to the renderer.
  - The renderer uploads planes directly when `linesize == width`; only padded strides take a row copy.
- Fusing jitter and depacketization could remove the payload copy, but it would couple two modules that
  Phase 5 wants to unit-test independently. Not done in Phase 4.

## Decoder error recovery and exit codes
- `VideoDecoder` returns `DecodeStatus::{Ok,Dropped,Fatal}`. `AVERROR(EAGAIN)` / `AVERROR_INVALIDDATA` are
  `Dropped`: the packet is discarded and the loop continues, counting `decoder_dropped_packets_`. Other
  send errors are `Fatal` and stop the decoder thread; `run()` returns 2 if any worker recorded an error
  (`set_error` is mutex-guarded).
- Exit codes: 0 = normal; 1 = open/bind failure; 2 = worker error or zero frames displayed.
  A socket `select`/`recvfrom` failure is routed through `set_error()` as well, so it returns 2 instead of
  looking like a clean close.
- `open_rtp()` now binds the socket before the window is created. A stale client holding the port is
  reported as `bind failed (WSA error 10048)` and exits 1 instead of opening a window that receives nothing.

## Network hardening and malformed diagnostics
- The first RTP stream's SSRC and payload type are latched; mismatches are dropped and counted as `foreign`. This
  prevents a second sender or RTCP-muxed packets from corrupting sequence tracking.
- Final counts are split: `malformed (rtp_parse=X depacketizer=Y)`. The first three RTP parse failures log
  datagram size and parser error. A single earlier `malformed=1` datagram was not reproducible in six later
  runs; with the split counters all runs report `rtp_parse=0 depacketizer=0`. The diagnostic remains for
  any recurrence.
- Depacketizer hardening: parameter sets are tracked per emitted AU; IDR resync requires SPS and PPS to
  have been forwarded; a sequence gap at an AU boundary discards the next AU (`gap_before_au_`); malformed
  aggregation, FU-A type errors and over-cap buffers all mark the AU corrupt and force a keyframe wait.
- The earlier Phase 3 statement "a gap between AUs only loses that AU" is superseded: a boundary gap is
  ambiguous (whole AU lost vs head of the next AU lost), so the next AU is discarded at its marker.

## Sender disruption tests
- Pause/resume: sender paused 2 s at media frame 100 and resumed; client displayed 332/340 frames, no loss,
  two renderer late resyncs, exit 0. The 8 missing frames are FFmpeg decoder latency: the RTP path closes
  without `flush()`, so trailing frames still inside the decoder are not emitted at shutdown.
- Abnormal exit: sender process killed mid-stream; client remained responsive with the last frame on screen,
  decoded 139 AUs/displayed 121 before WM_CLOSE, joined both workers and exited 0.
- Sender restart (as opposed to resume) is not supported: a new SSRC/PT is counted as `foreign`, and a
  sequence reset with the same SSRC is treated as an ancient duplicate by the 64-bit extension. Only a
  pause with continuous sequence numbers was tested and recovers. Restart detection needs a new stream
  epoch (RTCP/SSRC change or timestamp jump) and is Phase 5 work.
- Bind conflict: with the first client running, the second client failed before window creation and exited 1.
- Graceful close: WM_CLOSE during live receive joins network + decoder within the 5 ms receive poll; all
  Phase 3/4 close tests exited 0 (except the intentional zero-frame policy above).

## Review follow-up
- An independent review of the pre-fix code reported eight findings (IDR gate without parameter sets, lost
  AU head, worker-error exit code/bind timing, SSRC/PT validation, unbounded AU/fragment buffers, unordered
  overflow deque, error-string race, unvalidated inner NAL types). All were addressed before the verification
  table; the overflow deadline part was deliberately not adopted because it regressed loss handling
  (see task_plan errors). A second review was started on the post-fix code but produced no output for
  17 minutes and was stopped; it returned no findings. The post-fix state is therefore covered by the
  first review's fixes plus the rebuild and smoke run below, not by a second independent review.

## Final layout and smoke test
- `src/app/rtc_client.cpp` (622 lines) kept lifecycle/open/render/summary; the three worker loops
  (`source_loop`, `rtp_loop`, `decoder_loop`) moved to `src/app/rtc_client_loops.cpp` (378 lines)
  to respect the 800-line file limit. CMakeLists adds the new translation unit.
- Rebuild: `rtc_client_loops.cpp.obj` + `rtc_client.cpp.obj` + link + asset copy, zero warnings.
- Smoke after the split (60-frame limit): `received=1976 delivered=1967 lost=0 duplicates=0
  reordered=0 aus=79 dropped_aus=0 malformed=0`, `displayed=60`, `[app] exit code 0`,
  render_late_resyncs=1, avg_decode=2.36 ms (first-frame shader/decoder warm-up included).


## Phase 5 design

`RtcClient` owns the queues and worker lifetimes. The source worker owns the
jitter buffer and depacketizer and moves encoded AUs through `PacketQueue`.
The decoder worker owns its backend and moves decoded frames through
`FrameQueue`. The main thread consumes frames and owns GLFW/GL resources.
CTest can use `rtc_network` and the header-only queue without touching GL or FFmpeg.

Phase 5 verification used a separate CMake NMake build with installed vcpkg
packages after manifest-lock access failed and Ninja stalled. Five CTest cases
passed, queue shutdown passed 20 repeats, and both the local and localhost RTP
paths reached their 30-frame limits and joined both workers. See
`phase5_report.md` for the commands and logs.
