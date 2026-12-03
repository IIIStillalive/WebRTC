#include "network/rtcp_sender_report.hpp"

#include <limits>

namespace rtc::network {
namespace {

using namespace std::chrono;
constexpr auto kNtpUnixOffset = seconds{2'208'988'800};
constexpr std::uint64_t kNtpFractionScale = std::uint64_t{1} << 32;
constexpr std::uint8_t kSenderReportType = 200;
constexpr std::size_t kSenderReportBytes = 28;
constexpr std::size_t kReportBlockBytes = 24;

void write_u32(std::span<std::uint8_t, 4> field, std::uint32_t value) {
    field[0] = static_cast<std::uint8_t>(value >> 24);
    field[1] = static_cast<std::uint8_t>(value >> 16);
    field[2] = static_cast<std::uint8_t>(value >> 8);
    field[3] = static_cast<std::uint8_t>(value);
}

std::uint32_t read_u32(std::span<const std::uint8_t, 4> field) {
    return (static_cast<std::uint32_t>(field[0]) << 24) |
           (static_cast<std::uint32_t>(field[1]) << 16) |
           (static_cast<std::uint32_t>(field[2]) << 8) | field[3];
}

std::optional<system_clock::time_point> wall_time(microseconds since_epoch) {
    const auto minimum = ceil<microseconds>(system_clock::time_point::min().time_since_epoch());
    const auto maximum = floor<microseconds>(system_clock::time_point::max().time_since_epoch());
    if (since_epoch < minimum || since_epoch > maximum) {
        return std::nullopt;
    }
    return system_clock::time_point{since_epoch};
}

std::optional<system_clock::time_point> from_ntp(std::uint64_t timestamp,
                                                 system_clock::time_point reference) {
    const auto reference_seconds = floor<seconds>(reference.time_since_epoch());
    const auto reference_ntp = static_cast<std::uint32_t>((reference_seconds + kNtpUnixOffset).count());
    const auto ntp_seconds = static_cast<std::uint32_t>(timestamp >> 32);
    const auto seconds_delta = static_cast<std::int32_t>(ntp_seconds - reference_ntp);
    const auto fraction = static_cast<std::uint32_t>(timestamp);
    const auto fraction_us = (fraction * std::uint64_t{1'000'000} + kNtpFractionScale / 2) /
                             kNtpFractionScale;
    return wall_time(reference_seconds + seconds{seconds_delta} +
                     microseconds{static_cast<std::int64_t>(fraction_us)});
}

}  // namespace

std::array<std::uint8_t, 28> encode_sender_report(const RtcpSenderReport& report) {
    std::array<std::uint8_t, kSenderReportBytes> bytes{};
    const std::span packet(bytes);
    packet[0] = 0x80;
    packet[1] = kSenderReportType;
    packet[3] = 6;
    write_u32(packet.subspan<4, 4>(), report.ssrc);
    write_u32(packet.subspan<8, 4>(), static_cast<std::uint32_t>(report.ntp_timestamp >> 32));
    write_u32(packet.subspan<12, 4>(), static_cast<std::uint32_t>(report.ntp_timestamp));
    write_u32(packet.subspan<16, 4>(), report.rtp_timestamp);
    write_u32(packet.subspan<20, 4>(), report.packet_count);
    write_u32(packet.subspan<24, 4>(), report.octet_count);
    return bytes;
}

std::optional<RtcpSenderReport> parse_sender_report(std::span<const std::uint8_t> datagram,
                                                   std::uint32_t ssrc) {
    std::optional<RtcpSenderReport> report;
    while (!datagram.empty()) {
        if (datagram.size() < 4 || (datagram[0] >> 6) != 2) {
            return std::nullopt;
        }
        const std::size_t words = (static_cast<std::size_t>(datagram[2]) << 8) | datagram[3];
        const std::size_t length = (words + 1) * 4;
        if (length > datagram.size()) {
            return std::nullopt;
        }
        auto packet = datagram.first(length);
        datagram = datagram.subspan(length);
        if ((packet[0] & 0x20) != 0) {
            const auto padding = packet.back();
            if (!datagram.empty() || padding == 0 || padding % 4 != 0 || padding > length - 4) {
                return std::nullopt;
            }
            packet = packet.first(length - padding);
        }
        if (packet[1] != kSenderReportType) {
            continue;
        }
        const std::size_t blocks = packet[0] & 0x1f;
        if (packet.size() < kSenderReportBytes + kReportBlockBytes * blocks) {
            return std::nullopt;
        }
        if (!report && read_u32(packet.subspan<4, 4>()) == ssrc) {
            const auto ntp = (static_cast<std::uint64_t>(read_u32(packet.subspan<8, 4>())) << 32) |
                             read_u32(packet.subspan<12, 4>());
            report = RtcpSenderReport{ssrc, ntp, read_u32(packet.subspan<16, 4>()),
                                     read_u32(packet.subspan<20, 4>()),
                                     read_u32(packet.subspan<24, 4>())};
        }
    }
    return report;
}

std::uint64_t to_ntp_timestamp(system_clock::time_point time) {
    const auto whole_seconds = floor<seconds>(time.time_since_epoch());
    const auto fraction = duration_cast<microseconds>(time.time_since_epoch() - whole_seconds);
    const auto ntp_seconds = static_cast<std::uint32_t>((whole_seconds + kNtpUnixOffset).count());
    const auto ntp_fraction = (static_cast<std::uint64_t>(fraction.count()) * kNtpFractionScale) /
                              1'000'000;
    return (static_cast<std::uint64_t>(ntp_seconds) << 32) | ntp_fraction;
}

bool RtpSenderClock::update(const RtcpSenderReport& report, system_clock::time_point receiver_time) {
    if (clock_rate_ == 0 || report.ntp_timestamp == 0) {
        return false;
    }
    const auto sender_time = from_ntp(report.ntp_timestamp, receiver_time);
    if (!sender_time || (anchor_ && *sender_time <= anchor_->sender_time)) {
        return false;
    }
    const auto difference = floor<microseconds>(*sender_time).time_since_epoch() -
                            floor<microseconds>(receiver_time).time_since_epoch();
    if (difference < -days{1} || difference > days{1}) {
        return false;
    }
    anchor_ = Anchor{*sender_time, report.rtp_timestamp};
    return true;
}

std::optional<system_clock::time_point> RtpSenderClock::map(std::uint32_t rtp_timestamp) const {
    if (!anchor_) {
        return std::nullopt;
    }
    const auto ticks = static_cast<std::int32_t>(rtp_timestamp - anchor_->rtp_timestamp);
    if (ticks == std::numeric_limits<std::int32_t>::min()) {
        return std::nullopt;
    }
    return wall_time(floor<microseconds>(anchor_->sender_time).time_since_epoch() +
                     microseconds{static_cast<std::int64_t>(ticks) * 1'000'000 / clock_rate_});
}

}  // namespace rtc::network
