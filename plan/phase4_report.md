# Phase 4 Report — Low-Latency Tuning and Robustness

Date: 2026-11-13
Status: complete and verified on `G:\WebRTC\build-ninja` (MSVC 14.52, Ninja, zero warnings).

## 1. Completed modules and functions

| Area | Change | Verification |
|---|---|---|
| Queue bounds | PacketQueue 24, FrameQueue 3, jitter 64+64, AU 8 MiB, fragment 4 MiB; high-water marks reported | unpaced burst with capacities 8/2 hit `packet_queue_max=8`, `frame_queue_max=2` exactly |
| Stale-frame dropping | renderer jumps to the newest queued frame when >150 ms behind; >250 ms (or a PTS jump) re-anchors the clock and counts a late resync | loss run skipped 8 stale frames / 8 re-anchors; pause run re-anchored at +1.952 s; abnormal run skipped 5 |
| Decode/render timing | per-second decode FPS + avg ms, per-second render FPS, per-run totals, startup, drift, video FPS, lateness max | normal run avg decode 0.16–0.17 ms, 35.02 FPS; all runs print reproducible tables |
| Memory copies | `UdpReceiver` grows the 64 KiB datagram buffer once and returns the valid size; removed per-packet zero-fill | code path used by every RTP run; remaining copies are ownership-required |
| Sender disruption | sender `--pause-at-frame` / `--pause-ms`; abnormal kill test; client `--idle-exit-ms` | 2 s pause: displayed 332, 2 late resyncs, exit 0; killed sender: client responsive, close exits 0 |
| Graceful shutdown | bind before window; WM_CLOSE joins network + decoder; exit codes 0/1/2; socket errors recorded as worker failures | close exits 0; second bind exits 1; worker failure/zero frames exit 2 |
| Decoder recovery | `DecodeStatus::{Ok,Dropped,Fatal}`; EAGAIN/INVALIDDATA drop and continue, fatal stops the thread | exercised by loss runs; `decoder_dropped_packets` exposed |
| Network hardening | SSRC/PT latch (`foreign`), split malformed counters, first-three malformed logs, Windows `SO_EXCLUSIVEADDRUSE` | normal runs foreign=0, malformed=0; bind conflict reports WSA 10048 |
| Depacketizer recovery | IDR resync requires SPS+PPS known; boundary gap discards the next AU; STAP-A/FU-A inner-type checks; buffer caps | loss and wrap runs: malformed=0, dropped AUs exactly reconcile |

## 2. Code structure

```
include/network/udp_receiver.hpp        src/network/udp_receiver.cpp
include/network/h264_depacketizer.hpp   src/network/h264_depacketizer.cpp
include/network/jitter_buffer.hpp       src/network/jitter_buffer.cpp
include/app/rtc_client.hpp              src/app/rtc_client.cpp
src/app/rtc_client_loops.cpp            source_loop / rtp_loop / decoder_loop (split, 378 lines)
src/main.cpp                            --idle-exit-ms, Phase 4 banner
tools/rtp_sender.cpp                    --pause-at-frame, --pause-ms
README.md, plan/task_plan.md, plan/notes.md, plan/architecture.md
```

Thread topology is unchanged from Phase 3:

| Thread | Entry point | Input | Output | Stop condition |
|---|---|---|---|---|
| Network (`std::jthread`) | `RtcClient::rtp_loop` | UDP datagrams | PacketQueue | stop token, queue closed, socket error |
| Decoder (`std::jthread`) | `RtcClient::decoder_loop` | PacketQueue | FrameQueue | stop token or closed+empty queue |
| Render (main) | `RtcClient::run` | FrameQueue | GLFW/GL | ESC, WM_CLOSE, frame limit, idle exit |

## 3. Key interfaces and call relationships

Network receive:
```
rtp_receiver_->receive(&datagram, &received_size, i == 0 ? 5 : 0, &error)
parse_rtp(datagram.data(), received_size, &header, &parse_error)
if (!stream_latched) latch SSRC + payload type; else drop mismatches (foreign)
jitter.push(header, payload, payload_size, now_us)
jitter.pop_due(now_us, &buffered)
depacketizer.push(buffered.header, payload, payload_size, &au)
PacketQueue::try_push_for(std::move(encoded), 5 ms) x8, else queue_drops++
```

