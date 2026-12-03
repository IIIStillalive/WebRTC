# Architecture Design — RTC Video Client Prototype

> Scope: Phase 1 implements only the static-frame path. Everything below that is marked
> "Phase N" is design-only and must not be implemented early.

## 1. Module dependency graph

```
                      +---------------------+
                      |      app/           |
                      |   RtcClient         |  (Phase 2+ owner of threads & lifetime)
                      +----------+----------+
                                 |
        +------------------------+------------------------+
        |                        |                        |
+-------v--------+      +--------v--------+      +--------v---------+
| network/       |      | codec/          |      | renderer/        |
| UdpReceiver    |      | VideoDecoder    |      | GLRenderer       |
| RtpParser      |      | (avcodec only)  |      | Shader           |
| H264Depacket.  |      +--------+--------+      +--------+---------+
| JitterBuffer   |               |                        |
+-------+--------+               |                        |
        |                        |                        |
        +----------> common/ <----+------------------------+
                     | bounded_queue.hpp (PacketQueue / FrameQueue)
                     | av_raii.hpp      (AVFrame/AVPacket/AVCodecContext/SwsContext/FormatCtx)
                     | video_types.hpp (Yuv420pView, VideoFrame, ColorSpaceDesc)
                     | playback_clock.hpp (media→wall scheduling)
                     | encoded_packet.hpp (EncodedPacket handed to the decoder)
                     | (Phase 4 counters live in RtcClient as atomics; no metrics.hpp)
```

Rules enforced by this graph:
- `network/*` never includes FFmpeg codec headers (only avutil helpers where unavoidable) and never includes GL.
- `codec/*` never touches sockets or queues' network side; it only consumes `EncodedPacket` and produces `VideoFrame`.
- `renderer/*` knows nothing about RTP/H.264; it consumes `VideoFrame` (YUV420P view) only.
- `app/*` is the only module that knows all three and owns thread creation/shutdown.
- `common/*` has no dependency on network/codec/renderer.

## 2. Thread topology (Phase 4 end state)

```
UDP socket
   |
   v
[Network Thread]  --- EncodedPacket --->  PacketQueue  ---> [Decoder Thread] --- VideoFrame ---> FrameQueue ---> [Render Thread = main]
   recvfrom            (SPSC, bounded,         (mutex+cv,        avcodec_send_packet             (bounded 2-3,   GLFW + GL context,
   RTP parse            move-only,             bounded)          avcodec_receive_frame loop        non-blocking)   textures, draw,
   depacketize          close-aware)                                                                              swap, poll
   jitter buffer
   Annex B assembly
```

Thread ownership is strict; a table of shared mutable state is given in §4.

## 3. Data ownership & lifetime

| Object | Created / destroyed in | Passed across threads as | Notes |
|---|---|---|---|
| UDP socket | Bound in `open_rtp()` on the main thread; used by Network thread; closed after join | – | `select`-based: 5 ms first wait, then zero-timeval polls; never blocks in `recvfrom` |
| RTP packet structs | Network thread | by value / moved into JitterBuffer | POD, no FFmpeg pointers |
| `EncodedPacket` (Annex B bytes + metadata) | Network thread | moved into PacketQueue | `std::vector<uint8_t>` + seq/ts/ssrc/keyframe flag; no external pointers |
| `AVCodecContext` | Decoder thread only | – | never touched by other threads; freed via RAII at decoder exit |
| `AVPacket` | Decoder thread | – | allocated per packet, `av_packet_unref` after send; RAII wrapper |
| `AVFrame` (decoded) | Decoder thread allocates, refcount handed to FrameQueue | `std::shared_ptr<VideoFrame>` or moved `VideoFrame` with `av_frame_move_ref` | Decoder's own `AVFrame` is reused; the queue receives a *moved ref*, so no pointer into decoder scratch memory is ever shared |
| `VideoFrame` in FrameQueue | Produced by decoder, consumed by render | queue drop policy removes oldest | Render uploads into GL textures; never retains the AVFrame after upload |
| GL textures / VAO / VBO / EBO / program | Render thread (context current) | – | created in `GLRenderer::Initialize`, freed in `Shutdown()` on same thread |
| Shader program | Render thread | – | RAII `Shader` object; `glDeleteProgram` in destructor, only when context is current |

