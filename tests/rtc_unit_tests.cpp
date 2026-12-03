#include "common/av_sync.hpp"
#include "common/bounded_queue.hpp"
#include "network/h264_depacketizer.hpp"
#include "network/jitter_buffer.hpp"
#include "network/rtcp_feedback.hpp"
#include "network/rtcp_sender_report.hpp"
#include "network/rtp_source.hpp"
#include "network/rtp_pcmu_track.hpp"

#include <chrono>
#include <cstdint>
#include <future>
#include <initializer_list>
#include <iostream>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace rtc::network;

void check(bool condition,
           std::source_location where = std::source_location::current()) {
    if (!condition) {
        throw std::runtime_error("assertion failed at line " + std::to_string(where.line()));
    }
}

void insert(JitterBuffer& jitter, std::uint16_t sequence) {
    const auto payload = static_cast<std::uint8_t>(sequence);
    jitter.push(RtpHeader{.sequence = sequence}, &payload, 1, 100);
}

void jitter_order() {
    JitterBuffer jitter(8, 30);
    for (const std::uint16_t sequence : std::vector<std::uint16_t>{65534, 0, 65535, 0, 2}) {
        insert(jitter, sequence);
    }
    BufferedPacket packet;
    check(!jitter.pop_due(129, &packet));
    for (const unsigned sequence : {65534u, 65535u, 65536u, 65538u}) {
        check(jitter.pop_due(130, &packet));
        check(packet.extended_sequence == sequence);
        check(packet.payload == std::vector<std::uint8_t>{static_cast<std::uint8_t>(sequence)});
    }
    insert(jitter, 1);
    check(jitter.empty());
    const auto& stats = jitter.stats();
    check(stats.received == 6 && stats.delivered == 4 && stats.duplicates == 2);
    check(stats.reordered == 2 && stats.lost == 1 && stats.overflow_dropped == 0);
}

void jitter_startup_wrap() {
    JitterBuffer jitter(8, 30);
    insert(jitter, 0);
    insert(jitter, 65535);
    insert(jitter, 65535);  // Duplicate before playout.
    insert(jitter, 2);

    BufferedPacket packet;
    check(!jitter.pop_due(129, &packet));
    check(jitter.pop_due(130, &packet) && packet.header.sequence == 65535);
    check(jitter.pop_due(130, &packet) && packet.header.sequence == 0);
    check(jitter.pop_due(130, &packet) && packet.header.sequence == 2);
    insert(jitter, 1);  // Packet that missed its playout deadline.
    check(jitter.empty());

    const auto& stats = jitter.stats();
    check(stats.received == 5 && stats.delivered == 3);
    check(stats.reordered == 3 && stats.duplicates == 2);
    check(stats.lost == 1 && stats.overflow_dropped == 0);
}

void jitter_overflow() {
    JitterBuffer jitter(2, 30);
    for (std::uint16_t sequence = 10; sequence <= 13; ++sequence) {
        insert(jitter, sequence);
    }
    check(jitter.size() == 4);
    insert(jitter, 10);  // Duplicate in the forced-delivery queue.
    check(jitter.size() == 4 && jitter.stats().overflow_dropped == 0);
    insert(jitter, 14);
    check(jitter.size() == 4);
    BufferedPacket packet;
    for (const unsigned sequence : {11u, 12u}) {
        check(jitter.pop_due(100, &packet) && packet.extended_sequence == sequence);
    }
    check(!jitter.pop_due(129, &packet));
    for (const unsigned sequence : {13u, 14u}) {
        check(jitter.pop_now(&packet) && packet.extended_sequence == sequence);
    }
    const auto& stats = jitter.stats();
    check(jitter.empty() && stats.received == 6 && stats.delivered == 4);
    check(stats.overflow_dropped == 1 && stats.lost == 1 && stats.duplicates == 1);
}

