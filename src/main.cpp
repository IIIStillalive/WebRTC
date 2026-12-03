// RTC client harness: local playback or RTP reception through the three-thread
// pipeline (source -> PacketQueue -> decoder -> FrameQueue -> renderer).
//
// Usage:
//   rtc_video_engine [video] [shader_dir] [render_frame_limit] [screenshot.ppm]
//
// Optional flags (after the positional arguments):
//   --rtp=PORT                receive H.264 over RTP on this UDP port instead of a file
//   --webrtc=DIR              play browser H.264 using a fresh SDP exchange directory
//   --webrtc-check=DIR        test a browser WebRTC connection and close it
//   --webrtc-timeout-ms=N     total time to negotiate (default 30000)
//   --jitter-capacity=N       jitter buffer capacity in packets (default 64)
//   --jitter-delay-ms=N       jitter buffer playout delay (default 30)
//   --idle-exit-ms=N          RTP diagnostics: after the first frame, exit after N ms without packets (0=off)
//   --rtcp-pli=IP:PORT        send RTCP picture-loss feedback to an explicit IPv4 endpoint
//   --rtcp-sr-port=PORT       receive Sender Reports on a separate UDP socket
//   --measure-latency         log sender-to-display estimates when clocks are synchronized
//   --audio-ssrc=N            enable PCMU/8000 mono RTP on this SSRC
//   --mute-audio              play zero PCM while keeping the audio device active
//   --av-sync=MS              use the audio playback clock and this audio prebuffer
//   --hw-decode=d3d11va      request Windows H.264 hardware decoding
//   --hw-adapter=N           select a DXGI adapter index
//   --unpaced                 push packets without the media clock (queue stress)
//   --pause-after=N           self-test: pause at displayed frame N
//   --pause-ms=N              self-test: pause duration in milliseconds
//   --packet-capacity=N       PacketQueue capacity
//   --frame-capacity=N        FrameQueue capacity

