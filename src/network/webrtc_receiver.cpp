#include "network/webrtc_receiver.hpp"

#include "common/bounded_queue.hpp"

#include <rtc/peerconnection.hpp>
#include <rtc/rtcpreceivingsession.hpp>
#include <rtc/track.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace rtc::network {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr int kVideoPayloadType = 96;
constexpr std::size_t kMaxAnswerBytes = 64 * 1024;
constexpr std::size_t kReceiveCapacity = 256;
constexpr std::size_t kMaxRtpBytes = 65535;

std::string env_value(const char* key) {
#ifdef _MSC_VER
    char* value = nullptr;
    if (_dupenv_s(&value, nullptr, key) != 0) {
        throw std::runtime_error("could not read ICE environment");
    }
    const std::unique_ptr<char, decltype(&std::free)> owned(value, &std::free);
#else
    const auto* value = std::getenv(key);
#endif
    return value ? value : "";
}

std::pair<std::string, std::uint16_t> parse_ice_endpoint(std::string_view url,
                                                         std::string_view scheme) {
    if (!url.starts_with(scheme)) {
        throw std::invalid_argument("invalid ICE endpoint");
    }
    url.remove_prefix(scheme.size());
    const auto separator = url.find(':');
    const auto host = url.substr(0, separator);
    if (host.empty() || host.size() > 253 ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") !=
            std::string_view::npos) {
        throw std::invalid_argument("invalid ICE host");
    }
    std::uint16_t port = 3478;
    if (separator != std::string_view::npos) {
        const auto value = url.substr(separator + 1);
        const auto* end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, port);
        if (parsed.ec != std::errc{} || parsed.ptr != end || port == 0) {
            throw std::invalid_argument("invalid ICE port");
        }
    }
    return {std::string(host), port};
}

Configuration ice_configuration(std::string& error) {
    Configuration config;
    error = "invalid RTC_WEBRTC_STUN_URL (expected stun:host[:port])";
    if (const auto stun = env_value("RTC_WEBRTC_STUN_URL"); !stun.empty()) {
        auto [host, port] = parse_ice_endpoint(stun, "stun:");
        config.iceServers.emplace_back(std::move(host), port);
    }

    error = "invalid RTC_WEBRTC_ICE_POLICY (expected all or relay)";
    const auto policy = env_value("RTC_WEBRTC_ICE_POLICY");
    if (policy == "relay") {
        config.iceTransportPolicy = TransportPolicy::Relay;
    } else if (!policy.empty() && policy != "all") {
        throw std::invalid_argument(error);
    }

    error = "TURN requires turn:host[:port], username and password";
    const auto turn = env_value("RTC_WEBRTC_TURN_URL");
    auto username = env_value("RTC_WEBRTC_TURN_USERNAME");
    auto password = env_value("RTC_WEBRTC_TURN_PASSWORD");
    if (!turn.empty()) {
        if (username.empty() || password.empty()) {
            throw std::invalid_argument(error);
        }
        auto [host, port] = parse_ice_endpoint(turn, "turn:");
        config.iceServers.emplace_back(std::move(host), port, std::move(username), std::move(password),
                                       IceServer::RelayType::TurnUdp);
    } else if (!username.empty() || !password.empty() || config.iceTransportPolicy == TransportPolicy::Relay) {
        throw std::invalid_argument(error);
    }
    return config;
}

// Keep the upstream receiver's RTP/RTCP state on its incoming media thread.
class RtcpSession final : public RtcpReceivingSession {
public:
    void incoming(message_vector& messages, const message_callback& send) override {
        RtcpReceivingSession::incoming(messages, send);
        if (keyframe_requested_.exchange(false, std::memory_order_relaxed)) {
            RtcpReceivingSession::requestKeyframe(send);
        }
    }

    bool requestKeyframe(const message_callback&) override {
        keyframe_requested_.store(true, std::memory_order_relaxed);
        return true;
    }

private:
    std::atomic<bool> keyframe_requested_ = false;
};

bool wait_until(Clock::time_point deadline, const auto& ready) {
    while (Clock::now() < deadline) {
        if (ready()) {
            return true;
        }
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + 10ms));
    }
    return false;
}

