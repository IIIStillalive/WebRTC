#include "network/webrtc_receiver.hpp"

#include <rtc/peerconnection.hpp>
#include <rtc/rtcpreceivingsession.hpp>
#include <rtc/track.hpp>

#include <algorithm>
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
    PeerConnection peer;
    std::shared_ptr<Track> track;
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
    error = "could not create a fresh signaling directory";
    try {
        if (!std::filesystem::create_directory(directory)) {
            return false;
        }
        error = "could not start the WebRTC video offer";
        session_ = std::make_unique<Session>();
        auto& peer = session_->peer;
        Description::Video video("video", Description::Direction::RecvOnly);
        video.addH264Codec(kVideoPayloadType);
        session_->track = peer.addTrack(video);
        session_->track->setMediaHandler(std::make_shared<RtcpReceivingSession>());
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
        peer.setRemoteDescription(std::move(answer));

        error = "WebRTC connection timed out";
        if (!wait_until(deadline, [&] {
                const auto state = peer.state();
                return state == PeerConnection::State::Connected ||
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

void WebRtcReceiver::close() {
    if (session_) {
        session_->peer.close();
        session_.reset();
        std::cout << "[webrtc] peer closed" << std::endl;
    }
}

}  // namespace rtc::network