AVFrame reference rules (Phase 2 detail):
1. Decoder keeps one reusable `AVFrame recv_frame`; after a successful `avcodec_receive_frame`,
   a `VideoFrame dst` is prepared with `av_frame_alloc()` and populated via **`av_frame_move_ref`**
   (fastest, transfers the ref) — the decoder's frame is then empty again after `av_frame_unref`.
2. If a copy is needed (e.g., format conversion output), `av_frame_ref` is used and both sides own a reference.
3. Nothing ever exposes a raw `uint8_t*` beyond the lifetime of its owning `AVFrame`.

## 4. Shared mutable state (concurrency contract)

| State | Owner thread | Other threads' access |
|---|---|---|
| UDP receive buffer | Network | none (thread-local) |
| JitterBuffer map | Network | none |
| PacketQueue internals | guarded by its mutex | Decoder blocks on cv; Network uses try_push (never blocks indefinitely) |
| Decoder context + sws context | Decoder | none |
| FrameQueue internals | guarded by its mutex | Render uses try_pop (+ drop-oldest); Decoder uses blocking push |
| GL objects | Render (main) | none |
| Stop flag (`std::stop_source` / atomic) | All read, app writes | atomic only |
| Metrics counters | producers write atomics, render thread reads/prints | atomics, no locks on hot path |

## 5. Queue ownership model

### PacketQueue (Network → Decoder)
- Capacity: 24 access units by default (configurable; the burst test used 8).
- Elements: `EncodedPacket` (move-only, self-contained bytes).
- Push: **bounded, non-blocking with a short timeout** — the network thread retries for up to 8 × 5 ms;
  if the queue is still full it drops the incoming AU and counts a `queue_drops` statistic. It never
  evicts an older AU (P-frames may depend on it) and never blocks receive indefinitely (Task §3).
- Pop: blocking with cv, wakeable by `close()`.
- `close()` sets a flag under the mutex, notifies all, and makes both push and pop return false.
  Destruction joins producers/consumers before tearing down storage.
- Decoding dependency: an access unit is only pushed if it is *complete* (single NAL / STAP-A /
  full FU-A sequence, or a complete frame when no FU-A). Partial AUs are discarded, never sent.

### FrameQueue (Decoder → Render)
- Capacity: 2–3 frames.
- Elements: `VideoFrame` (owned AVFrame ref).
- Push: if full, decoder **drops the oldest** frame (it is stale by definition) and increments
  `frames_dropped_stale`; this keeps latency bounded.
- Pop: strictly non-blocking (`try_pop`); the render thread never waits. If empty, it re-draws
  the previous texture (previous frame stays resident in GL textures).
- Shutdown: `close()` + cv notify; render drains any remaining frames by dropping them;
  every AVFrame is freed exactly once through RAII.

## 6. H.264 recovery policy (Phase 4)

Without RTCP PLI/FIR or signaling in Phases 1–4, recovery is:
1. After a detected loss inside an AU, discard the AU (never submit a corrupt AU to FFmpeg).
2. Count consecutive losses; if a NAL/frame boundary is missing, mark the decoder "needs keyframe".
3. While "needs keyframe", instruct the depacketizer to drop non-IDR NALUs until an IDR
   (NAL type 5) whose SPS and PPS are known to have been forwarded arrives.
4. A sequence gap at an AU boundary discards the *next* assembled AU as well: the head of that
   AU may be the lost packet(s), and the remaining packets could otherwise look complete at the
   marker. The next-next AU starts from a known sequence and is accepted normally.
5. Reserve a `RequestKeyframeCallback` hook in `VideoDecoder`/`RtcClient` for Phase 5 (RTCP PLI/FIR);
   Phase 4 has no signaling, so recovery is IDR-gating only.
