#include "audio/pcm_output.hpp"

#include "network/rtp_pcmu_track.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmeapi.h>
#endif

namespace rtc::audio {

struct PcmOutput::Device {
#ifdef _WIN32
    struct Buffer {
        std::array<std::int16_t, network::kMaxPcmuSamples> samples;
        WAVEHDR header{};
        std::size_t sample_count = 0;
        std::uint64_t first_sample = 0;
        std::uint32_t rtp_timestamp = 0;
        int peak = 0;
        bool pending = false;
    };

    void collect_completed(OutputStats& stats) {
        for (auto& buffer : buffers) {
            if (buffer.pending && (buffer.header.dwFlags & WHDR_DONE) != 0) {
                ++stats.completed_blocks;
                stats.completed_samples += buffer.sample_count;
                stats.completed_peak = std::max(stats.completed_peak, buffer.peak);
                buffer.pending = false;
            }
        }
    }

    HWAVEOUT handle = nullptr;
    std::array<Buffer, 6> buffers{};
    std::uint64_t submitted_samples = 0;
    UINT cursor_unit = 0;
    std::uint32_t raw_position = 0;
    std::uint64_t extended_position = 0;
#endif
};

PcmOutput::PcmOutput() = default;

PcmOutput::~PcmOutput() {
    if (device_) {
        try {
            std::string error;
            if (close(error)) {
                return;
            }
        } catch (...) {
            // Storage may still be owned by the audio driver.
        }
        static_cast<void>(device_.release());
    }
}

bool PcmOutput::open(std::string& error) {
#ifdef _WIN32
    if (device_) {
        error = "audio output is already open";
        return false;
    }
    auto device = std::make_unique<Device>();
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 1;
    format.nSamplesPerSec = network::kPcmuSampleRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 2;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    const auto result = waveOutOpen(&device->handle, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL);
    if (result != MMSYSERR_NOERROR) {
        error = "waveOutOpen failed (" + std::to_string(result) + ")";
        return false;
    }
    device_ = std::move(device);
    stats_ = {};
    for (auto& buffer : device_->buffers) {
        buffer.header.lpData = reinterpret_cast<char*>(buffer.samples.data());
        buffer.header.dwBufferLength = static_cast<DWORD>(sizeof(buffer.samples));
        const auto prepare = waveOutPrepareHeader(device_->handle, &buffer.header,
                                                   sizeof(buffer.header));
        if (prepare != MMSYSERR_NOERROR) {
            error = "waveOutPrepareHeader failed (" + std::to_string(prepare) + ")";
            return false;
        }
    }
    return true;
#else
    error = "PCM audio playback requires Windows WaveOut";
    return false;
#endif
}

PcmOutput::Result PcmOutput::write(std::span<const std::int16_t> samples,
                                   std::uint32_t rtp_timestamp, bool muted,
                                   std::string& error) {
#ifdef _WIN32
    if (!device_ || samples.empty() || samples.size() > network::kMaxPcmuSamples) {
        error = "invalid PCM block or closed audio device";
        return Result::Error;
    }
    device_->collect_completed(stats_);
    const auto slot = std::find_if(device_->buffers.begin(), device_->buffers.end(),
                                   [](const auto& buffer) { return !buffer.pending; });
    if (slot == device_->buffers.end()) {
        return Result::Full;
    }
    slot->sample_count = samples.size();
    slot->first_sample = device_->submitted_samples;
    slot->rtp_timestamp = rtp_timestamp;
    slot->peak = 0;
    if (muted) {
        std::fill_n(slot->samples.begin(), samples.size(), std::int16_t{0});
    } else {
        std::copy(samples.begin(), samples.end(), slot->samples.begin());
        for (const auto sample : samples) {
            slot->peak = std::max(slot->peak, std::abs(static_cast<int>(sample)));
        }
    }
    slot->header.dwBufferLength = static_cast<DWORD>(samples.size_bytes());
    const auto result = waveOutWrite(device_->handle, &slot->header, sizeof(slot->header));
    if (result != MMSYSERR_NOERROR) {
        error = "waveOutWrite failed (" + std::to_string(result) + ")";
        return Result::Error;
    }
    slot->pending = true;
    device_->submitted_samples += samples.size();
    return Result::Queued;
#else
    static_cast<void>(samples);
    static_cast<void>(rtp_timestamp);
    static_cast<void>(muted);
    error = "PCM audio playback requires Windows WaveOut";
    return Result::Error;
#endif
}

std::optional<std::uint32_t> PcmOutput::playback_timestamp() {
#ifdef _WIN32
    if (!device_ || device_->submitted_samples == 0) {
        return std::nullopt;
    }
    MMTIME position{};
    position.wType = TIME_SAMPLES;
    if (waveOutGetPosition(device_->handle, &position, sizeof(position)) != MMSYSERR_NOERROR) {
        return std::nullopt;
    }
    std::uint32_t raw = 0;
    switch (position.wType) {
        case TIME_SAMPLES: raw = position.u.sample; break;
        case TIME_BYTES: raw = position.u.cb; break;
        case TIME_MS: raw = position.u.ms; break;
        default: return std::nullopt;
    }
    if (device_->cursor_unit == 0) {
        device_->cursor_unit = position.wType;
        device_->raw_position = raw;
        device_->extended_position = raw;
    }
    if (device_->cursor_unit != position.wType) {
        return std::nullopt;
    }
    const auto change = static_cast<std::int32_t>(raw - device_->raw_position);
    if (change >= 0) {
        device_->raw_position = raw;
        device_->extended_position += static_cast<std::uint32_t>(change);
    }
    auto cursor = device_->extended_position;
    if (position.wType == TIME_BYTES) {
        cursor /= sizeof(std::int16_t);
    } else if (position.wType == TIME_MS) {
        cursor *= network::kPcmuSampleRate / 1000;
    }
    for (const auto& buffer : device_->buffers) {
        if (cursor >= buffer.first_sample && cursor - buffer.first_sample < buffer.sample_count) {
            return buffer.rtp_timestamp + static_cast<std::uint32_t>(cursor - buffer.first_sample);
        }
    }
#endif
    return std::nullopt;
}

bool PcmOutput::reset(std::string& error) {
#ifdef _WIN32
    if (!device_) {
        return true;
    }
    device_->collect_completed(stats_);
    const auto reset = waveOutReset(device_->handle);
    if (reset != MMSYSERR_NOERROR) {
        error = "waveOutReset failed (" + std::to_string(reset) + ")";
        return false;
    }
    for (auto& buffer : device_->buffers) {
        if (buffer.pending) {
            ++stats_.cancelled_blocks;
            buffer.pending = false;
        }
        buffer.sample_count = 0;
    }
    device_->submitted_samples = 0;
    device_->cursor_unit = 0;
#else
    static_cast<void>(error);
#endif
    return true;
}

bool PcmOutput::close(std::string& error) {
#ifdef _WIN32
    if (!device_) {
        return true;
    }
    if (!reset(error)) {
        return false;
    }
    for (auto& buffer : device_->buffers) {
        if ((buffer.header.dwFlags & WHDR_PREPARED) != 0) {
            const auto unprepare = waveOutUnprepareHeader(device_->handle, &buffer.header,
                                                         sizeof(buffer.header));
            if (unprepare != MMSYSERR_NOERROR) {
                error = "waveOutUnprepareHeader failed (" + std::to_string(unprepare) + ")";
                return false;
            }
        }
    }
    const auto result = waveOutClose(device_->handle);
    if (result != MMSYSERR_NOERROR) {
        error = "waveOutClose failed (" + std::to_string(result) + ")";
        return false;
    }
    device_.reset();
#else
    static_cast<void>(error);
#endif
    return true;
}

}  // namespace rtc::audio
