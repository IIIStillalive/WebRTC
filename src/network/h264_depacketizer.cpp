#include "network/h264_depacketizer.hpp"

#include <utility>

namespace rtc::network {

namespace {

constexpr std::uint8_t kNalTypeMask = 0x1F;
constexpr std::uint8_t kNalTypeStapA = 24;
constexpr std::uint8_t kNalTypeFuA = 28;
constexpr std::uint8_t kNalTypeIdr = 5;
constexpr std::uint8_t kNalTypeSps = 7;
constexpr std::uint8_t kNalTypePps = 8;
constexpr std::uint8_t kFuStartBit = 0x80;
constexpr std::uint8_t kFuEndBit = 0x40;
constexpr std::uint8_t kStartCode[4] = {0x00, 0x00, 0x00, 0x01};
// Caps for sender-controlled buffers. A stream without markers (or with an
// endless FU-A fragment) must not be able to grow the receiver without bound.
constexpr std::size_t kMaxAccessUnitBytes = 8u * 1024u * 1024u;
constexpr std::size_t kMaxFragmentBytes = 4u * 1024u * 1024u;

std::uint16_t read_u16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8) |
                                      static_cast<std::uint16_t>(data[1]));
}

}  // namespace

void H264Depacketizer::reset(bool clear_stats) {
    discard_access_unit();
    have_sequence_ = false;
    last_sequence_ = 0;
    gap_before_au_ = false;
    sps_delivered_ = false;
    pps_delivered_ = false;
    need_keyframe_ = true;
    if (clear_stats) {
        stats_ = DepacketizerStats{};
    }
}

void H264Depacketizer::mark_corrupt() {
    access_unit_corrupt_ = true;
    fragment_.clear();
    fragment_active_ = false;
}

void H264Depacketizer::require_keyframe() {
    if (!need_keyframe_) {
        need_keyframe_ = true;
        stats_.keyframe_waits++;
    }
}

void H264Depacketizer::discard_access_unit() {
    access_unit_.clear();
    fragment_.clear();
    fragment_active_ = false;
    fragment_type_ = 0;
    access_unit_corrupt_ = false;
    access_unit_has_idr_ = false;
    access_unit_has_sps_ = false;
    access_unit_has_pps_ = false;
    access_unit_has_parameter_sets_ = false;
    access_unit_has_vcl_ = false;
}

void H264Depacketizer::append_nal(const std::uint8_t* nal, std::size_t size) {
    if (access_unit_corrupt_) {
        return;
    }
    if (nal == nullptr || size == 0 ||
        size > kMaxAccessUnitBytes ||
        access_unit_.size() + sizeof(kStartCode) + size > kMaxAccessUnitBytes) {
        stats_.malformed_packets++;
        mark_corrupt();
        require_keyframe();
        return;
    }
    access_unit_.insert(access_unit_.end(), kStartCode, kStartCode + sizeof(kStartCode));
    access_unit_.insert(access_unit_.end(), nal, nal + size);
    const std::uint8_t nal_type = nal[0] & kNalTypeMask;
    if (nal_type >= 1 && nal_type <= kNalTypeIdr) {
        access_unit_has_vcl_ = true;  // any slice, including IDR
    }
    if (nal_type == kNalTypeIdr) {
        access_unit_has_idr_ = true;
    }
    if (nal_type == kNalTypeSps) {
        access_unit_has_sps_ = true;
        access_unit_has_parameter_sets_ = true;
    } else if (nal_type == kNalTypePps) {
        access_unit_has_pps_ = true;
        access_unit_has_parameter_sets_ = true;
    }
}