Description read_answer(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::string sdp(kMaxAnswerBytes + 1, '\0');
    input.read(sdp.data(), static_cast<std::streamsize>(sdp.size()));
    sdp.resize(static_cast<std::size_t>(input.gcount()));
    if (input.bad() || sdp.size() > kMaxAnswerBytes || !sdp.starts_with("v=0") ||
        sdp.find('\0') != std::string::npos) {
        throw std::runtime_error("invalid SDP answer");
    }
    return Description(sdp, Description::Type::Answer);
}

bool has_packetization_mode_one(std::string_view fmtp) {
    while (!fmtp.empty()) {
        const auto separator = fmtp.find(';');
        auto parameter = fmtp.substr(0, separator);
        const auto start = parameter.find_first_not_of(" \t");
        if (start != std::string_view::npos &&
            parameter.substr(start, parameter.find_last_not_of(" \t") - start + 1) ==
                "packetization-mode=1") {
            return true;
        }
        if (separator == std::string_view::npos) {
            break;
        }
        fmtp.remove_prefix(separator + 1);
    }
    return false;
}

int video_payload_type(const Description& answer) {
    if (answer.mediaCount() != 1 || !answer.iceUfrag() || !answer.icePwd() ||
        !answer.fingerprint() || answer.candidates().empty()) {
        throw std::runtime_error("incomplete SDP answer");
    }
    const auto entry = answer.media(0);
    const auto* video = std::get_if<const Description::Media*>(&entry);
    if (!video || (*video)->mid() != "video" || (*video)->type() != "video" ||
        (*video)->protocol() != "UDP/TLS/RTP/SAVPF" || (*video)->isRemoved() ||
        (*video)->direction() != Description::Direction::SendOnly) {
        throw std::runtime_error("expected one secure sendonly video track");
    }
    const auto* codec = (*video)->rtpMap(kVideoPayloadType);
    if (!(*video)->hasPayloadType(kVideoPayloadType) || !codec || codec->format != "H264" ||
        codec->clockRate != 90000 ||
        std::ranges::none_of(codec->fmtps, has_packetization_mode_one)) {
        throw std::runtime_error("answer did not negotiate H.264 packetization mode 1");
    }
    return codec->payloadType;
}

}  // namespace

struct WebRtcReceiver::Session {
    explicit Session(Configuration config) : peer(std::move(config)) {}

    PeerConnection peer;
    std::shared_ptr<Track> track;
    std::shared_ptr<BoundedQueue<binary>> packets =
        std::make_shared<BoundedQueue<binary>>(kReceiveCapacity);
    binary current_packet;
    std::vector<std::uint32_t> advertised_ssrcs;
    int payload_type = -1;
};

WebRtcReceiver::WebRtcReceiver() = default;
WebRtcReceiver::~WebRtcReceiver() { close(); }

