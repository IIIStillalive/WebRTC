#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace rtc::network {

class WebRtcReceiver {
public:
    WebRtcReceiver();
    ~WebRtcReceiver();
    WebRtcReceiver(const WebRtcReceiver&) = delete;
    WebRtcReceiver& operator=(const WebRtcReceiver&) = delete;

    // Creates a fresh signaling directory and waits for a complete SDP answer.
    // Call once per receiver, before starting the playback worker.
    bool connect(const std::filesystem::path& directory, std::chrono::milliseconds timeout,
                 std::string& error);
    // Receive and feedback run on the RTP worker. Close after joining it.
    // The returned view is valid until the next receive or close.
    std::span<const std::uint8_t> receive(std::chrono::milliseconds timeout);
    bool accepts(std::uint8_t payload_type, std::uint32_t ssrc) const;
    bool disconnected() const;
    void request_keyframe();
    void close();

private:
    struct Session;
    std::unique_ptr<Session> session_;
};

}  // namespace rtc::network
