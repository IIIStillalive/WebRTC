#include "network/rtcp_feedback.hpp"

namespace rtc::network {
namespace {

constexpr std::uint8_t kPliHeader = 0x81;  // V=2, P=0, FMT=1
constexpr std::uint8_t kFirHeader = 0x84;  // V=2, P=0, FMT=4
constexpr std::uint8_t kPayloadFeedback = 206;
constexpr std::uint8_t kPliLength = 2;  // 32-bit words minus one
constexpr std::uint8_t kFirLength = 4;

void write_ssrc(std::span<std::uint8_t, 4> field, std::uint32_t ssrc) {
    field[0] = static_cast<std::uint8_t>(ssrc >> 24);
    field[1] = static_cast<std::uint8_t>(ssrc >> 16);
    field[2] = static_cast<std::uint8_t>(ssrc >> 8);
    field[3] = static_cast<std::uint8_t>(ssrc);
}

std::uint32_t read_ssrc(std::span<const std::uint8_t, 4> field) {
    return (static_cast<std::uint32_t>(field[0]) << 24) |
           (static_cast<std::uint32_t>(field[1]) << 16) |
           (static_cast<std::uint32_t>(field[2]) << 8) | field[3];
}

}  // namespace

std::vector<std::uint8_t> encode_keyframe_feedback(const KeyframeFeedback& feedback) {
    const bool fir = feedback.kind == FeedbackKind::Fir;
    const std::uint8_t length = fir ? kFirLength : kPliLength;
    std::vector<std::uint8_t> bytes(4 * (length + 1), 0);
    const std::span packet(bytes);
    packet[0] = fir ? kFirHeader : kPliHeader;
    packet[1] = kPayloadFeedback;
    packet[3] = length;
    write_ssrc(packet.subspan<4, 4>(), feedback.sender_ssrc);
    if (fir) {
        write_ssrc(packet.subspan<12, 4>(), feedback.media_ssrc);
        packet[16] = feedback.fir_sequence;
    } else {
        write_ssrc(packet.subspan<8, 4>(), feedback.media_ssrc);
    }
    return bytes;
}

std::optional<KeyframeFeedback> parse_keyframe_feedback(std::span<const std::uint8_t> packet) {
    if (packet.size() < 12 || packet[1] != kPayloadFeedback || packet[2] != 0) {
        return std::nullopt;
    }
    const auto sender = read_ssrc(packet.subspan<4, 4>());
    if (packet[0] == kPliHeader && packet[3] == kPliLength && packet.size() == 12) {
        return KeyframeFeedback{FeedbackKind::Pli, sender, read_ssrc(packet.subspan<8, 4>())};
    }
    if (packet[0] == kFirHeader && packet[3] == kFirLength && packet.size() == 20 &&
        read_ssrc(packet.subspan<8, 4>()) == 0) {
        return KeyframeFeedback{FeedbackKind::Fir, sender, read_ssrc(packet.subspan<12, 4>()),
                                packet[16]};
    }
    return std::nullopt;
}

bool KeyframeFeedbackLimiter::allow(std::int64_t now_us) {
    if (last_request_us_ && now_us - *last_request_us_ < 500'000) {
        return false;
    }
    last_request_us_ = now_us;
    return true;
}

}  // namespace rtc::network