6. FFmpeg-level: submit `avcodec_flush_buffers()` only on a resync (keyframe arrival after
   unrecoverable state), never per dropped packet. (Not needed by the current supported flows.)
7. Decoder errors: `AVERROR(EAGAIN)`/`AVERROR_INVALIDDATA` drop the packet and continue; a fatal error
   stops the decoder thread and `RtcClient::run()` reports exit code 2.

## 7. Phase 1 implementation detail (implemented)

Files:
```
include/common/av_raii.hpp        FFmpeg RAII (FormatCtx, CodecCtx, Frame, Packet, Sws)
include/common/video_types.hpp    Yuv420pView / PlaneView / ColorSpaceDesc / VideoFrame
include/renderer/shader.hpp       Shader compile/link/uniform RAII
include/renderer/gl_renderer.hpp  Window-sized YUV quad renderer, texture realloc
src/renderer/shader.cpp
src/renderer/gl_renderer.cpp
src/main.cpp                      Phase 1 harness: decode 1 frame of test.mp4, render loop
shaders/video.vert  shaders/video.frag
```

Phase 1 behavior:
- main: init GLFW → GL 3.3 core → GLAD → `GLRenderer::Initialize` → decode first frame
  (`avformat_open_input`/`avcodec_send_packet`/`avcodec_receive_frame` loop) → ensure YUV420P
  (swscale if needed) → `GLRenderer::UpdateFrame` → loop `glfwPollEvents` + `Draw` until ESC/close.
- Texture upload: Y/U/V as `GL_R8` + `GL_RED`; `glPixelStorei(GL_UNPACK_ALIGNMENT, 1)`;
  row copy when `linesize != width` (no reliance on tight packing).
- Fragment shader: BT.709 limited range by default, matrix/offset/range supplied as uniforms from
  `ColorSpaceDesc` so BT.601 / full-range is a one-line config change.
- Aspect-ratio-preserving letterbox via vertex positions computed from window/frame size
  (keeps the 2D quad but leaves texture-on-3D-model possible later).

Acceptance: stable first frame with correct colors, no misalignment, no leaks reported by the
Debug CRT at exit (`_CrtDumpMemoryLeaks` check is only meaningful for our own allocations;
FFmpeg/GL leaks are checked by balanced create/destroy calls in code review).

## 8. Phase 2 implementation detail (implemented)

Files:
```
include/app/rtc_client.hpp        Config + orchestration API (threads, queues, metrics)
src/app/rtc_client.cpp            source_loop / decoder_loop / render loop, run(), shutdown
                                  (the two worker loops moved to rtc_client_loops.cpp in Phase 4)
include/codec/video_decoder.hpp
src/codec/video_decoder.cpp       avcodec_send_packet/receive_frame loop, sws cache, size-change signal
include/common/bounded_queue.hpp  BoundedQueue<T>: blocking pop, try_push_for, drop_oldest, close()
include/common/playback_clock.hpp media->wall mapping with pause shift
tools/make_reschange_media.cpp    test asset generator (resolution change mid-stream)
```

Thread topology as implemented:

| Thread | Function | Input | Output | Stopping condition |
|---|---|---|---|---|
| Source (`std::jthread`) | `RtcClient::source_loop` | `AVFormatContext` demuxer | PacketQueue | stop token, EOF, or closed queue; `PacketQueue::close()` at EOF |
| Decoder (`std::jthread`) | `RtcClient::decoder_loop` | PacketQueue (blocking pop) | FrameQueue (`push_drop_oldest`) | stop token or closed+empty PacketQueue; `FrameQueue::close()` |
| Render (main thread) | `RtcClient::run` | FrameQueue (`try_pop`) | GL textures / window | ESC, window close, display limit, or closed+empty FrameQueue |

Ownership rules as implemented:
- `AvFormatContextPtr` / `AVStream*` are created in `open_media()` on the calling thread and only used by the
  source thread afterwards; `open_media()` finishes before `run()` spawns threads.
- `VideoDecoder` (and therefore `AVCodecContext` + `SwsContext`) is constructed at the top of `decoder_loop`
  and destroyed when it returns → all FFmpeg codec objects live and die on the decoder thread.
