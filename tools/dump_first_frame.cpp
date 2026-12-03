// Verification tool (Phase 1): decodes the first frame of a media file and dumps
// the three YUV420P planes as separate PGM files, so the decoded content can be
// compared against the on-screen GL rendering without an external decoder.

#include "codec/static_frame_decoder.hpp"
#include "common/video_types.hpp"

#include <cstdio>
#include <fstream>
#include <string>

namespace {

bool write_pgm(const std::string& path, const unsigned char* data, int width, int height,
               std::size_t linesize) {
    std::ofstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    file << "P5\n" << width << ' ' << height << "\n255\n";
    for (int y = 0; y < height; ++y) {
        file.write(reinterpret_cast<const char*>(data + static_cast<std::size_t>(y) * linesize),
                   static_cast<std::streamsize>(width));
    }
    return file.good();
}

}  // namespace

int main(int argc, char** argv) {
    const std::string video_path = argc > 1 ? argv[1] : "test.mp4";
    const std::string prefix = argc > 2 ? argv[2] : "decoded";

    const rtc::codec::StaticDecodeResult decoded = rtc::codec::decode_first_frame(video_path);
    if (!decoded.ok()) {
        std::fprintf(stderr, "[dump] %s\n", decoded.error.c_str());
        return 1;
    }

    const rtc::Yuv420pView view = decoded.frame.yuv420p_view();
    if (!view.valid()) {
        std::fprintf(stderr, "[dump] decoded frame is not YUV420P\n");
        return 1;
    }

    const bool ok = write_pgm(prefix + "_y.pgm", view.planes[0].data, view.width, view.height,
                              view.planes[0].linesize) &&
                    write_pgm(prefix + "_u.pgm", view.planes[1].data, view.chroma_width(),
                              view.chroma_height(), view.planes[1].linesize) &&
                    write_pgm(prefix + "_v.pgm", view.planes[2].data, view.chroma_width(),
                              view.chroma_height(), view.planes[2].linesize);

    std::printf("[dump] %dx%d strides Y=%zu U=%zu V=%zu -> %s_{y,u,v}.pgm %s\n", view.width,
                view.height, view.planes[0].linesize, view.planes[1].linesize,
                view.planes[2].linesize, prefix.c_str(), ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