bool WebRtcReceiver::connect(const std::filesystem::path& directory,
                             std::chrono::milliseconds timeout, std::string& error) {
    if (session_) {
        error = "WebRTC receiver is already open";
        return false;
    }
    try {
        auto config = ice_configuration(error);
        const bool relay_required = config.iceTransportPolicy == TransportPolicy::Relay;
        error = "could not create a fresh signaling directory";
        if (!std::filesystem::create_directory(directory)) {
            return false;
        }
        error = "could not start the WebRTC video offer";
        session_ = std::make_unique<Session>(std::move(config));
        auto& peer = session_->peer;
        Description::Video video("video", Description::Direction::RecvOnly);
        video.addH264Codec(kVideoPayloadType);
        session_->track = peer.addTrack(video);
        session_->track->setMediaHandler(std::make_shared<RtcpSession>());
        session_->track->onMessage(
            [queue = std::weak_ptr(session_->packets)](binary packet) {
                if (const auto packets = queue.lock();
                    packets && !packet.empty() && packet.size() <= kMaxRtpBytes) {
                    packets->push_drop_oldest(std::move(packet));
                }
            },
            nullptr);
        peer.setLocalDescription();

        const auto deadline = Clock::now() + timeout;
        error = "ICE gathering timed out";
        if (!wait_until(deadline, [&] {
                return peer.gatheringState() == PeerConnection::GatheringState::Complete;
            })) {
            throw std::runtime_error(error);
        }

        error = "could not publish SDP offer";
        const auto offer = peer.localDescription();
        if (!offer) {
            throw std::runtime_error(error);
        }
        const auto candidates = offer->candidates();
        const auto reflexive = std::ranges::count_if(candidates, [](const Candidate& candidate) {
            return candidate.type() == Candidate::Type::ServerReflexive;
        });
        const auto relayed = std::ranges::count_if(candidates, [](const Candidate& candidate) {
            return candidate.type() == Candidate::Type::Relayed;
        });
        std::cout << "[webrtc] ICE candidates=" << candidates.size()
                  << " server-reflexive=" << reflexive << " relay=" << relayed << std::endl;
        if (relay_required && relayed == 0) {
            error = "TURN did not provide a relay candidate";
            throw std::runtime_error(error);
        }
        std::ofstream output(directory / "offer.tmp", std::ios::binary);
        output << offer->generateSdp();
        output.close();
        if (!output) {
            throw std::runtime_error(error);
        }
        std::filesystem::rename(directory / "offer.tmp", directory / "offer.sdp");
        std::cout << "[webrtc] offer ready (offer.sdp)" << std::endl;

        const auto answer_path = directory / "answer.sdp";
        error = "SDP answer timed out";
        if (!wait_until(deadline, [&] { return std::filesystem::exists(answer_path); })) {
            throw std::runtime_error(error);
        }
        error = "invalid or unsupported SDP answer";
        auto answer = read_answer(answer_path);
        session_->payload_type = video_payload_type(answer);
        session_->advertised_ssrcs = std::get<Description::Media*>(answer.media(0))->getSSRCs();
        peer.setRemoteDescription(std::move(answer));
        std::cout << "[webrtc] answer accepted" << std::endl;

        error = "WebRTC connection timed out";
        if (!wait_until(deadline, [&] {
                const auto state = peer.state();
                const bool nominated = !relay_required ||
                    peer.iceState() == PeerConnection::IceState::Completed;
                return (state == PeerConnection::State::Connected && nominated) ||
                       state == PeerConnection::State::Failed ||
                       state == PeerConnection::State::Closed;
            })) {
            throw std::runtime_error(error);
        }
        error = "WebRTC connection failed";
        Candidate local;
        Candidate remote;
        if (peer.state() != PeerConnection::State::Connected ||
            !peer.getSelectedCandidatePair(&local, &remote)) {
            throw std::runtime_error(error);
        }
        if (relay_required && local.type() != Candidate::Type::Relayed) {
            error = "selected local ICE candidate is not a relay";
            throw std::runtime_error(error);
        }
        error.clear();
        std::cout << "[webrtc] ICE " << peer.iceState() << " (" << local.type() << " -> "
                  << remote.type() << "), DTLS connected, H.264 PT="
                  << session_->payload_type << std::endl;
        return true;
    } catch (const std::exception&) {
        // Peer and filesystem errors can include SDP details. Keep logs stage-specific.
    }
    close();
    return false;
}

std::span<const std::uint8_t> WebRtcReceiver::receive(std::chrono::milliseconds timeout) {
    auto& packet = session_->current_packet;
    if (!session_->packets->try_pop(packet)) {
        if (timeout.count() <= 0) {
            return {};
        }
        std::this_thread::sleep_for(timeout);
        if (!session_->packets->try_pop(packet)) {
            return {};
        }
    }
    return {reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size()};
}

bool WebRtcReceiver::accepts(std::uint8_t payload_type, std::uint32_t ssrc) const {
    const auto& advertised = session_->advertised_ssrcs;
    return payload_type == session_->payload_type &&
           (advertised.empty() || std::ranges::find(advertised, ssrc) != advertised.end());
}

bool WebRtcReceiver::disconnected() const {
    const auto state = session_->peer.state();
    return state == PeerConnection::State::Failed || state == PeerConnection::State::Closed ||
           state == PeerConnection::State::Disconnected || session_->track->isClosed();
}

void WebRtcReceiver::request_keyframe() {
    session_->track->requestKeyframe();
}

void WebRtcReceiver::close() {
    if (session_) {
        session_->packets->close();
        session_->peer.close();
        std::cout << "[webrtc] receive queue drops=" << session_->packets->dropped_count()
                  << std::endl;
        session_.reset();
        std::cout << "[webrtc] peer closed" << std::endl;
    }
}

}  // namespace rtc::network
