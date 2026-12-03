# rtc_video_engine — C++ RTC video client prototype

Phase-by-phase implementation of a real-time video client:

```
UDP socket -> RTP parser -> jitter buffer -> H.264 depacketizer -> PacketQueue
           -> FFmpeg decoder -> FrameQueue -> OpenGL renderer (GLFW)
```

**Current state: Phase 5** — H.264 RTP over UDP through three threads:

```
UDP socket -> RTP parser -> jitter buffer (bounded 64+64) -> H.264 depacketizer
          -> PacketQueue (bounded 24) -> VideoDecoder -> FrameQueue (bounded 3, drop-oldest)
          -> render loop on the main thread (stale frames skipped)
```

Frame data goes to the GPU as three `GL_R8` textures and is converted to RGB in a GLSL
fragment shader (BT.709 limited range, matrix/offset/range configurable) on a letterboxed
quad in an OpenGL 3.3 Core window. The network thread handles RFC 3550 parsing, RFC 6184
depacketization (Single NAL/STAP-A/FU-A), wrap-safe reordering, duplicate suppression and
bounded loss recovery (wait for the next IDR). Queues report high-water marks, the render
loop drops stale decoded frames under backlog, and per-second lines report receive rate,
decode time/FPS and render FPS. The same pipeline still plays local files.

Phase 4 measurements against the in-repo sender: a normal 200-frame run displayed 200 frames
with zero loss/duplicates/reordering, 0.16 ms average decode time and 35.02 video FPS; a
wrap+duplicate+reorder run (sequence start 65530) consumed all 12213 packets with zero
loss; a 2 s sender pause produced two renderer late-resyncs and no crash; a killed sender
left the window responsive and WM_CLOSE still joined all threads and exited 0; an unpaced
burst hit the exact queue caps (PacketQueue 8/8, FrameQueue 2/2) without deadlock. Exit
code 2 is returned when a worker fails or no frame is ever displayed.

## Requirements

- Windows 10/11 + Visual Studio 2022/2026 C++ toolchain (verified with MSVC 14.52 at `G:\VS`)
- CMake >= 3.20, Ninja
- vcpkg manifest dependencies (`vcpkg.json`): glfw3, glad, ffmpeg (avcodec/avformat/swscale)

## Build

```bat
call G:\VS\Common7\Tools\VsDevCmd.bat -arch=amd64
cmake -S G:\WebRTC -B G:\WebRTC\build-ninja -G Ninja -DCMAKE_BUILD_TYPE=Debug ^
      -DCMAKE_TOOLCHAIN_FILE=G:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
      -DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed
cmake --build G:\WebRTC\build-ninja
```

Helper scripts: `temp/configure.bat` and `temp/build.bat` (paths assume `G:\WebRTC` and `G:\VS`).

`build-ninja/` is used instead of `build/` because the Visual Studio IDE owns and reconfigures
`build/` with its own generator. `VCPKG_INSTALLED_DIR` reuses the packages already installed
there. The executable is `G:\WebRTC\build-ninja\rtc_video_engine.exe`.

## Run

```bat
cd G:\WebRTC\build-ninja
rtc_video_engine.exe                                   :: test.mp4, interactive (ESC or close to quit)
rtc_video_engine.exe test.mp4 shaders 120              :: display 120 frames, then exit
rtc_video_engine.exe test.mp4 shaders 120 shot.ppm     :: also dump the framebuffer as PPM
```

Arguments: `<video> <shader_dir> [frame_limit] [screenshot.ppm]`, then optional flags:

| Flag | Purpose |
|---|---|
| `--rtp=PORT` | receive H.264 over RTP on this UDP port instead of reading the file |
| `--jitter-capacity=N` | jitter buffer capacity in packets (default 64) |
| `--jitter-delay-ms=N` | jitter buffer playout delay in ms (default 30) |
| `--unpaced` | push file packets without the media clock (queue-full / backpressure test) |
| `--packet-capacity=N` | PacketQueue capacity (default 24) |
| `--frame-capacity=N` | FrameQueue capacity (default 3) |
| `--pause-after=N` | pause the clock when displayed frame N is reached (pause self-test) |
| `--pause-ms=N` | pause duration in milliseconds |
| `--idle-exit-ms=N` | RTP diagnostics: after the first displayed frame, stop when N ms pass without a datagram (0 = disabled) |

Exit codes: `0` normal shutdown, `1` open/bind failure (including the port already being bound by
another process), `2` a worker failed or the run displayed no frame. In RTP mode the UDP port is
bound before the window is created, so a bind conflict fails fast instead of opening a window that
can never receive video.

RTP mode ignores `<video>` for input (the argument is still positional; `test.mp4` is fine) and
expects in-band SPS/PPS; start the client before the sender so the first IDR is not missed.

```bat
:: terminal 1
rtc_video_engine.exe test.mp4 shaders 200 --rtp=5004
:: terminal 2 (in-repo sender: H.264 MP4 -> RTP, paced)
rtp_sender.exe test.mp4 127.0.0.1 5004
```

Sender fault injection (all optional): `--mtu=N` (default 1200), `--seq-start=N` (e.g. 65530
for wrap), `--drop-every=N`, `--dup-every=N`, `--reorder-every=N`, `--unpaced`,
`--pause-at-frame=N --pause-ms=N` (stop sending for N ms when media frame N is reached;
pair the client with `--idle-exit-ms` only when you want an automatic stop).

On a machine with `ffmpeg.exe`, the equivalent external sender is:

