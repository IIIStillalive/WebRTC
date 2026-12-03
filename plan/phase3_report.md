# Phase 3 Report — UDP/RTP H.264 Receive

Date: 2026-11-13
Status: complete and verified on `G:\WebRTC\build-ninja` (MSVC 14.52, Ninja, zero warnings).

## 1. Completed modules and functions

| Module | Responsibility | Key behavior |
|---|---|---|
| `network/udp_receiver` | Own a bound UDP socket | `select`-based receive (5 ms first wait, zero-timeval polls); `SO_REUSEADDR`; `SO_RCVBUF` = 4 MiB; RAII close |
| `network/rtp_packet` | RFC 3550 fixed header parse | version/CSRC/extension/padding bounds; exposes PT, marker, sequence, timestamp, SSRC, header/payload sizes |
| `network/jitter_buffer` | Bounded reordering | 16-bit→64-bit wrap-safe sequence, 30 ms playout delay, duplicate suppression, reordered/lost/overflow counters, bounded overflow deque |
| `network/h264_depacketizer` | RFC 6184 AU assembly | Single NAL, STAP-A, FU-A; marker-terminated Annex B AU; in-AU gaps discard the AU and enter IDR resync; initial resync for mid-stream join; parameter-set-only AUs prime the decoder |
| `app/rtc_client` (RTP path) | Wire the network thread | `open_rtp`, `rtp_loop`, playback-clock anchor, bounded PacketQueue push, final RTP statistics |
| `tools/rtp_sender` | Test sender | AVCC→Annex B, SPS/PPS before IDRs, Single NAL/STAP-A/FU-A, 90 kHz timestamps, real-time pacing, fault injection |
| `tools/probe_media` | Test-asset probe | reports codec, size, extradata, time base, duration |

No FFmpeg or GL dependency was added to `rtc_network`; the static library is ready for Phase 5 unit tests.

## 2. Code structure

```
include/network/rtp_packet.hpp        src/network/rtp_packet.cpp
include/network/udp_receiver.hpp      src/network/udp_receiver.cpp
include/network/h264_depacketizer.hpp src/network/h264_depacketizer.cpp
include/network/jitter_buffer.hpp     src/network/jitter_buffer.cpp
include/app/rtc_client.hpp             src/app/rtc_client.cpp   (open_rtp, rtp_loop)
src/main.cpp                          --rtp= / --jitter-capacity= / --jitter-delay-ms=
tools/rtp_sender.cpp                  rtp_sender target
tools/probe_media.cpp                 probe_media target
CMakeLists.txt                        rtc_network static library + targets
```

Thread topology in RTP mode:

| Thread | Entry point | Input | Output | Stop condition |
|---|---|---|---|---|
| Network (`std::jthread`) | `RtcClient::rtp_loop` | UDP datagrams | PacketQueue | stop token, queue closed, socket error |
| Decoder (`std::jthread`) | `RtcClient::decoder_loop` | PacketQueue | FrameQueue | stop token or closed+empty queue |
| Render (main) | `RtcClient::run` | FrameQueue | GLFW/GL | ESC, WM_CLOSE, frame limit, closed+empty queue |

## 3. Key interfaces and call relationships

```
rtp_loop:
  UdpReceiver::receive(&datagram, first ? 5 : 0, &error)
  parse_rtp(data, size, &header, &error)
  JitterBuffer::push(header, payload, payload_size, now_us)
  JitterBuffer::pop_due(now_us, &buffered)
  H264Depacketizer::push(buffered.header, payload, size, &au)  // Annex B, complete only
  PacketQueue::try_push_for(std::move(encoded), 5 ms) x8      // else queue_drops++
```

Public entry points:

- `bool UdpReceiver::open(int port, std::string* error)`
- `bool parse_rtp(const uint8_t*, size_t, RtpHeader*, std::string*)`
- `bool JitterBuffer::push(...)`, `bool pop_due(int64_t now_us, BufferedPacket*)`
- `bool H264Depacketizer::push(...)`, `bool waiting_for_keyframe()`, `stats()`
- `bool RtcClient::open_rtp(int port, std::string* error)`, `bool rtp_mode()`

CLI: `rtc_video_engine.exe <video> <shader_dir> [frame_limit] [screenshot.ppm] --rtp=PORT
[--jitter-capacity=N] [--jitter-delay-ms=N]`.

## 4. Build and run

```bat
call G:\VS\Common7\Tools\VsDevCmd.bat -arch=amd64 -host_arch=amd64
cmake --build G:\WebRTC\build-ninja

cd G:\WebRTC\build-ninja
:: terminal 1
rtc_video_engine.exe test.mp4 shaders 200 --rtp=5004
:: terminal 2
rtp_sender.exe test.mp4 127.0.0.1 5004
```

