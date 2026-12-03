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

PcmOutput::Result PcmOutput::write(std::span<const std::int16_t> samples, bool muted,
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
    return Result::Queued;
#else
    static_cast<void>(samples);
    static_cast<void>(muted);
    error = "PCM audio playback requires Windows WaveOut";
    return Result::Error;
#endif
}

bool PcmOutput::close(std::string& error) {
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
