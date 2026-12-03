#pragma once

#include "network/rtp_packet.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rtc::network {

// One complete H.264 access unit in Annex B form (each NAL prefixed by 00 00 00 01).
struct H264AccessUnit {
    std::vector<std::uint8_t> data;
    std::uint32_t rtp_timestamp = 0;
    bool keyframe = false;  // the AU contains an IDR slice (NAL type 5)
};

struct DepacketizerStats {
    std::uint64_t packets = 0;
    std::uint64_t access_units = 0;
    std::uint64_t dropped_access_units = 0;   // corrupt, incomplete, or non-IDR while resyncing
    std::uint64_t malformed_packets = 0;      // unsupported NAL type / truncated aggregation
    std::uint64_t sequence_gaps = 0;          // RTP packets missing between received packets
    std::uint64_t keyframe_waits = 0;         // loss events that forced a wait for an IDR
};

// Rebuilds H.264 access units from RTP payloads (RFC 6184): Single NAL unit,
// STAP-A and FU-A. The RTP marker bit terminates an access unit.
//
// Error policy: a sequence gap detected while an AU (or an FU-A fragment) is in
// progress discards the whole AU and sets a "wait for IDR" flag; if the gap is
// seen at an AU boundary, the following AU is discarded because its head may
// have been lost (a partial AU must never be emitted). AUs are not delivered
// until an AU containing an IDR arrives with SPS/PPS already delivered (either
// in that same AU or in an earlier parameter-set-only AU).
class H264Depacketizer {
public:
    // Consumes one RTP payload. Returns true when *out holds a complete, valid AU.
    // The payload pointer may be null only when size == 0.
    bool push(const RtpHeader& header, const std::uint8_t* payload, std::size_t size,
              H264AccessUnit* out);

    void reset(bool clear_stats = true);

    const DepacketizerStats& stats() const noexcept { return stats_; }
    bool waiting_for_keyframe() const noexcept { return need_keyframe_; }

private:
    void append_nal(const std::uint8_t* nal, std::size_t size);
    void mark_corrupt();
    void require_keyframe();
    void discard_access_unit();

    std::vector<std::uint8_t> access_unit_;
    std::vector<std::uint8_t> fragment_;  // FU-A NAL under reconstruction
    std::uint8_t fragment_type_ = 0;
    bool fragment_active_ = false;
    bool access_unit_corrupt_ = false;
    bool access_unit_has_idr_ = false;
    bool access_unit_has_sps_ = false;
    bool access_unit_has_pps_ = false;
    bool access_unit_has_parameter_sets_ = false;  // either SPS or PPS
    bool access_unit_has_vcl_ = false;

    bool have_sequence_ = false;
    std::uint16_t last_sequence_ = 0;
    // A gap was seen at an AU boundary: the next assembled AU is discarded because
    // its leading packet(s) may be the ones that were lost.
    bool gap_before_au_ = false;
    // SPS/PPS have actually been forwarded downstream (in an emitted AU). The
    // decoder is configured with no extradata, so an IDR lacking either one
    // cannot be decoded; an IDR only ends resync when both are known to be there.
    bool sps_delivered_ = false;
    bool pps_delivered_ = false;
    // Start in resync mode: a receiver that joins mid-stream must not forward
    // P-frames that reference parameter sets it never received. Only AUs with
    // an IDR (plus parameter-set-only AUs used to prime the decoder) pass.
    bool need_keyframe_ = true;

    DepacketizerStats stats_;
};

}  // namespace rtc::network
