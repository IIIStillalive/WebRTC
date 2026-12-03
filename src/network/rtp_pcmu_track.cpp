#include "network/rtp_pcmu_track.hpp"

#include <algorithm>
#include <iterator>

namespace rtc::network {
namespace {

std::int16_t decode_mulaw(std::uint8_t wire_sample) {
    const auto code = static_cast<std::uint8_t>(~wire_sample);
    const int exponent = (code >> 4) & 7;
    const int mantissa = code & 15;
    const int magnitude = ((132 + (mantissa << 3)) << exponent) - 132;
    return static_cast<std::int16_t>((code & 0x80) ? -magnitude : magnitude);
}

}  // namespace

RtpPcmuTrack::Route RtpPcmuTrack::route(const RtpHeader& header) const noexcept {
    if (header.ssrc == ssrc_ && header.payload_type == kPcmuPayloadType) {
        return Route::Audio;
    }
    if (header.ssrc == ssrc_ || header.payload_type == kPcmuPayloadType) {
        return Route::Ignore;
    }
    return Route::Video;
}

void RtpPcmuTrack::push(const RtpHeader& header, std::span<const std::uint8_t> payload,
                       std::int64_t arrival_us) {
    if (payload.empty() || payload.size() > kMaxPcmuSamples) {
        ++stats_.invalid_payloads;
        return;
    }
    jitter_.push(header, payload.data(), payload.size(), arrival_us);
}

std::optional<PcmuBlock> RtpPcmuTrack::pop_due(std::int64_t now_us) {
    BufferedPacket packet;
    if (!jitter_.pop_due(now_us, &packet)) {
        return std::nullopt;
    }
    const auto timestamp = packet.header.timestamp;
    if (next_timestamp_ && timestamp != *next_timestamp_) {
        const auto delta = static_cast<std::int32_t>(timestamp - *next_timestamp_);
        ++stats_.timestamp_discontinuities;
        if (delta > 0) {
            stats_.timestamp_gap_samples += static_cast<std::uint64_t>(delta);
        }
    }
    next_timestamp_ = timestamp + static_cast<std::uint32_t>(packet.payload.size());

    PcmuBlock block{timestamp, {}};
    block.samples.reserve(packet.payload.size());
    std::transform(packet.payload.begin(), packet.payload.end(),
                   std::back_inserter(block.samples), decode_mulaw);
    ++stats_.decoded_blocks;
    stats_.decoded_samples += block.samples.size();
    return block;
}

void RtpPcmuTrack::reset_stream() {
    jitter_.reset_stream();
    next_timestamp_.reset();
}

}  // namespace rtc::network