```bat
ffmpeg -re -i test.mp4 -an -c:v copy -f rtp rtp://127.0.0.1:5004
```

This environment has no `ffmpeg.exe`, so the in-repo sender is the executed path. The client
does not parse SDP; it reads bare RTP from the bound port. FFmpeg's RTP H.264 muxer sends
SPS/PPS in-band, which the decoder needs because no extradata is configured.

`shaders/` and `test.mp4` are copied next to the executable at build time.

Verification helpers:

```bat
probe_media.exe test.mp4                    :: codec, size, extradata, time base, duration
dump_first_frame.exe test.mp4 decoded       :: -> decoded_y/u/v.pgm (decoded planes, no GPU)
make_reschange_media.exe reschange.ts       :: 640x360 -> 1280x720 MPEG-TS clip (no ffmpeg.exe needed)
rtp_sender.exe test.mp4 127.0.0.1 5004      :: H.264 RTP sender (see flags above)
```

Queue stress example (all queues full within a second, no deadlock):

```bat
rtc_video_engine.exe test.mp4 shaders 240 --unpaced --packet-capacity=4 --frame-capacity=2
```

## Layout

```
include/app/       rtc_client.hpp (Config, thread + queue ownership)
include/common/    av_raii.hpp (FFmpeg RAII), video_types.hpp (Yuv420pView, ColorSpaceDesc),
                   bounded_queue.hpp (PacketQueue/FrameQueue), playback_clock.hpp
include/network/   udp_receiver.hpp, rtp_packet.hpp, h264_depacketizer.hpp, jitter_buffer.hpp
include/codec/     video_decoder.hpp (streaming decode loop), static_frame_decoder.hpp (Phase 1 helper)
include/renderer/  gl_renderer.hpp, shader.hpp
src/               main.cpp (CLI) + app/ + network/ + codec/ + renderer/ implementations
shaders/           video.vert, video.frag
tools/             dump_first_frame.cpp, make_reschange_media.cpp, probe_media.cpp, rtp_sender.cpp
tests/             CTest cases for jitter, H.264 depacketization and queue shutdown
plan/              task_plan.md, notes.md, architecture.md, phase reports (design + phase tracking)
assets/            test.mp4
```

## Tests and extension points

```bat
cmake --build G:\WebRTC\build-ninja
ctest --test-dir G:\WebRTC\build-ninja --output-on-failure
```

`BUILD_TESTING` is enabled by default. The tests use synthetic H.264 payloads and
run without a window or live UDP traffic.

- `RtcClient::Config::request_keyframe` receives the media SSRC on the RTP
  worker when an established stream enters IDR recovery. An RTCP implementation
  can use it to send PLI/FIR.
- `decoder_factory` creates a `VideoDecoderBackend` on the decoder worker.
  The default backend is FFmpeg. Custom backends deliver the same owned
  `VideoFrame` representation to the existing rendering pipeline.
- `audio_track` reserves RTP audio metadata. `sender_clock` reserves an
  RTP timestamp-to-sender-time mapping for a future RTCP Sender Report consumer.

The UDP receive buffer is reused, so the jitter buffer copies payload bytes into
owned storage. A fused jitter buffer and depacketizer could avoid that copy by
retaining owned datagrams and passing payload views. H.264 framing still needs
Annex B start codes and FU-A reconstruction. The completed AU is moved across
the packet queue, then copied into FFmpeg's padded packet storage. With compatible
reference-counted, padded storage that decoder-boundary copy could also be avoided.
Decoded frames are moved through the frame queue. Format conversion, OpenGL
texture upload and the fallback scratch copy for unsupported plane strides are
separate from RTP buffering.

## Known limitations

- The built-in client has no RTCP transport or signaling. After loss that
  triggers recovery, it drops slice-bearing AUs until the next usable IDR.
- The depacketizer requires SPS/PPS to have been forwarded before an IDR ends resync; a stream that
  sends an IDR with neither parameter set in-band nor earlier cannot recover. The in-repo sender and
  FFmpeg's RTP muxer both send them in-band.
- On a decode error the decoder drops the packet/frame and continues; only a persistent failure stops
  the thread, and `run()` then returns 2. The error path does not request an IDR yet.
- Playback drift is measured on the media timeline; there is no shared sender clock, so the numbers
  are not a true end-to-end latency measurement. A sender pause shows up as positive drift because
  media timestamps do not advance during it.
- Render timing depends on the compositor: under RDP or when the window is occluded,
  `glfwSwapBuffers` can stall and the reported video FPS drops even though receive/decode are fine.
  The clean local runs used for the numbers above are ~35 FPS.
- No audio, SDP/RTCP, NAT traversal or WebRTC interoperability.
- Color matrix/chroma location are still configured for BT.709 instead of read from stream metadata.
- Negative `linesize` (vertically flipped frames) is not handled; such planes are skipped
  rather than read out of bounds.
- A sender restart is not handled: a changed SSRC or payload type is dropped as foreign, and a reset
  sequence number with the same SSRC is treated as an ancient duplicate by the jitter buffer. A pause
  that keeps the sequence continuous resumes correctly.
- At startup, if the first RTP sequence is already past wrap (for example 0),
  an earlier pre-wrap packet arriving afterward (for example 65535) cannot be
  ordered before it. Forward wrap after a pre-wrap first packet is covered by CTest.
- RTP shutdown does not flush the decoder, so frames still buffered inside FFmpeg at the last packet
  are not displayed (for example 332 of the sender's 340 frames in the pause test).
