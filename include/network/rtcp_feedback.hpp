#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rtc::network {

enum class FeedbackKind { Pli, Fir };

struct KeyframeFeedback {
    FeedbackKind kind;
    std::uint32_t sender_ssrc;
    std::uint32_t media_ssrc;
    std::uint8_t fir_sequence = 0;
};

// Reduced-size PSFB with no padding, supporting one target per packet.
std::vector<std::uint8_t> encode_keyframe_feedback(const KeyframeFeedback& feedback);
std::optional<KeyframeFeedback> parse_keyframe_feedback(std::span<const std::uint8_t> packet);

class KeyframeFeedbackLimiter {
public:
    // At most one request per 500 ms, using the caller's steady clock.
    bool allow(std::int64_t now_us);

private:
    std::optional<std::int64_t> last_request_us_;
};

}  // namespace rtc::network
