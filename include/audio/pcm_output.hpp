#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace rtc::audio {

struct OutputStats {
    std::uint64_t completed_blocks = 0;
    std::uint64_t completed_samples = 0;
    std::uint64_t cancelled_blocks = 0;
    int completed_peak = 0;
};

// Bounded 8 kHz mono PCM playback. All calls belong to one worker.
class PcmOutput {
public:
    enum class Result { Queued, Full, Error };
    PcmOutput();
    ~PcmOutput();
    PcmOutput(const PcmOutput&) = delete;
    PcmOutput& operator=(const PcmOutput&) = delete;

    bool open(std::string& error);
    Result write(std::span<const std::int16_t> samples, std::uint32_t rtp_timestamp,
                 bool muted, std::string& error);
    std::optional<std::uint32_t> playback_timestamp();
    bool reset(std::string& error);
    bool close(std::string& error);
    const OutputStats& stats() const noexcept { return stats_; }

private:
    struct Device;
    std::unique_ptr<Device> device_;
    OutputStats stats_;
};

}  // namespace rtc::audio