Render presentation:
```
due = clock_.due_wall_us(pending.pts_us())
if (now - due > 250 ms) -> pop_latest + reanchor (render_late_resyncs)
else if (now - due > 150 ms) -> pop_latest, keep clock (render_stale_skipped)
late tracking: >50 ms counted; max lateness kept
```

Public entry points:
- `ReceiveResult UdpReceiver::receive(vector<uint8_t>* buffer, size_t* received_size,
  int timeout_ms, string* error)` — buffer capacity is 64 KiB after the first call; 0 = poll.
- `bool H264Depacketizer::push(...)`; `waiting_for_keyframe()`; `stats()`; `reset()`.
- `bool JitterBuffer::pop_due(int64_t, BufferedPacket*)`; `pop_now(...)`; `stats()`.
- `bool RtcClient::open_rtp(int, string*)`; `int RtcClient::run()`.
- CLI client: `--rtp=P`, `--jitter-capacity=N`, `--jitter-delay-ms=N`, `--idle-exit-ms=N`,
  `--packet-capacity=N`, `--frame-capacity=N`.
- CLI sender: `--mtu=N`, `--seq-start=N`, `--drop-every=N`, `--dup-every=N`, `--reorder-every=N`,
  `--unpaced`, `--pause-at-frame=N`, `--pause-ms=N`.

Ownership:
- `rtp_receiver_` is bound in `open_rtp()` on the main thread, then used only by the network thread.
- `set_error()` / `error_string()` are mutex-guarded; both workers can record a failure.
- All jitter/depacketizer buffers stay on the network thread; only `EncodedPacket` crosses to the decoder.
- `AVCodecContext`/`AVFrame` ownership is unchanged: refs are moved into `VideoFrame`, never shared.

## 4. Build and run

```bat
call G:\VS\VC\Auxiliary\Build\vcvars64.bat
cmake --build G:\WebRTC\build-ninja

cd G:\WebRTC\build-ninja
:: terminal 1
rtc_video_engine.exe test.mp4 shaders 200 --rtp=5004
:: terminal 2
rtp_sender.exe test.mp4 127.0.0.1 5004
```

Pause test:
```bat
rtc_video_engine.exe test.mp4 shaders --rtp=5004
rtp_sender.exe test.mp4 127.0.0.1 5004 --pause-at-frame=100 --pause-ms=2000
```
Burst/caps test:
```bat
rtc_video_engine.exe test.mp4 shaders --rtp=5004 --unpaced --packet-capacity=8 --frame-capacity=2 --idle-exit-ms=1500
rtp_sender.exe test.mp4 127.0.0.1 5004 --unpaced
```
Loss/wrap tests: add `--drop-every=500` or `--seq-start=65530 --dup-every=100 --reorder-every=50`.
Exit codes: 0 normal, 1 open/bind failure, 2 worker error or zero frames displayed.

## 5. Test results

All runs use the current build; client numbers are the final `[rtp]`/`[stats]` lines.

| Run | Setup | Result |
|---|---|---|
| A normal 200 frames | no fault flags | sender sent 12093; received=7403 delivered=7376 lost=0 dup=0 reordered=0 aus=211 dropped_aus=0 malformed=0 (rtp_parse=0 depacketizer=0) keyframe_waits=0 queue_drops=1 overflow=0 foreign=0; decoded=202 displayed=200; queue max 2/2; avg decode 0.16 ms; video_fps 35.02; drift +0.095 s; exit 0 |
| B wrap+dup+reorder | sender `--seq-start=65530 --dup-every=100 --reorder-every=50`; client `--idle-exit-ms=1500` | sender sent 12213 (120 dup, 241 reordered); received=12213 delivered=12093 lost=0 duplicates=120 reordered=241 aus=340 dropped_aus=0 malformed=0; displayed=332; queue max 3/3; avg decode 0.17 ms; video_fps 35.02; exit 0 |
| C pause/resume | sender `--pause-at-frame=100 --pause-ms=2000`; client `--idle-exit-ms=3000` | received=12093 delivered=12093 aus=340 dropped_aus=0; displayed=332; render_late_resyncs=2 render_late_max=1.952 s; playback_drift +2.078 s (expected); exit 0 |
| D loss | sender `--drop-every=500`; client `--idle-exit-ms=2000` | sender sent 12069, dropped 24; received=12069 lost=24 aus=99 dropped_aus=241 malformed=0 keyframe_waits=9; displayed=81; render_stale_skipped=8 re-anchors=8; exit 0 |
| E burst caps | client 8/2 capacities, `--idle-exit-ms=1500`; sender `--unpaced` | received=6940 lost=4782 (OS overflow); packet_queue_max=8 frame_queue_max=2 exactly; dropped_aus=61 keyframe_waits=3; displayed=9; exit 0 |
| F abnormal sender exit | kill sender mid-stream, then WM_CLOSE | client stayed responsive; received=4773 delivered=4773 lost=0 aus=139; displayed=121; workers joined; exit 0 |
| G bind conflict | second client on port 5004 | `bind failed (WSA error 10048)`; exit 1; first client unaffected |