bool H264Depacketizer::push(const RtpHeader& header, const std::uint8_t* payload,
                            std::size_t size, H264AccessUnit* out) {
    if (out == nullptr) {
        return false;
    }
    out->data.clear();
    out->keyframe = false;
    out->rtp_timestamp = header.timestamp;

    if (payload == nullptr && size != 0) {
        stats_.malformed_packets++;
        return false;
    }
    stats_.packets++;

    // JitterBuffer normally removes duplicates; keep a local guard so the
    // depacketizer is safe when fed directly (unit tests, other senders).
    if (have_sequence_ && header.sequence == last_sequence_) {
        return false;
    }

    if (have_sequence_) {
        const std::uint16_t expected = static_cast<std::uint16_t>(last_sequence_ + 1);
        if (header.sequence != expected) {
            stats_.sequence_gaps++;
            // A gap while an AU is being assembled means this AU lost data.
            // A gap at an AU boundary is ambiguous: it may be a whole-AU loss,
            // or the head of the AU that is about to start. The next AU is
            // therefore assembled but discarded at its marker (see below).
            if (fragment_active_ || !access_unit_.empty() || access_unit_corrupt_) {
                mark_corrupt();
                require_keyframe();
            } else {
                gap_before_au_ = true;
                require_keyframe();
            }
        }
    }
    have_sequence_ = true;
    last_sequence_ = header.sequence;

    if (payload == nullptr || size == 0) {
        stats_.malformed_packets++;
        mark_corrupt();
        require_keyframe();
    } else {
        const std::uint8_t nal_header = payload[0];
        const std::uint8_t nal_type = nal_header & kNalTypeMask;

        if (nal_type >= 1 && nal_type <= 23) {
            append_nal(payload, size);
        } else if (nal_type == kNalTypeStapA) {
            bool ok = size > 1;
            std::size_t offset = 1;
            while (offset + 2 <= size) {
                const std::uint16_t nal_size = read_u16(payload + offset);
                offset += 2;
                if (nal_size == 0 || nal_size > size - offset) {
                    ok = false;
                    break;
                }
                // STAP-A aggregates single NAL units only (RFC 6184 5.8.1):
                // nested aggregation/fragmentation types are invalid here.
                const std::uint8_t inner_type = payload[offset] & kNalTypeMask;
                if (inner_type < 1 || inner_type >= kNalTypeStapA) {
                    ok = false;
                    break;
                }
                append_nal(payload + offset, nal_size);
                offset += nal_size;
            }
            if (!ok || offset != size) {
                stats_.malformed_packets++;
                mark_corrupt();
                require_keyframe();
            }
        } else if (nal_type == kNalTypeFuA) {
            if (size < 2) {
                stats_.malformed_packets++;
                mark_corrupt();
                require_keyframe();
            } else {
                const std::uint8_t fu_header = payload[1];
                const bool start = (fu_header & kFuStartBit) != 0;
                const bool end = (fu_header & kFuEndBit) != 0;
                const std::uint8_t fu_type = fu_header & kNalTypeMask;
                const bool matching_fragment = fragment_active_ && fragment_type_ == fu_type;

                if (fu_type < 1 || fu_type >= kNalTypeStapA) {
                    // A fragment of an aggregation/reserved type is not a valid
                    // media NAL unit; do not hand it to the decoder as one.
                    stats_.malformed_packets++;
                    mark_corrupt();
                    require_keyframe();
                } else if (start) {
                    // Starting a new fragment drops any unfinished previous one.
                    if (fragment_active_) {
                        stats_.malformed_packets++;
                        mark_corrupt();
                        require_keyframe();
                    }
                    // Reconstruct the NAL header: FU indicator F/NRI + FU header type.
                    fragment_.clear();
                    fragment_.push_back(static_cast<std::uint8_t>((nal_header & 0xE0) | fu_type));
                    fragment_.insert(fragment_.end(), payload + 2, payload + size);
                    fragment_active_ = true;
                    fragment_type_ = fu_type;
                    if (end) {  // start+end in one packet is invalid
                        stats_.malformed_packets++;
                        mark_corrupt();
                        require_keyframe();
                    }
                } else if (!matching_fragment) {
                    // Continuations of an already-corrupt AU arrive as expected
                    // after a loss; do not count them as malformed input.
                    if (!access_unit_corrupt_) {
                        stats_.malformed_packets++;
                        mark_corrupt();
                        require_keyframe();
                    }
                } else {
                    const std::size_t extra = size - 2;
                    if (fragment_.size() + extra > kMaxFragmentBytes) {
                        stats_.malformed_packets++;
                        mark_corrupt();
                        require_keyframe();
                    } else {
                        fragment_.insert(fragment_.end(), payload + 2, payload + size);
                        if (end) {
                            append_nal(fragment_.data(), fragment_.size());
                            fragment_.clear();
                            fragment_active_ = false;
                            fragment_type_ = 0;
                        }
                    }
                }
            }
        } else {
            // STAP-B / MTAP / FU-B are not used by the supported senders.
            stats_.malformed_packets++;
            mark_corrupt();
            require_keyframe();
        }
    }

    if (!header.marker) {
        return false;
    }

    if (fragment_active_) {
        // The RTP marker arrived before the FU-A end fragment: incomplete AU.
        stats_.malformed_packets++;
        mark_corrupt();
        require_keyframe();
    }

    if (gap_before_au_) {
        // A sequence gap at the AU boundary means the head of this AU may have
        // been lost. The remaining packets can still end at the marker and look
        // complete, so discard this AU instead of emitting a partial frame.
        // The next AU starts from a known sequence and is accepted normally.
        gap_before_au_ = false;
        mark_corrupt();
    }

    if (access_unit_corrupt_ || access_unit_.empty()) {
        stats_.dropped_access_units++;
        discard_access_unit();
        return false;
    }
    if (need_keyframe_) {
        // Parameter-set-only AUs prime the decoder without resuming playback;
        // every AU that contains a slice must wait for an IDR whose parameter
        // sets are known to reach the decoder (same AU or an earlier one).
        const bool parameter_sets_only =
            access_unit_has_parameter_sets_ && !access_unit_has_vcl_;
        const bool parameter_sets_known =
            (sps_delivered_ || access_unit_has_sps_) &&
            (pps_delivered_ || access_unit_has_pps_);
        const bool decodable_idr = access_unit_has_idr_ && parameter_sets_known;
        if (!parameter_sets_only && !decodable_idr) {
            stats_.dropped_access_units++;
            discard_access_unit();
            return false;
        }
    }

    out->data = std::move(access_unit_);
    out->keyframe = access_unit_has_idr_;
    out->rtp_timestamp = header.timestamp;
    stats_.access_units++;
    if (out->keyframe) {
        need_keyframe_ = false;
    }
    if (access_unit_has_sps_) {
        sps_delivered_ = true;
    }
    if (access_unit_has_pps_) {
        pps_delivered_ = true;
    }
    discard_access_unit();
    return true;
}

}  // namespace rtc::network
