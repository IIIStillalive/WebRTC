#include "codec/video_decoder.hpp"

#include <cstdio>
#include <string>

int main() {
    // Raw YUV422P takes the real FFmpeg decoding and pixel conversion path.
    // The timestamp is in RTP clock ticks, like other 90 kHz inputs.
    AVCodecParameters parameters{};
    parameters.codec_type = AVMEDIA_TYPE_VIDEO;
    parameters.codec_id = AV_CODEC_ID_RAWVIDEO;
    parameters.format = AV_PIX_FMT_YUV422P;
    parameters.width = 32;
    parameters.height = 16;
    parameters.sample_aspect_ratio = {1, 1};

    rtc::codec::VideoDecoder decoder;
    std::string error;
    if (!decoder.open(parameters, {1, 90000}, &error)) {
        std::fprintf(stderr, "open: %s\n", error.c_str());
        return 1;
    }
    rtc::EncodedPacket packet;
    packet.data.resize(32 * 16 * 2, 128);
    packet.pts = 120000;
    packet.dts = packet.pts;

    int observed_frames = 0;
    bool timestamp_preserved = false;
    const auto sink = [&](rtc::VideoFrame&& frame) {
        ++observed_frames;
        timestamp_preserved = frame.is_yuv420p() && frame.pts() == packet.pts;
        if (!timestamp_preserved) {
            std::fprintf(stderr, "converted PTS=%lld, expected=%lld\n",
                         static_cast<long long>(frame.pts()), static_cast<long long>(packet.pts));
        }
    };
    if (!decoder.decode(packet, sink, &error) || !decoder.flush(sink, &error)) {
        std::fprintf(stderr, "decode: %s\n", error.c_str());
        return 1;
    }
    return observed_frames == 1 && timestamp_preserved ? 0 : 1;
}