Counter identities: B `received == sent` (12213) and `delivered + duplicates == received`; D
`lost == sender dropped` (24), `aus + dropped_aus == 340`; E maxima equal configured capacities.

## 6. Bugs found and fixed during the phase

1. Overflow deque deadline experiment regressed loss handling (`lost=1001`): overflow entries waited
   30 ms and were then counted lost. Fixed by delivering overflow entries immediately once lowest.
2. `UdpReceiver` zero-filled 64 KiB per datagram via shrink/resize; now grown once, size returned separately.
3. Windows `SO_REUSEADDR` allowed two clients to bind silently; replaced with `SO_EXCLUSIVEADDRUSE`
   (`bind failed (WSA error 10048)`).
4. Review: IDR resync could clear without SPS/PPS forwarded → persistent `sps_delivered_`/`pps_delivered_`.
5. Review: a boundary sequence gap emitted the following AU as complete → `gap_before_au_` discards it.
6. Review: worker failure could exit 0; bind happened after window creation → exit code 2 and bind in
   `open_rtp()`.
7. Review: no SSRC/PT validation → latch + `foreign` counter.
8. Review: unbounded AU/fragment buffers and unvalidated inner NAL types → 8/4 MiB caps and type checks.
9. Review: unordered overflow deque and invisible drops → sorted insertion + `overflow_dropped` reporting.
10. Review: `decode_error_` data race → mutex-guarded setter/getter.
11. Test flake: one wrap run closed before the sender started (displayed=0, exit 2). Not a pipeline defect;
    rerun with the sender first produced displayed=332, exit 0. Zero-frame runs now return 2 deliberately.

## 7. Not implemented (deferred)

- RTCP PLI/FIR and Sender Reports; no SDP; no true end-to-end latency basis (documented, not fabricated).
- Audio, synchronization, NAT traversal, WebRTC interoperability.
- Unit tests and extension interfaces (Phase 5).
- Decoder-error path does not request an IDR; it only drops the packet and continues.
- `avg_decode` is decoder-thread wall time around send/receive; FFmpeg frame threading can overlap the
  actual work on worker threads, so it is not a CPU-time or full-frame-cost measurement.
- Color metadata is still configured as BT.709 rather than parsed from the stream.
- A sender restart is not handled: a changed SSRC/PT is rejected as foreign, and a reset sequence with
  the same SSRC is treated as an ancient duplicate. A pause with a continuous sequence resumes correctly.
- No restart/epoch detection (new SSRC, sequence reset, sender clock change).
- RTP shutdown does not flush the decoder: trailing frames still inside FFmpeg are not displayed
  (the pause run displayed 332 of 340 sender frames even though all 340 AUs were delivered).

## 8. Next phase tasks

Phase 5 (stability and extension):
1. Unit tests: RTP reorder/loss/duplicate/wrap, incomplete FU-A, STAP-A validation, AU-boundary gap,
   jitter overflow, queue close/shutdown.
2. Thread-shutdown tests with blocked producers/consumers.
3. Extension hooks: keyframe-request callback (RTCP PLI/FIR), audio track placeholder, sender-clock hook
   for true end-to-end latency, hardware decoder factory.
