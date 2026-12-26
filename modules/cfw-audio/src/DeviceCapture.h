#pragma once

// What a capture backend does between the hardware and the application's
// callback, the reverse of DeviceRender.h: read the device's sample format,
// mix its channels to stereo, bring it to 48 kHz, and keep the stream
// continuous in time. No OS calls, and the clock is passed in, so all of it
// is tested without hardware.
//
// A backend calls begin() when recording starts, packet() for what the
// device delivers, and idle() whenever it looked and there was nothing.
// configure() allocates; the rest does not.

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <vector>

#include "DeviceRender.h" // DeviceSampleFormat
#include "cfw/audio/AudioCapture.h"
#include "cfw/audio/Resampler.h"

namespace cfw::detail {

class DeviceCapturer {
public:
    // No packet for this long: the device has nothing to say, and the time
    // since is filled with silence, all but the last kIdleMargin of it (a
    // packet that is on its way still finds its place).
    static constexpr Duration kIdleAfter = std::chrono::milliseconds(100);
    static constexpr Duration kIdleMargin = std::chrono::milliseconds(30);
    // A packet this much later than the stream's end follows lost sound.
    // Device timestamps jitter, so less than that is not a hole...
    static constexpr Duration kJitter = std::chrono::milliseconds(30);
    // ...unless the device says it is, or silence was just filled in.
    static constexpr Duration kExact = std::chrono::milliseconds(2);
    // Longer holes are jumped over, not filled.
    static constexpr Duration kLongestFill = std::chrono::seconds(2);

    explicit DeviceCapturer(const AudioCaptureCallback &callback) : m_callback(callback) {}

    // The device's own format; `channelMask` is the WAVEFORMATEXTENSIBLE
    // speaker mask, 0 when unknown. While recording this is a change of
    // device: the stream goes on from where the last one ended.
    void configure(int deviceRate, int deviceChannels, DeviceSampleFormat format, std::uint32_t channelMask = 0) {
        if (m_resampler) {
            // What sat in the old converter is given up and its place filled.
            m_end = outputTime(m_pending);
            m_arrivalEnd = std::min(m_arrivalEnd, m_end);
        }
        m_rate = deviceRate;
        m_channels = deviceChannels;
        m_format = format;
        m_resampler = std::make_unique<StreamResampler>(2, deviceRate, AudioCapture::kSampleRate, kBlock);
        m_input.assign((std::size_t(kBlock) + std::size_t(deviceRate / AudioCapture::kSampleRate) + 8) * 2, 0.0f);
        m_output.assign(std::size_t(kBlock) * 2, 0.0f);
        m_pending = 0;
        m_phase = 0.0;
        m_placeExactly = true;
        chooseGains(channelMask);
    }

    [[nodiscard]] int deviceRate() const noexcept { return m_rate; }
    [[nodiscard]] std::size_t frameBytes() const noexcept { return bytesPerSample(m_format) * std::size_t(m_channels); }

    // Recording starts: the first frame delivered is the one heard at `now`.
    void begin(TimePoint now) noexcept {
        m_end = now;
        m_arrival = now;
        m_arrivalEnd = now;
        m_placeExactly = true;
        restartConverter();
    }

    // `frames` device frames, the first of them heard at `time` (nothing when
    // the device cannot say). Null `data` is silence. `afterLoss` is the
    // device's own word that sound was lost before this packet.
    void packet(const void *data, int frames, std::optional<TimePoint> time, bool afterLoss, TimePoint now) noexcept {
        const auto *from = static_cast<const std::uint8_t *>(data);
        m_arrival = now;
        // A time that cannot be true is no time: the packet simply follows.
        if (time && (*time > now + std::chrono::milliseconds(100) || *time < now - std::chrono::seconds(1))) {
            time.reset();
        }
        if (time) {
            const Duration ahead = *time - m_end;
            if (ahead > (m_placeExactly || afterLoss ? kExact : kJitter)) {
                advance(ahead);
            } else if (m_placeExactly && ahead < -kExact) {
                // From before the recording started, or already covered by silence.
                const int covered = int(std::min<std::int64_t>(toFrames(-ahead), frames));
                if (from) {
                    from += std::size_t(covered) * frameBytes();
                }
                frames -= covered;
            } else {
                // Follow the device's clock slowly, so its jitter averages out.
                constexpr Duration kStep = std::chrono::microseconds(100);
                m_end += m_placeExactly ? ahead : std::clamp(Duration(ahead / 64), -kStep, kStep);
            }
        }
        if (frames > 0) {
            m_placeExactly = false;
            feed(from, frames);
        }
        m_arrivalEnd = m_end;
    }