- Decoded `AVFrame`s are transferred with `av_frame_move_ref` into a `VideoFrame` that owns its ref; the decoder's
  scratch `AVFrame` is empty afterwards, so nothing points into decoder memory once it leaves the thread.
- `BoundedQueue` warrants that `close()` wakes both push and pop waiters; `pop()` returns false only when
  closed *and* empty, so closing never loses queued items.

Timing model:
- `PlaybackClock::start(first_dts)` anchors media time to wall time; `wait_until_due(dts)` sleeps the source
  thread until that media time is reached, with a `stop_token`-aware wait so shutdown is immediate.
- `pause()` / `resume()` shift the anchor by the paused duration, so the mapping stays continuous.
- Render waits only when there is nothing to draw (`glfwWaitEventsTimeout(0.02)`), otherwise it consumes
  frames non-blockingly and keeps vsync through `glfwSwapBuffers`.
- Reported metrics split latency from drift:
  `startup` = wall time from clock start to first displayed frame,
  `playback_drift` = wall span of displayed frames − media pts span of those frames.
  Negative drift means the media timeline is slightly ahead of wall time; a positive value after a pause is
  the pause itself.

Test hooks (all in `RtcClient::Config`, applied before `open_media`/`open_window`):
`pace_source` (pacing off = queue stress), `pause_after_frame` + `pause_ms` (clock pause self-test),
`packet_queue_capacity` / `frame_queue_capacity`, `display_frame_limit`, `screenshot_path`, `verify_textures`.

Acceptance evidence: see `plan/task_plan.md` "Phase 2 verification evidence" and `plan/notes.md`.

## 9. Phase 3 implementation detail (implemented)

Files:
```
include/network/rtp_packet.hpp / src/network/rtp_packet.cpp
include/network/udp_receiver.hpp / src/network/udp_receiver.cpp
include/network/h264_depacketizer.hpp / src/network/h264_depacketizer.cpp
include/network/jitter_buffer.hpp / src/network/jitter_buffer.cpp
include/app/rtc_client.hpp (rtp config + counters) / src/app/rtc_client.cpp (open_rtp)
src/app/rtc_client_loops.cpp     source_loop / rtp_loop / decoder_loop
tools/rtp_sender.cpp             in-repo H.264 RTP test sender
tools/probe_media.cpp            codec/extradata probe used to select the test path
```
`rtc_network` is a static library (no FFmpeg, no GL); `rtc_video_engine` and `rtp_sender` link it.

Thread topology (Phase 3):

| Thread | Function | Input | Output | Stopping condition |
|---|---|---|---|---|
| Network (`std::jthread`) | `RtcClient::rtp_loop` | UDP datagrams | PacketQueue | stop token, PacketQueue closed, or socket error |
| Decoder (`std::jthread`) | `RtcClient::decoder_loop` | PacketQueue (blocking pop) | FrameQueue (drop-oldest) | stop token or closed+empty PacketQueue |
| Render (main) | `RtcClient::run` | FrameQueue (`try_pop`) | GL / window | ESC, WM_CLOSE, display limit, closed+empty FrameQueue |

Call chain in `rtp_loop`:
```
rtp_receiver_->receive(&datagram, &received_size, first ? 5 ms : 0, &error)  // select + recvfrom
parse_rtp(datagram.data(), received_size, ...) -> RtpHeader
latch SSRC/payload type; drop mismatches as foreign
jitter.push(header, payload, payload_size, now_us)  // wrap-safe extended sequence + playout delay
jitter.pop_due(now_us, &buffered) -> BufferedPacket
depacketizer.push(buffered.header, payload, ...) -> H264AccessUnit (Annex B, complete only)
EncodedPacket{ bytes, rtp_timestamp, keyframe } -> PacketQueue::try_push_for(5 ms) x8
```

Key interfaces:
- `UdpReceiver::open(port, error)`, `receive(vector<uint8_t>* buffer, size_t* received_size,
  int timeout_ms, string* error)` (0 = poll); the buffer is grown once to 64 KiB and reused.