#include "app/rtc_client.hpp"
#include "codec/video_decoder.hpp"
#include "network/rtp_pcmu_track.hpp"
#ifdef RTC_BROWSER_VIDEO
#include "network/webrtc_receiver.hpp"
#endif

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // keep diagnostics visible when piped

    // Positional arguments, then flags.
    std::string video_path = "test.mp4";
    std::string shader_dir = "shaders";
    std::string screenshot_path;
    int frame_limit = 0;
    bool request_d3d11va = false;
    int adapter = -1;
    std::string webrtc_dir;
    [[maybe_unused]] bool webrtc_check = false;
    int webrtc_timeout_ms = 30000;

    rtc::RtcClient::Config config;

    int positional = 0;
    for (int i = 1; i < argc && positional < 4; ++i) {
        if (argv[i][0] == '-' && argv[i][1] == '-') {
            break;  // flags start here
        }
        switch (positional) {
            case 0: video_path = argv[i]; break;
            case 1: shader_dir = argv[i]; break;
            case 2: frame_limit = static_cast<int>(std::strtol(argv[i], nullptr, 10)); break;
            case 3: screenshot_path = argv[i]; break;
            default: break;
        }
        ++positional;
    }

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--unpaced") {
            config.pace_source = false;
        } else if (arg.rfind("--rtp=", 0) == 0) {
            config.rtp_port = std::atoi(arg.c_str() + std::strlen("--rtp="));
        } else if (arg.starts_with("--webrtc=") || arg.starts_with("--webrtc-check=")) {
            if (!webrtc_dir.empty() || arg.back() == '=') {
                std::fprintf(stderr, "[app] specify one WebRTC mode with a fresh directory\n");
                return EXIT_FAILURE;
            }
            webrtc_check = arg.starts_with("--webrtc-check=");
            webrtc_dir = arg.substr(arg.find('=') + 1);
        } else if (arg.starts_with("--webrtc-timeout-ms=")) {
            const auto* end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data() + std::strlen("--webrtc-timeout-ms="),
                                                end, webrtc_timeout_ms);
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                webrtc_timeout_ms < 1 || webrtc_timeout_ms > 300000) {
                std::fprintf(stderr, "[app] --webrtc-timeout-ms requires 1..300000\n");
                return EXIT_FAILURE;
            }
        } else if (arg.rfind("--jitter-capacity=", 0) == 0) {
            config.jitter_capacity =
                static_cast<std::size_t>(std::strtoul(arg.c_str() + std::strlen("--jitter-capacity="),
                                                       nullptr, 10));
        } else if (arg.rfind("--jitter-delay-ms=", 0) == 0) {
            config.jitter_delay_ms =
                std::atoi(arg.c_str() + std::strlen("--jitter-delay-ms="));
        } else if (arg.rfind("--idle-exit-ms=", 0) == 0) {
            config.idle_exit_ms = std::atoi(arg.c_str() + std::strlen("--idle-exit-ms="));
        } else if (arg.rfind("--rtcp-pli=", 0) == 0) {
            const auto endpoint = arg.substr(std::strlen("--rtcp-pli="));
            const auto separator = endpoint.find(':');
            const auto end = endpoint.data() + endpoint.size();
            if (separator == std::string::npos || separator == 0) {
                std::fprintf(stderr, "[app] --rtcp-pli requires IPv4:PORT\n");
                return EXIT_FAILURE;
            }
            const auto parsed = std::from_chars(endpoint.data() + separator + 1, end,
                                                config.rtcp_feedback_port);
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                config.rtcp_feedback_port < 1 || config.rtcp_feedback_port > 65535) {
                std::fprintf(stderr, "[app] invalid RTCP feedback port\n");
                return EXIT_FAILURE;
            }
            config.rtcp_feedback_host = endpoint.substr(0, separator);
        } else if (arg.rfind("--rtcp-sr-port=", 0) == 0) {
            const auto* end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data() + std::strlen("--rtcp-sr-port="),
                                                end, config.rtcp_sr_port);
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                config.rtcp_sr_port < 1 || config.rtcp_sr_port > 65535) {
                std::fprintf(stderr, "[app] invalid RTCP SR port\n");
                return EXIT_FAILURE;
            }
        } else if (arg == "--measure-latency") {
            config.measure_latency = true;
        } else if (arg.rfind("--audio-ssrc=", 0) == 0) {
            std::uint32_t ssrc = 0;
            const auto* end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data() + std::strlen("--audio-ssrc="), end, ssrc);
            if (parsed.ec != std::errc{} || parsed.ptr != end) {
                std::fprintf(stderr, "[app] invalid audio SSRC\n");
                return EXIT_FAILURE;
            }
            config.audio_track = rtc::RtcClient::AudioTrack{
                ssrc, rtc::network::kPcmuPayloadType, rtc::network::kPcmuSampleRate};
        } else if (arg == "--mute-audio") {
            config.mute_audio = true;
        } else if (arg.rfind("--av-sync=", 0) == 0) {
            const auto* end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data() + std::strlen("--av-sync="),
                                                end, config.av_sync_delay_ms);
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                config.av_sync_delay_ms < 1 || config.av_sync_delay_ms > 1500) {
                std::fprintf(stderr, "[app] --av-sync requires 1..1500 ms of audio prebuffer\n");
                return EXIT_FAILURE;
            }
        } else if (arg.rfind("--hw-decode=", 0) == 0) {
            if (arg != "--hw-decode=d3d11va") {
                std::fprintf(stderr, "[app] supported option: --hw-decode=d3d11va\n");
                return EXIT_FAILURE;
            }
            request_d3d11va = true;
        } else if (arg.rfind("--hw-adapter=", 0) == 0) {
            const auto* end = arg.data() + arg.size();
            const auto parsed = std::from_chars(arg.data() + std::strlen("--hw-adapter="), end, adapter);
            if (parsed.ec != std::errc{} || parsed.ptr != end || adapter < 0) {
                std::fprintf(stderr, "[app] invalid DXGI adapter index\n");
                return EXIT_FAILURE;
            }
        } else if (arg.rfind("--pause-after=", 0) == 0) {
            config.pause_after_frame = std::atoi(arg.c_str() + std::strlen("--pause-after="));
        } else if (arg.rfind("--pause-ms=", 0) == 0) {
            config.pause_ms = std::atoi(arg.c_str() + std::strlen("--pause-ms="));
        } else if (arg.rfind("--packet-capacity=", 0) == 0) {
            config.packet_queue_capacity =
                static_cast<std::size_t>(std::strtoul(arg.c_str() + std::strlen("--packet-capacity="),
                                                      nullptr, 10));
        } else if (arg.rfind("--frame-capacity=", 0) == 0) {
            config.frame_queue_capacity =
                static_cast<std::size_t>(std::strtoul(arg.c_str() + std::strlen("--frame-capacity="),
                                                      nullptr, 10));
        }
    }

    config.display_frame_limit = frame_limit;
    config.screenshot_path = screenshot_path;
    if (!webrtc_dir.empty() && config.rtp_port != 0) {
        std::fprintf(stderr, "[app] WebRTC and --rtp are mutually exclusive\n");
        return EXIT_FAILURE;
    }