    // The device had nothing.
    void idle(TimePoint now) noexcept {
        const Duration quiet = now - m_arrival;
        if (quiet < kIdleAfter) {
            return;
        }
        // Measured from the last packet, so a device whose sound arrives late
        // stays as late as it was.
        const Duration missing = m_arrivalEnd + quiet - kIdleMargin - m_end;
        if (missing > Duration::zero()) {
            advance(missing);
            m_placeExactly = true;
        }
    }

private:
    static constexpr int kBlock = 1024;

    [[nodiscard]] Duration toDuration(std::int64_t frames) const noexcept {
        return std::chrono::duration_cast<Duration>(std::chrono::nanoseconds(frames * 1000000000 / m_rate));
    }
    [[nodiscard]] std::int64_t toFrames(Duration length) const noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(length).count() * m_rate / 1000000000;
    }

    void restartConverter() noexcept {
        m_pending = 0;
        m_phase = 0.0;
        m_resampler->reset();
    }

    // When the next converted frame was heard, with `left` frames of m_input
    // still to convert: the converter is m_phase past their first and its
    // filter's delay behind.
    [[nodiscard]] TimePoint outputTime(int left) const noexcept {
        const double frames = double(left + m_resampler->delayFrames()) - m_phase;
        return m_end - std::chrono::duration_cast<Duration>(std::chrono::nanoseconds(std::llround(frames * 1e9 / m_rate)));
    }

    // Moves the stream's end `length` on: with silence, or by jumping.
    void advance(Duration length) noexcept {
        if (length > kLongestFill) {
            m_end += length;
            restartConverter();
            return;
        }
        feed(nullptr, int(toFrames(length)));
    }

    void feed(const std::uint8_t *from, int frames) noexcept {
        while (frames > 0) {
            const int block = std::min(frames, kBlock);
            float *to = m_input.data() + std::size_t(m_pending) * 2;
            if (from) {
                toStereo(from, to, block);
                from += std::size_t(block) * frameBytes();
            } else {
                std::fill_n(to, std::size_t(block) * 2, 0.0f);
            }
            m_pending += block;
            m_end += toDuration(block);
            frames -= block;
            deliver();
        }
    }

    // Converts and hands over all that m_input is enough for.
    void deliver() noexcept {
        int used = 0;
        for (;;) {
            const int left = m_pending - used;
            int block = int(std::min<std::int64_t>(std::int64_t(left) * AudioCapture::kSampleRate / m_rate + 2, kBlock));
            while (block > 0 && m_resampler->inputFramesFor(block) > left) {
                --block;
            }
            if (block <= 0) {
                break;
            }
            const int needed = m_resampler->inputFramesFor(block);
            m_resampler->process(m_input.data() + std::size_t(used) * 2, m_output.data(), block);
            m_callback(m_output.data(), block, outputTime(left));
            m_phase += double(block) * m_rate / AudioCapture::kSampleRate - needed;
            used += needed;
        }
        m_pending -= used;
        std::copy_n(m_input.data() + std::size_t(used) * 2, std::size_t(m_pending) * 2, m_input.data());
    }

