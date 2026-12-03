#pragma once

#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace rtc {

inline constexpr std::int64_t kNoTimestamp = std::numeric_limits<std::int64_t>::min();

// One compressed access unit on its way from the producer (file reader in Phase 2,
// RTP depacketizer in Phase 3) to the decoder. Owns its bytes; timestamps are in
// the stream time base and are converted where needed.
struct EncodedPacket {
    std::vector<std::uint8_t> data;
    std::int64_t pts = kNoTimestamp;
    std::int64_t dts = kNoTimestamp;
    std::int64_t duration = 0;
    bool keyframe = false;
    std::uint64_t stream_generation = 0;

    bool empty() const noexcept { return data.empty(); }
};

}  // namespace rtc