#ifndef RTC_BROWSER_VIDEO
    if (!webrtc_dir.empty()) {
        std::fprintf(stderr, "[app] WebRTC requires an RTC_ENABLE_BROWSER_VIDEO build\n");
        return EXIT_FAILURE;
    }
#endif
    if (config.rtcp_feedback_port != 0 && config.rtp_port <= 0) {
        std::fprintf(stderr, "[app] --rtcp-pli requires --rtp\n");
        return EXIT_FAILURE;
    }
    if (config.rtcp_sr_port != 0 &&
        (config.rtp_port <= 0 || config.rtcp_sr_port == config.rtp_port)) {
        std::fprintf(stderr, "[app] --rtcp-sr-port requires a separate --rtp port\n");
        return EXIT_FAILURE;
    }
    if (config.measure_latency && config.rtcp_sr_port == 0) {
        std::fprintf(stderr, "[app] --measure-latency requires --rtcp-sr-port\n");
        return EXIT_FAILURE;
    }
    if ((config.audio_track && config.rtp_port <= 0) || (config.mute_audio && !config.audio_track)) {
        std::fprintf(stderr, "[app] --audio-ssrc requires --rtp, and --mute-audio requires --audio-ssrc\n");
        return EXIT_FAILURE;
    }
    if (config.av_sync_delay_ms != 0 && (!config.audio_track || config.rtcp_sr_port == 0)) {
        std::fprintf(stderr, "[app] --av-sync requires --audio-ssrc and --rtcp-sr-port\n");
        return EXIT_FAILURE;
    }

    if (adapter >= 0 && !request_d3d11va) {
        std::fprintf(stderr, "[app] --hw-adapter requires --hw-decode=d3d11va\n");
        return EXIT_FAILURE;
    }
    if (request_d3d11va) {
        config.decoder_factory = [adapter] {
            return std::make_unique<rtc::codec::VideoDecoder>(
                rtc::codec::VideoDecoder::Mode::D3D11VA, adapter);
        };
    }
#ifdef RTC_BROWSER_VIDEO
    rtc::network::WebRtcReceiver browser;
#endif
    rtc::RtcClient client;
    client.set_config(config);

    std::string error;
#ifdef RTC_BROWSER_VIDEO
    if (!webrtc_dir.empty()) {
        if (!browser.connect(webrtc_dir, std::chrono::milliseconds(webrtc_timeout_ms), error)) {
            std::fprintf(stderr, "[webrtc] %s\n", error.c_str());
            return EXIT_FAILURE;
        }
        if (webrtc_check) {
            browser.close();
            return EXIT_SUCCESS;
        }
        if (!client.open_webrtc(browser, &error)) {
            std::fprintf(stderr, "[app] %s\n", error.c_str());
            return EXIT_FAILURE;
        }
    } else
#endif
    if (config.rtp_port > 0) {
        if (!client.open_rtp(config.rtp_port, &error)) {
            std::fprintf(stderr, "[app] %s\n", error.c_str());
            return EXIT_FAILURE;
        }
        std::printf("[app] RTP input: udp://0.0.0.0:%d (H.264, jitter=%zu packets, delay=%d ms, "
                    "packet_queue=%zu, frame_queue=%zu, idle_exit=%d ms)\n",
                    config.rtp_port, config.jitter_capacity, config.jitter_delay_ms,
                    config.packet_queue_capacity, config.frame_queue_capacity,
                    config.idle_exit_ms);
    } else {
        if (!client.open_media(video_path, &error)) {
            std::fprintf(stderr, "[app] %s\n", error.c_str());
            return EXIT_FAILURE;
        }
        std::printf("[app] media: %s (%dx%d, %.2f fps, %.2fs, packet_queue=%zu, frame_queue=%zu)\n",
                    video_path.c_str(), client.video_width(), client.video_height(),
                    client.frame_rate(), client.stream_duration_s(),
                    config.packet_queue_capacity, config.frame_queue_capacity);
    }
    if (!client.open_window(shader_dir, &error)) {
        std::fprintf(stderr, "[app] %s\n", error.c_str());
        return EXIT_FAILURE;
    }

    const int exit_code = client.run();
    std::printf("[app] exit code %d\n", exit_code);
    return exit_code;
}