    void toStereo(const std::uint8_t *from, float *to, int frames) const noexcept {
        const std::size_t sample = bytesPerSample(m_format);
        for (int i = 0; i < frames; ++i) {
            float left = 0.0f;
            float right = 0.0f;
            for (const Gain &gain : m_gains) {
                const float value = get(from);
                left += value * gain.left;
                right += value * gain.right;
                from += sample;
            }
            to[i * 2] = left;
            to[i * 2 + 1] = right;
        }
    }

    [[nodiscard]] float get(const std::uint8_t *from) const noexcept {
        if (m_format == DeviceSampleFormat::Float32) {
            float value;
            std::memcpy(&value, from, sizeof value);
            // No sound is this loud: whatever a driver hands over, the
            // application gets numbers, also after mixing.
            return std::abs(value) < 1e6f ? value : 0.0f;
        }
        if (m_format == DeviceSampleFormat::Int16) {
            std::int16_t value;
            std::memcpy(&value, from, sizeof value);
            return float(value) / 32768.0f;
        }
        if (m_format == DeviceSampleFormat::Int32) {
            std::int32_t value;
            std::memcpy(&value, from, sizeof value);
            return float(double(value) / 2147483648.0);
        }
        const std::uint32_t bits = std::uint32_t(from[0]) << 8 | std::uint32_t(from[1]) << 16 | std::uint32_t(from[2]) << 24;
        return float(double(std::int32_t(bits)) / 2147483648.0);
    }

    // How much of each device channel goes left and right.
    void chooseGains(std::uint32_t mask) {
        m_gains.assign(std::size_t(m_channels), Gain{});
        if (m_channels == 1) {
            m_gains[0] = {1.0f, 1.0f};
            return;
        }
        if (std::popcount(mask) != m_channels || (mask & 3u) != 3u) {
            // Not a speaker layout (a microphone array, an interface's
            // inputs): the first two channels.
            m_gains[0] = {1.0f, 0.0f};
            m_gains[1] = {0.0f, 1.0f};
            return;
        }
        constexpr float k = 0.70710678f;
        // In the mask's bit order, which is the order of the channels.
        constexpr Gain kSpeakers[] = {
            {1.0f, 0.0f}, {0.0f, 1.0f}, {k, k}, {0.0f, 0.0f}, // front left, right, centre, LFE
            {k, 0.0f},    {0.0f, k},    {k, 0.0f}, {0.0f, k}, // back left, right, front left and right of centre
            {0.5f, 0.5f}, {k, 0.0f},    {0.0f, k},            // back centre, side left, right
            {0.5f, 0.5f},                                     // top centre
            {0.5f, 0.0f}, {0.5f, 0.5f}, {0.0f, 0.5f},         // top front left, centre, right
            {0.5f, 0.0f}, {0.5f, 0.5f}, {0.0f, 0.5f},         // top back left, centre, right
        };
        std::size_t channel = 0;
        for (std::size_t bit = 0; bit < 32; ++bit) {
            if (mask >> bit & 1u) {
                m_gains[channel++] = bit < std::size(kSpeakers) ? kSpeakers[bit] : Gain{};
            }
        }
    }

    struct Gain {
        float left = 0.0f;
        float right = 0.0f;
    };

    const AudioCaptureCallback &m_callback;
    int m_rate = AudioCapture::kSampleRate;
    int m_channels = 2;
    DeviceSampleFormat m_format = DeviceSampleFormat::Float32;
    std::vector<Gain> m_gains; // one for each device channel
    std::unique_ptr<StreamResampler> m_resampler;
    std::vector<float> m_input;  // stereo at the device's rate, not yet converted
    int m_pending = 0;           // frames in m_input
    double m_phase = 0.0;        // the converter's position past the frames it has taken
    std::vector<float> m_output; // for the callback

    TimePoint m_end{};        // when the last frame fed was heard
    TimePoint m_arrival{};    // when the last packet came
    TimePoint m_arrivalEnd{}; // m_end at that moment
    bool m_placeExactly = true; // nothing real precedes the next packet: put it where its time says
};

} // namespace cfw::detail
