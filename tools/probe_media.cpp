// Diagnostic helper: prints the video stream properties of a media file
// (codec, size, time base, frame rate, extradata), used to decide whether a
// file is usable as an H.264 RTP test source.

#include "common/av_raii.hpp"

#include <cstdio>

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "test.mp4";

    AVFormatContext* raw = nullptr;
    if (avformat_open_input(&raw, path, nullptr, nullptr) < 0) {
        std::fprintf(stderr, "[probe] cannot open %s\n", path);
        return 1;
    }
    rtc::AvFormatContextPtr format(raw);
    if (avformat_find_stream_info(format.get(), nullptr) < 0) {
        std::fprintf(stderr, "[probe] avformat_find_stream_info failed\n");
        return 1;
    }

    const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (index < 0) {
        std::fprintf(stderr, "[probe] no video stream\n");
        return 1;
    }
    const AVStream* stream = format->streams[index];
    const AVCodecParameters* parameters = stream->codecpar;

    std::printf("[probe] file=%s streams=%u video_index=%d\n", path, format->nb_streams, index);
    std::printf("[probe] codec=%s id=%d type=%d\n", avcodec_get_name(parameters->codec_id),
                static_cast<int>(parameters->codec_id), static_cast<int>(parameters->codec_type));
    std::printf("[probe] size=%dx%d pix_fmt=%d extradata=%d bytes\n", parameters->width,
                parameters->height, static_cast<int>(parameters->format),
                parameters->extradata_size);
    std::printf("[probe] time_base=%d/%d avg_frame_rate=%d/%d\n", stream->time_base.num,
                stream->time_base.den, stream->avg_frame_rate.num, stream->avg_frame_rate.den);
    std::printf("[probe] duration=%.3fs\n",
                format->duration != AV_NOPTS_VALUE ? format->duration / (double)AV_TIME_BASE : -1.0);

    AVCodecParameters* first = nullptr;
    for (unsigned int i = 0; i < format->nb_streams; ++i) {
        if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            first = format->streams[i]->codecpar;
            break;
        }
    }
    if (first != nullptr) {
        std::printf("[probe] first video stream codec = %s\n", avcodec_get_name(first->codec_id));
    }
    return 0;
}
