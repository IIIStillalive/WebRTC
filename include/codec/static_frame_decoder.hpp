#pragma once

#include "common/video_types.hpp"

#include <string>

namespace rtc::codec {

struct StaticDecodeResult {
    VideoFrame frame;      // guaranteed YUV420P when ok() is true
    int stream_index = -1;
    std::string error;

    bool ok() const noexcept { return frame.valid(); }
};

// Phase 1 helper: decodes the first video frame of a local media file.
// Kept deliberately separate from the Phase 2 streaming VideoDecoder.
StaticDecodeResult decode_first_frame(const std::string& file_path);

}  // namespace rtc::codec