- `parse_rtp(const uint8_t*, size_t, RtpHeader*, string*)`; validates version 2, CSRC/extension/padding
  bounds and payload size.
- `JitterBuffer(capacity, delay_us)`, `push(...)`, `pop_due(...)`, `pop_now(...)`, `stats()`.
- `H264Depacketizer::push(...)`, `waiting_for_keyframe()`, `stats()`, `reset()`.
- `RtcClient::open_rtp(port, error)` (binds before the window exists), `rtp_mode()`,
  `Config::{rtp_port, jitter_capacity, jitter_delay_ms, idle_exit_ms}`;
  CLI `--rtp=PORT`, `--jitter-capacity=N`, `--jitter-delay-ms=N`, `--idle-exit-ms=N`.

Ownership:
- The `UdpReceiver` is created and bound in `open_rtp()` on the main thread before the window; after
  `run()` starts it is used only by the network thread. `error_string()` is mutex-guarded because both
  worker threads can record a failure.
- UDP buffer, jitter map, depacketizer buffers and RTP headers live only on the network thread.
- Only `EncodedPacket` (self-contained Annex B bytes + metadata) crosses into PacketQueue; it is moved,
  never copied by the decoder path. `AVCodecContext` and `AVFrame` ownership is unchanged from Phase 2.
- The network thread must not decode, touch GL, or block indefinitely: queue pressure is handled with
  a bounded retry and an AU drop (`queue_drops`), never by evicting older AUs.

Recovery policy as implemented:
1. The depacketizer starts in resync mode. A mid-stream joiner cannot safely decode P-frames without
   SPS/PPS, so only AUs containing an IDR are released. AUs that contain only parameter sets (SPS/PPS,
   no slice) are released to prime the decoder, but resync continues until an IDR arrives.
2. A sequence gap while an AU or FU-A fragment is in progress marks the AU corrupt, discards it and
   sets resync mode. A gap at an AU boundary marks the *next* AU for discard at its marker (its head
   may have been the lost packet); the AU after it is accepted normally.
3. After a loss, every AU containing a slice is dropped until an IDR AU is seen whose SPS and PPS are
   both known to have been forwarded (`sps_delivered_`/`pps_delivered_`). `keyframe_waits` counts
   loss→resync transitions.
4. No RTCP PLI/FIR in Phase 4; the hook is reserved for Phase 5.

Observability: final `[rtp]` line reports `received`, `delivered`, `lost`, `duplicates`, `reordered`,
`aus`, `dropped_aus`, `malformed (rtp_parse / depacketizer)`, `keyframe_waits`, `queue_drops`,
`overflow_dropped`, `foreign`. In the loss test these are self-consistent: received=sent=12069,
lost=injected drops=24, aus+dropped_aus=340=sender frames.

Test sender: `tools/rtp_sender` demuxes an AVCC MP4, rebuilds Annex B NALs, prepends SPS/PPS to IDRs,
packetizes with Single NAL/STAP-A/FU-A, paces on 90 kHz timestamps and injects faults
(`--drop-every`, `--dup-every`, `--reorder-every`, `--seq-start`, `--unpaced`, `--mtu`), and can stop
sending for a while (`--pause-at-frame`, `--pause-ms`).
For machines with ffmpeg.exe, the documented equivalent is:
`ffmpeg -re -i test.mp4 -an -c:v copy -f rtp rtp://127.0.0.1:5004` (FFmpeg's RTP H.264 muxer sends
SPS/PPS in-band; this machine has no ffmpeg.exe, so that path is documented but not executed here).

Acceptance evidence: `plan/task_plan.md` "Phase 3 verification evidence" (normal 200-frame playback,
wrap/dup/reorder, injected loss with exact counters, mid-stream join, WM_CLOSE, screenshot).

## 10. Phase 4 implementation detail (implemented)

