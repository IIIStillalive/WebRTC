// RTC client harness: local playback or RTP reception through the three-thread
// pipeline (source -> PacketQueue -> decoder -> FrameQueue -> renderer).
//
// Usage:
//   rtc_video_engine [video] [shader_dir] [render_frame_limit] [screenshot.ppm]
//
// Optional flags (after the positional arguments):
//   --rtp=PORT                receive H.264 over RTP on this UDP port instead of a file
//   --jitter-capacity=N       jitter buffer capacity in packets (default 64)
//   --jitter-delay-ms=N       jitter buffer playout delay (default 30)
//   --idle-exit-ms=N          RTP diagnostics: after the first frame, exit after N ms without packets (0=off)
//   --unpaced                 push packets without the media clock (queue stress)
//   --pause-after=N           self-test: pause at displayed frame N
//   --pause-ms=N              self-test: pause duration in milliseconds
//   --packet-capacity=N       PacketQueue capacity
//   --frame-capacity=N        FrameQueue capacity

#include "app/rtc_client.hpp"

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
        } else if (arg.rfind("--jitter-capacity=", 0) == 0) {
            config.jitter_capacity =
                static_cast<std::size_t>(std::strtoul(arg.c_str() + std::strlen("--jitter-capacity="),
                                                       nullptr, 10));
        } else if (arg.rfind("--jitter-delay-ms=", 0) == 0) {
            config.jitter_delay_ms =
                std::atoi(arg.c_str() + std::strlen("--jitter-delay-ms="));
        } else if (arg.rfind("--idle-exit-ms=", 0) == 0) {
            config.idle_exit_ms = std::atoi(arg.c_str() + std::strlen("--idle-exit-ms="));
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

    rtc::RtcClient client;
    client.set_config(config);

    std::string error;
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