void av_sync_policy() {
    using rtc::AudioPlayhead;
    using rtc::schedule_video;
    using rtc::VideoSyncAction;
    constexpr AudioPlayhead clock{1'000'000, 500'000};
    const auto early = schedule_video(1'040'000, clock, 520'000, true);
    check(early && early->action == VideoSyncAction::Wait && early->skew_us == 20'000);
    const auto on_time = schedule_video(1'020'000, clock, 520'000, true);
    check(on_time && on_time->action == VideoSyncAction::Display && on_time->skew_us == 0);
    const auto late = schedule_video(950'000, clock, 520'000, true);
    check(late && late->action == VideoSyncAction::Drop && late->skew_us == -70'000);
    const auto last_frame = schedule_video(950'000, clock, 520'000, false);
    check(last_frame && last_frame->action == VideoSyncAction::Display);

    check(!schedule_video(1'000'000, std::nullopt, 520'000, true));
    check(!schedule_video(1'110'000, clock, 610'000, true));
    check(!schedule_video(4'000'000, clock, 520'000, true));
    const auto resumed = schedule_video(4'000'000, AudioPlayhead{3'990'000, 700'000}, 710'000, true);
    check(resumed && resumed->action == VideoSyncAction::Display && resumed->skew_us == 0);
}

void rtp_pcmu_track() {
    constexpr std::uint32_t ssrc = 7;
    RtpPcmuTrack track(ssrc, 8, 30);
    using Route = RtpPcmuTrack::Route;
    check(track.route(RtpHeader{.payload_type = 96, .ssrc = 8}) == Route::Video);
    check(track.route(RtpHeader{.ssrc = 8}) == Route::Ignore);
    check(track.route(RtpHeader{.payload_type = 96, .ssrc = ssrc}) == Route::Ignore);
    const RtpHeader first{.sequence = 65535, .timestamp = 0xfffffffe, .ssrc = ssrc};
    const RtpHeader second{.sequence = 0, .timestamp = 0, .ssrc = ssrc};
    check(track.route(first) == Route::Audio);
    const std::uint8_t before_wrap[] = {0x80, 0x00};
    const std::uint8_t after_wrap[] = {0xff, 0x7f, 0xfe, 0x7e};
    track.push(second, after_wrap, 100);
    track.push(first, before_wrap, 101);
    track.push(second, after_wrap, 102);
    track.push(RtpHeader{.sequence = 2, .timestamp = 6, .ssrc = ssrc}, before_wrap, 103);
    track.push(RtpHeader{.sequence = 3, .ssrc = ssrc}, {}, 104);
    const std::vector<std::uint8_t> oversized(kMaxPcmuSamples + 1);
    track.push(RtpHeader{.sequence = 4, .ssrc = ssrc}, oversized, 105);

    check(!track.pop_due(130));
    const auto a = track.pop_due(133);
    const auto b = track.pop_due(133);
    const auto c = track.pop_due(133);
    check(a && a->rtp_timestamp == 0xfffffffe &&
          a->samples == std::vector<std::int16_t>{32124, -32124});
    check(b && b->rtp_timestamp == 0 && b->samples == std::vector<std::int16_t>{0, 0, 8, -8});
    check(c && c->rtp_timestamp == 6 && !track.pop_due(133));
    check(track.jitter_stats().lost == 1 && track.jitter_stats().duplicates == 1);
    check(track.stats().decoded_blocks == 3 && track.stats().decoded_samples == 8);
    check(track.stats().invalid_payloads == 2 && track.stats().timestamp_discontinuities == 1 &&
          track.stats().timestamp_gap_samples == 2);
}

void rtcp_feedback() {
    constexpr std::uint32_t sender = 0x12345678;
    constexpr std::uint32_t target = 0x90abcdef;
    const auto pli = encode_keyframe_feedback({FeedbackKind::Pli, sender, target});
    const auto fir = encode_keyframe_feedback({FeedbackKind::Fir, sender, target, 255});
    check(pli == std::vector<std::uint8_t>{0x81, 206, 0, 2, 0x12, 0x34, 0x56, 0x78,
                                          0x90, 0xab, 0xcd, 0xef});
    check(fir == std::vector<std::uint8_t>{0x84, 206, 0, 4, 0x12, 0x34, 0x56, 0x78,
                                          0, 0, 0, 0, 0x90, 0xab, 0xcd, 0xef, 255, 0, 0, 0});
    const auto parsed_pli = parse_keyframe_feedback(pli);
    const auto parsed_fir = parse_keyframe_feedback(fir);
    check(parsed_pli && parsed_pli->kind == FeedbackKind::Pli &&
          parsed_pli->sender_ssrc == sender && parsed_pli->media_ssrc == target);
    check(parsed_fir && parsed_fir->kind == FeedbackKind::Fir &&
          parsed_fir->sender_ssrc == sender && parsed_fir->media_ssrc == target &&
          parsed_fir->fir_sequence == 255);
    auto malformed = fir;
    malformed[8] = 1;
    check(!parse_keyframe_feedback(malformed));
    malformed = pli;
    malformed[0] = 0xa1;  // Padding is outside the standalone format.
    check(!parse_keyframe_feedback(malformed));
    check(!parse_keyframe_feedback(std::span(fir).first(19)));
    malformed = pli;
    malformed[3] = 4;
    check(!parse_keyframe_feedback(malformed));

    KeyframeFeedbackLimiter limiter;
    check(limiter.allow(0));
    check(!limiter.allow(499999));
    check(limiter.allow(500000));
    check(!limiter.allow(500001));
    check(limiter.allow(1000000));
}

void rtcp_sender_report() {
    using namespace std::chrono;
    constexpr std::uint32_t ssrc = 0x12345678;
    const auto wall = sys_days{year{2040}/1/1} + 125ms;  // NTP era after the 2036 wrap.
    const auto ntp = to_ntp_timestamp(wall);
    const RtcpSenderReport sample{ssrc, ntp, 0xfffffff0, 15, 12000};
    const auto bytes = encode_sender_report(sample);
    check(bytes[0] == 0x80 && bytes[1] == 200 && bytes[3] == 6);
    check(bytes[4] == 0x12 && bytes[7] == 0x78 && bytes[16] == 0xff && bytes[19] == 0xf0);
    check(to_ntp_timestamp(system_clock::time_point{} + 500ms) == 0x83aa7e8080000000ULL);

    std::vector<std::uint8_t> compound(bytes.begin(), bytes.end());
    compound.insert(compound.end(), {0x81, 202, 0, 2, 0x12, 0x34, 0x56, 0x78, 1, 1, 'a', 0});
    const auto parsed = parse_sender_report(compound, ssrc);
    check(parsed && parsed->ssrc == ssrc && parsed->ntp_timestamp == ntp &&
          parsed->rtp_timestamp == sample.rtp_timestamp && parsed->packet_count == 15 &&
          parsed->octet_count == 12000);
    check(!parse_sender_report(compound, ssrc + 1));
    check(!parse_sender_report(std::span(compound).first(compound.size() - 1), ssrc));
    auto malformed = bytes;
    malformed[0] = 0x81;  // Advertises a missing reception report block.
    check(!parse_sender_report(malformed, ssrc));
    malformed[0] = 0xa0;  // Claims padding longer than the RTCP packet.
    malformed.back() = 0xff;
    check(!parse_sender_report(malformed, ssrc));
    std::vector<std::uint8_t> padded(bytes.begin(), bytes.end());
    padded[0] = 0xa0;
    padded[3] = 7;
    padded.insert(padded.end(), {0, 0, 0, 4});
    check(parse_sender_report(padded, ssrc).has_value());
    padded.back() = 1;
    check(!parse_sender_report(padded, ssrc));

    RtpSenderClock clock(90000);
    check(!clock.map(sample.rtp_timestamp));
    auto missing = sample;
    missing.ntp_timestamp = 0;
    check(!clock.update(missing, wall));
    check(!clock.update(sample, wall + days{2}));
    check(clock.update(*parsed, wall + 10ms));
    check(clock.map(sample.rtp_timestamp) == wall);
    check(clock.map(sample.rtp_timestamp + 90000u) == wall + 1s);
    check(clock.map(sample.rtp_timestamp - 45000u) == wall - 500ms);
    check(!clock.map(sample.rtp_timestamp + 0x80000000u));
    check(!clock.update(sample, wall + 20ms));
    clock.reset();
    check(!clock.map(sample.rtp_timestamp));
}

void rtp_restart() {
    using Action = RtpSource::Action;
    const std::uint8_t sps[] = {0x78, 0, 1, 0x67, 0, 1, 0x68};
    const std::uint8_t slice[] = {0x61};
    const auto packet = [](std::uint16_t sequence, std::uint32_t timestamp,
                           std::uint32_t ssrc = 1, std::uint8_t pt = 96) {
        return RtpHeader{.payload_type = pt, .sequence = sequence, .timestamp = timestamp, .ssrc = ssrc};
    };

    RtpSource same;
    check(same.observe(packet(12000, 900000), slice, 0) == Action::Accept);
    check(same.observe(packet(0, 0), sps, 500000) == Action::Drop);
    check(same.observe(packet(10000, 720000), slice, 800000) == Action::Drop);
    check(same.observe(packet(10001, 720000), slice, 801000) == Action::Drop);
    check(same.observe(packet(0, 0), sps, 900000) == Action::Hold);
    check(same.observe(packet(0, 0), sps, 901000) == Action::Drop);
    check(same.observe(packet(1, 0), slice, 902000) == Action::Restart);
    check(same.observe(packet(12001, 900000), slice, 903000) == Action::Drop);
    check(same.observe(packet(2, 3000), slice, 904000) == Action::Accept);

    RtpSource different;
    check(different.observe(packet(65535, 0xfffff000), slice, 0) == Action::Accept);
    check(different.observe(packet(0, 0x1000), slice, 800000) == Action::Accept);
    check(different.observe(packet(10, 0, 2), sps, 900000) == Action::Drop);
    check(different.observe(packet(10, 0, 2, 97), sps, 1700000) == Action::Drop);
    check(different.observe(packet(65535, 0, 2), sps, 1700000) == Action::Hold);
    check(different.observe(packet(0, 0, 2), slice, 2000000) == Action::Hold);
    check(different.observe(packet(1, 0, 2), slice, 2001000) == Action::Restart);
    check(different.observe(packet(1, 0x2000), slice, 2002000) == Action::Drop);
    check(different.observe(packet(2, 3000, 2), slice, 2003000) == Action::Accept);
}

bool push(H264Depacketizer& depacketizer, H264AccessUnit& au, std::uint16_t sequence,
          bool marker, std::initializer_list<std::uint8_t> payload) {
    return depacketizer.push(RtpHeader{.marker = marker, .sequence = sequence, .timestamp = 9000},
                             payload.begin(), payload.size(), &au);
}

void h264_assembly() {
    H264Depacketizer depacketizer;
    H264AccessUnit au;
    check(!push(depacketizer, au, 65534, false, {0x78, 0, 2, 0x67, 0xaa, 0, 2, 0x68, 0xbb}));
    check(!push(depacketizer, au, 65535, false, {0x7c, 0x85, 0x11}));
    check(!push(depacketizer, au, 65535, false, {0x7c, 0x85, 0x11}));
    check(push(depacketizer, au, 0, true, {0x7c, 0x45, 0x22}));
    const std::vector<std::uint8_t> expected{
        0, 0, 0, 1, 0x67, 0xaa, 0, 0, 0, 1, 0x68, 0xbb, 0, 0, 0, 1, 0x65, 0x11, 0x22,
    };
    check(au.data == expected && au.keyframe && au.rtp_timestamp == 9000);
    check(push(depacketizer, au, 1, true, {0x61, 0x33}));
    check(au.data == std::vector<std::uint8_t>{0, 0, 0, 1, 0x61, 0x33} && !au.keyframe);
    const auto& stats = depacketizer.stats();
    check(stats.packets == 5 && stats.access_units == 2 && stats.sequence_gaps == 0);
    check(stats.malformed_packets == 0 && stats.dropped_access_units == 0 && stats.keyframe_waits == 0);
}

void h264_recovery() {
    H264Depacketizer depacketizer;
    H264AccessUnit au;
    check(push(depacketizer, au, 10, true, {0x78, 0, 1, 0x67, 0, 1, 0x68, 0, 1, 0x65}));
    check(!push(depacketizer, au, 12, true, {0x61}));  // Gap at AU boundary.
    check(depacketizer.waiting_for_keyframe() && au.data.empty());
    check(!push(depacketizer, au, 13, true, {0x61}));
    check(push(depacketizer, au, 14, true, {0x65}));
    check(!depacketizer.waiting_for_keyframe());
    check(!push(depacketizer, au, 15, true, {0x7c, 0x81, 0x11}));  // Marker before FU-A end.
    check(!push(depacketizer, au, 16, true, {0x78, 0, 2, 0x67}));  // Truncated STAP-A.
    check(!push(depacketizer, au, 17, true, {0x78, 0, 1, 0x7c}));  // Nested FU-A.
    check(!push(depacketizer, au, 18, true, {0x78}));              // Empty STAP-A.
    check(push(depacketizer, au, 19, true, {0x65}));
    check(!push(depacketizer, au, 20, false, {0x7c, 0x81, 0x11}));
    check(!push(depacketizer, au, 22, true, {0x7c, 0x41, 0x33}));  // Missing middle fragment.
    check(depacketizer.waiting_for_keyframe() && au.data.empty());
    const auto& stats = depacketizer.stats();
    check(stats.packets == 11 && stats.access_units == 3 && stats.dropped_access_units == 7);
    check(stats.sequence_gaps == 2 && stats.malformed_packets == 4 && stats.keyframe_waits == 3);

    depacketizer.reset();
    check(!push(depacketizer, au, 1, false, {0x67}));
    check(!push(depacketizer, au, 2, false, {0x68}));
    depacketizer.reset();
    check(!push(depacketizer, au, 100, true, {0x65}));
    check(depacketizer.waiting_for_keyframe() && au.data.empty());
    check(depacketizer.stats().packets == 1 && depacketizer.stats().dropped_access_units == 1);
}

void queue_close() {
    rtc::BoundedQueue<int> empty(1);
    rtc::BoundedQueue<int> full(1);
    check(full.push(7));
    std::promise<void> reader_entered, writer_entered;
    auto reader_ready = reader_entered.get_future();
    auto writer_ready = writer_entered.get_future();
    std::promise<bool> popped, pushed;
    auto pop_result = popped.get_future();
    auto push_result = pushed.get_future();
    std::jthread reader([&] {
        int value = 0;
        reader_entered.set_value();
        popped.set_value(empty.pop(value));
    });
    std::jthread writer([&] {
        writer_entered.set_value();
        pushed.set_value(full.push(9));
    });
    reader_ready.wait();
    writer_ready.wait();
    const bool pop_waited = pop_result.wait_for(30ms) == std::future_status::timeout;
    const bool push_waited = push_result.wait_for(30ms) == std::future_status::timeout;
    empty.close();
    full.close();
    reader.join();
    writer.join();
    check(pop_waited && push_waited && !pop_result.get() && !push_result.get());
    int value = 0;
    check(full.pop(value) && value == 7);
    check(!full.pop(value) && !full.push(11));
}

}  // namespace

int main(int argc, char** argv) {
    const std::pair<std::string_view, void (*)()> cases[] = {
        {"jitter_order", jitter_order}, {"jitter_startup_wrap", jitter_startup_wrap},
        {"jitter_overflow", jitter_overflow},
        {"rtp_restart", rtp_restart},
        {"rtcp_feedback", rtcp_feedback},
        {"rtcp_sender_report", rtcp_sender_report},
        {"rtp_pcmu_track", rtp_pcmu_track},
        {"av_sync_policy", av_sync_policy},
        {"h264_assembly", h264_assembly}, {"h264_recovery", h264_recovery},
        {"queue_close", queue_close},
    };
    if (argc == 2) {
        for (const auto& [name, run] : cases) {
            if (name == argv[1]) {
                try {
                    run();
                    return 0;
                } catch (const std::exception& error) {
                    std::cerr << name << ": " << error.what() << '\n';
                    return 1;
                }
            }
        }
    }
    std::cerr << "Expected one known test case name\n";
    return 2;
}