Files changed for Phase 4:
```
include/network/udp_receiver.hpp / src/network/udp_receiver.cpp       receive signature, buffer reuse, exclusive bind
include/network/h264_depacketizer.hpp / src/network/h264_depacketizer.cpp  SPS/PPS gate, boundary-gap discard, caps
include/network/jitter_buffer.hpp / src/network/jitter_buffer.cpp     ordered overflow deque, immediate delivery
include/app/rtc_client.hpp / src/app/rtc_client.cpp                   metrics, stale-frame policy, error/exit codes, bind
src/app/rtc_client_loops.cpp                                         source/rtp/decoder worker loops (split in Phase 4)
src/main.cpp                                                         --idle-exit-ms, Phase 4 banner
tools/rtp_sender.cpp                                                 --pause-at-frame/--pause-ms
```

Render scheduling and staleness (main thread):
- Frames are presented at `clock_.due_wall_us(pts)`. Lateness >50 ms is counted, with the max kept.
- A PTS jump >250 ms re-anchors the media→wall mapping (`render_reanchors`).
- If a frame is >250 ms late, the renderer jumps to the newest queued frame (if any) and re-anchors
  (`render_late_resyncs`). Between 150 ms and 250 ms it only replaces the pending frame with the newest
  queued one; the clock is unchanged. Skipped frames are counted as `render_stale_skipped`.
- If the FrameQueue is empty, the previous frame stays on screen; the loop waits on GLFW events.

Bounded queues and high-water marks:
- PacketQueue 24, FrameQueue 3, jitter 64 + overflow 64. Producers track `packet_queue_max` /
  `frame_queue_max`; under `--unpaced` with capacities 8/2 both maxima were exactly 8/2.
- FrameQueue keeps `drop-oldest`; the renderer's stale-frame jump is a separate, presentation-side policy
  (it also counts queue evictions it bypasses).

Jitter overflow policy:
- When the map exceeds capacity, its oldest packet moves into a bounded, sequence-ordered overflow deque.
- Overflow packets are delivered immediately once they have the lowest sequence rather than waiting for
  their 30 ms deadline. Waiting refilled the deque under backpressure and turned recoverable late packets
  into drops (observed as lost=1001 in a test run); the deque itself is the latency bound.

Decode/render measurements:
- Decoder: per-second `[decode] fps=... avg=... ms`; per-run `decode_samples`, `avg_decode`, and
  `dropped_aus`. Timing covers `avcodec_send_packet` + `avcodec_receive_frame` only, so frame-threaded
  decoding may overlap work off the measured thread.
- Render: per-second `[render] fps=... displayed=... queue=...`; per-run `video_fps`, `startup`,
  `playback_drift`, `render_reanchors`, `render_late_resyncs`, `render_stale_skipped`,
  `render_late_frames`, `render_late_max`.
- There is no shared sender clock, so these are media-timeline/process measurements, not end-to-end latency.

Lifecycle and failure policy:
- `open_rtp()` binds the socket before `open_window()`; Windows uses `SO_EXCLUSIVEADDRUSE` so a second
  client fails the bind (WSA 10048) instead of silently sharing the port.
- `receive()` grows the 64 KiB datagram buffer once; `received_size` carries the valid length (the old
  shrink/resize zero-filled the buffer every packet).
- `run()` returns 0 on normal close, 2 on worker error or zero displayed frames; `main` returns 1 on
  open/bind failure (and `run()` returns 1 if called before open). Worker errors are stored under
  `error_mutex_` and printed in the summary.
- Decoder drops `EAGAIN`/`INVALIDDATA` packets and continues; a fatal error stops the thread (exit 2).
- RTP stream identity (SSRC + payload type) is latched; foreign packets are counted and ignored. RTP parse
  failures and depacketizer failures are counted separately, and the first three parse failures log size/error.

Copy policy:
- Only required copies remain (jitter payload copy, Annex B assembly, AVPacket ownership). Decoded frames
  are moved with `av_frame_move_ref`; the renderer uploads tightly packed planes directly.

Acceptance evidence: `plan/task_plan.md` "Phase 4 verification evidence" (normal, wrap/dup/reorder,
pause/resume, loss, burst caps, abnormal sender exit, bind conflict; exit codes 0/1/2).