Fault injection: `--drop-every=500`, `--dup-every=99`, `--reorder-every=50`, `--seq-start=65530`,
`--unpaced`, `--mtu=1200`. External FFmpeg equivalent (documented, not executed here because this
machine has no ffmpeg.exe): `ffmpeg -re -i test.mp4 -an -c:v copy -f rtp rtp://127.0.0.1:5004`.

## 5. Test results

All runs use the current build; client statistics below are the final `[rtp]`/`[stats]` output.

| Run | Command (client / sender) | Result |
|---|---|---|
| Normal, 200 frames | `... shaders 200 --rtp=5004` / no flags | sender sent 12093; client received=7454 delivered=7427 lost=0 dup=0 reordered=0 aus=213 dropped_aus=0 malformed=0 queue_drops=0; decoded=205 displayed=200; drift −0.063 s; startup 0.245 s; exit 0 |
| Wrap + duplicate + reorder, 150 frames | `--seq-start=65530 --dup-every=99 --reorder-every=50` | sender sent 12213 (120 dup, 241 reordered); client received=5585 delivered=5514 lost=0 duplicates=54 reordered=110 aus=162 dropped_aus=0 malformed=0; displayed=150; drift −0.078 s; exit 0 |
| Loss, WM_CLOSE | `--drop-every=500` | sender sent 12069, dropped 24; client received=12069 delivered=12069 lost=24 aus=99 dropped_aus=241 malformed=0 keyframe_waits=9; 9 loss→IDR resync pairs; displayed=90; drift −0.051 s; exit 0 |
| Mid-stream join, 100 frames | sender started 1.2 s before client | `IDR received at seq 1661; resuming`; aus=113 dropped_aus=2 malformed=0; no decoder stderr; displayed=100; exit 0 |
| WM_CLOSE during live receive | close posted after 2 s | displayed=63; all worker threads joined; exit 0; 415 ms from post to exit |
| Screenshot | `rtp_phase3b.ppm` → `plan/phase3_rtp.png` | 1280x720 decoded game frame; texture verification passed |

Counter identities: loss run `received == sent` (12069), `lost == injected drops` (24),
`aus + dropped_aus == sender frames` (99 + 241 = 340). Normal run has zero loss/dup/reorder.

## 6. Bugs found and fixed during the phase

1. Windows default UDP receive buffer overflowed on 1080p bursts (71 lost packets) → `SO_RCVBUF` 4 MiB.
2. `recvfrom` without `select` at timeout 0 blocked forever, so WM_CLOSE/join hung → always poll via
   zero-timeval `select`.
3. Sender reorder injection emitted packets in order → fixed the pending/current swap; duplicates
   tested with `--dup-every=99`.
4. Post-loss FU-A continuations counted as malformed (733) → skipped while the AU is already corrupt;
   loss run now reports malformed=0.
5. Mid-stream join decoded P-frames without SPS/PPS and killed the decoder → depacketizer starts in
   resync mode and only releases an IDR (or parameter-set-only AUs); verified recovery at the next IDR.

## 7. Not implemented (deferred)

- RTCP PLI/FIR and RTCP Sender Reports; no SDP parsing; no true end-to-end latency basis.
- Per-packet decoder error recovery: one `avcodec_send_packet` failure stops the decoder thread.
- Unit tests (Phase 5): RTP parser, depacketizer, jitter buffer, thread shutdown.
- Phase 4 latency instrumentation, render-side stale-frame selection, sender stop/restart tests.
- Audio, NAT traversal, WebRTC interoperability (out of the prototype scope).

## 8. Next phase tasks

Phase 4 (low latency and robustness): render-side stale frame handling, per-second receive/decode/render
metrics, decode-time instrumentation, sender stop/restart and abnormal-exit tests, WM_CLOSE under full
queues, and a bounded per-packet decoder error recovery policy.

## 9. Files

Changed/created for Phase 3:
`include/network/*.hpp`, `src/network/*.cpp`, `tools/rtp_sender.cpp`, `tools/probe_media.cpp`,
`include/app/rtc_client.hpp`, `src/app/rtc_client.cpp`, `src/main.cpp`, `CMakeLists.txt`,
`README.md`, `plan/task_plan.md`, `plan/notes.md`, `plan/architecture.md`, `plan/phase3_rtp.png`.

Untouched: `include/common/*`, `src/codec/*` (except no changes needed), `src/renderer/*`,
`shaders/*`, `assets/test.mp4`, Phase 1/2 helper tools (`dump_first_frame`, `make_reschange_media`).
