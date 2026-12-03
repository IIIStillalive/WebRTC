#include "network/rtp_source.hpp"

namespace rtc::network {
namespace {

constexpr std::int64_t kSilenceUs = 750'000;
constexpr std::int64_t kConfirmationUs = 250'000;
constexpr std::int64_t kRestartGuardUs = 1'000'000;
constexpr std::int32_t kTimestampSecond = 90'000;
constexpr int kSequenceJump = 256;

int sequence_delta(std::uint16_t value, std::uint16_t reference) {
    return static_cast<std::int16_t>(static_cast<std::uint16_t>(value - reference));
}

std::int32_t timestamp_delta(std::uint32_t value, std::uint32_t reference) {
    return static_cast<std::int32_t>(value - reference);
}

bool carries_sps(std::span<const std::uint8_t> payload) {
    if (payload.empty()) {
        return false;
    }
    const auto nal_type = payload.front() & 0x1f;
    if (nal_type != 24) {
        return nal_type == 7;
    }

    bool found = false;
    payload = payload.subspan(1);
    while (payload.size() >= 2) {
        const std::size_t size = (static_cast<std::size_t>(payload[0]) << 8) | payload[1];
        payload = payload.subspan(2);
        if (size == 0 || size > payload.size()) {
            return false;
        }
        found |= (payload.front() & 0x1f) == 7;
        payload = payload.subspan(size);
    }
    return found && payload.empty();
}

}  // namespace

RtpSource::Action RtpSource::observe(const RtpHeader& header,
                                     std::span<const std::uint8_t> payload,
                                     std::int64_t arrival_us) {
    if (!active_) {
        active_ = Observation{header, arrival_us};
        return Action::Accept;
    }
    const auto& old = active_->header;
    if (header.payload_type != old.payload_type) {
        return Action::Drop;
    }

    const bool same_ssrc = header.ssrc == old.ssrc;
    const int sequence_change = sequence_delta(header.sequence, old.sequence);
    const auto time_change = timestamp_delta(header.timestamp, old.timestamp);
    const bool sequence_jump = sequence_change < -kSequenceJump || sequence_change > kSequenceJump;
    const bool rewind = sequence_jump && time_change <= -kTimestampSecond;
    const bool quiet = arrival_us - active_->arrival_us >= kSilenceUs;

    if (restarted_at_us_ && arrival_us - *restarted_at_us_ < kRestartGuardUs &&
        (!same_ssrc || sequence_jump || time_change > kTimestampSecond)) {
        return Action::Drop;
    }

    if (quiet && (!same_ssrc || rewind)) {
        if (candidate_ && candidate_->header.ssrc == header.ssrc &&
            arrival_us - candidate_->arrival_us <= kConfirmationUs) {
            const int candidate_sequence = sequence_delta(header.sequence, candidate_->header.sequence);
            if (candidate_sequence == 0) {
                return Action::Drop;
            }
            const auto candidate_time = timestamp_delta(header.timestamp, candidate_->header.timestamp);
            if (candidate_sequence == 1 &&
                candidate_time >= -kTimestampSecond && candidate_time <= kTimestampSecond) {
                active_ = Observation{header, arrival_us};
                candidate_.reset();
                restarted_at_us_ = arrival_us;
                return Action::Restart;
            }
        }
        if (!same_ssrc || carries_sps(payload)) {
            candidate_ = Observation{header, arrival_us};
            return Action::Hold;
        }
        return Action::Drop;
    }

    if (!same_ssrc || rewind) {
        return Action::Drop;
    }
    candidate_.reset();
    if (sequence_change > 0) {
        active_ = Observation{header, arrival_us};
    }
    return Action::Accept;
}

}  // namespace rtc::network
