// Capture, without hardware: DeviceCapturer is given what devices deliver -
// their formats and channel layouts, holes, lost packets, jittery and
// nonsensical times, a change of device - on a clock the test sets, checking
// every sample and time that comes out. And, where the machine has them, the
// real output and microphone are opened, recorded and thrown away.

#include "cfw/audio/AudioCapture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <numbers>
#include <optional>
#include <thread>
#include <vector>

#include "../src/DeviceCapture.h"
#include "cfw/test/Check.h"

using namespace cfw;
using namespace std::chrono_literals;
using cfw::detail::DeviceCapturer;
using cfw::detail::DeviceSampleFormat;
using cfw::test::check;
using cfw::test::checkEqual;
using cfw::test::checkNear;

namespace {

constexpr double kTwoPi = 2.0 * std::numbers::pi;
const TimePoint kStart = TimePoint{} + 1h;

// Everything the callback got, and whether each block's time follows on from
// the one before.
struct Recording {
    std::vector<float> samples;
    std::vector<TimePoint> times; // of each block
    std::vector<std::size_t> at;  // its first frame
    bool badBlock = false;
    AudioCaptureCallback callback = [this](const float *stereo, int frames, TimePoint time) {
        badBlock = badBlock || !stereo || frames < 1 || frames > AudioCapture::kMaxCallbackFrames;
        times.push_back(time);
        at.push_back(samples.size() / 2);
        samples.insert(samples.end(), stereo, stereo + frames * 2);
    };

    [[nodiscard]] std::size_t frames() const { return samples.size() / 2; }
    [[nodiscard]] float left(std::size_t frame) const { return samples[frame * 2]; }
    [[nodiscard]] float right(std::size_t frame) const { return samples[frame * 2 + 1]; }
    // The largest difference, in ms, between a block's time and its place in
    // the recording: 0 when the frames keep pace with the clock.
    [[nodiscard]] double worstDrift() const {
        double worst = 0.0;
        for (std::size_t i = 0; i < times.size(); ++i) {
            worst = std::max(worst, std::abs(toMilliseconds(times[i] - kStart) - double(at[i]) / 48.0));
        }
        return worst;
    }
};

std::vector<float> constant(int frames, float value) { return std::vector<float>(std::size_t(frames) * 2, value); }

// 48 kHz stereo float needs no conversion: what goes in comes out.
void passesSoundThrough() {
    Recording got;
    DeviceCapturer capturer(got.callback);
    capturer.configure(48000, 2, DeviceSampleFormat::Float32);
    capturer.begin(kStart);
    std::vector<float> sent;
    TimePoint time = kStart;
    for (int i = 0; i < 100; ++i) {
        std::vector<float> packet(480 * 2);
        for (std::size_t k = 0; k < packet.size(); ++k) {
            packet[k] = float((sent.size() + k) % 1999) / 2000.0f;
        }
        capturer.packet(packet.data(), 480, time, i == 0, time + 12ms);
        sent.insert(sent.end(), packet.begin(), packet.end());
        time += 10ms;
        capturer.idle(time + 5ms); // the thread looks more often than packets come
    }
    check(got.samples == sent, "every sample arrives, once and unchanged");
    check(got.worstDrift() < 0.001, "each block carries the time its first frame was heard");
    // A packet larger than the converter's block.
    const std::vector<float> large = constant(9600, 0.5f);
    capturer.packet(large.data(), 9600, time, false, time + 200ms);
    checkEqual(got.frames(), std::size_t(48000 + 9600), "a large packet arrives whole");
    check(!got.badBlock, "in blocks within the promised size");
}

// A tone at the device's rate comes out as the same tone at 48 kHz, and at
// the time it was heard: the converter's own delay is accounted for.
void convertsTheRate() {
    for (const int rate : {8000, 16000, 44100, 96000, 192000}) {
        Recording got;
        DeviceCapturer capturer(got.callback);
        capturer.configure(rate, 1, DeviceSampleFormat::Int16);
        capturer.begin(kStart);
        const int packet = rate / 100;
        std::vector<std::int16_t> mono(static_cast<std::size_t>(packet));
        for (int i = 0; i < 100; ++i) {
            for (int k = 0; k < packet; ++k) {
                mono[std::size_t(k)] = std::int16_t(std::lround(16384.0 * std::sin(kTwoPi * 500.0 * (i * packet + k) / rate)));
            }
            const TimePoint time = kStart + i * 10ms;
            capturer.packet(mono.data(), packet, time, false, time + 10ms);
        }
        checkNear(double(got.frames()), 48000.0, 30.0, "a second of device sound is a second at 48 kHz");
        double worst = 0.0;
        double sides = 0.0;
        for (std::size_t block = 0; block < got.times.size(); ++block) {
            const std::size_t end = block + 1 < got.at.size() ? got.at[block + 1] : got.frames();
            for (std::size_t frame = std::max(got.at[block], std::size_t(1000)); frame < end; ++frame) {
                const double t = toSeconds(got.times[block] - kStart) + double(frame - got.at[block]) / 48000.0;
                worst = std::max(worst, std::abs(double(got.left(frame)) - 0.5 * std::sin(kTwoPi * 500.0 * t)));
                sides = std::max(sides, std::abs(double(got.left(frame) - got.right(frame))));
            }
        }
        // Two microseconds off would be 0.003 already.
        check(worst < 3e-3, "the tone is where the block's time says");
        if (!(worst < 3e-3)) {
            std::printf("      %d Hz: largest difference %g\n", rate, worst);
        }
        check(sides == 0.0, "a mono microphone is on both sides");
    }
}

void readsEveryFormat() {
    const auto one = [](const void *data, int channels, DeviceSampleFormat format, std::uint32_t mask = 0) {
        Recording got;
        DeviceCapturer capturer(got.callback);
        capturer.configure(48000, channels, format, mask);
        capturer.begin(kStart);
        capturer.packet(data, 1, kStart, false, kStart);
        return got.samples;
    };
    const std::int16_t int16[2] = {-32768, 16384};
    check(one(int16, 2, DeviceSampleFormat::Int16) == std::vector<float>({-1.0f, 0.5f}), "16-bit");
    const std::uint8_t int24[6] = {0x00, 0x00, 0x80, 0x00, 0x00, 0x40};
    check(one(int24, 2, DeviceSampleFormat::Int24) == std::vector<float>({-1.0f, 0.5f}), "24-bit in three bytes");
    const std::int32_t int32[2] = {std::numeric_limits<std::int32_t>::min(), 1 << 30};
    check(one(int32, 2, DeviceSampleFormat::Int32) == std::vector<float>({-1.0f, 0.5f}), "32-bit");
    const float bad[2] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()};
    check(one(bad, 2, DeviceSampleFormat::Float32) == std::vector<float>({0.0f, 0.0f}), "what is not a number is silence");

    // 5.1: front left, front right, centre, LFE, back left, back right.
    constexpr std::uint32_t k51 = 0x3F;
    const auto speaker = [&](std::size_t channel) {
        float frame[6] = {};
        frame[channel] = 1.0f;
        return one(frame, 6, DeviceSampleFormat::Float32, k51);
    };
    constexpr float k = 0.70710678f;
    check(speaker(0) == std::vector<float>({1.0f, 0.0f}), "5.1: front left");
    check(speaker(1) == std::vector<float>({0.0f, 1.0f}), "front right");
    check(speaker(2) == std::vector<float>({k, k}), "the centre, where the dialogue is, goes to both sides");
    check(speaker(3) == std::vector<float>({0.0f, 0.0f}), "the subwoofer is left out");
    check(speaker(4) == std::vector<float>({k, 0.0f}), "back left");
    check(speaker(5) == std::vector<float>({0.0f, k}), "back right");
    // 7.1 with side speakers: the sides come after the backs.
    const float side[8] = {0, 0, 0, 0, 0, 0, 1.0f, 0};
    check(one(side, 8, DeviceSampleFormat::Float32, 0x63F) == std::vector<float>({k, 0.0f}), "7.1: side left");
    // A microphone array has no speaker layout.
    const float array[4] = {0.25f, 0.5f, 1.0f, 1.0f};
    check(one(array, 4, DeviceSampleFormat::Float32) == std::vector<float>({0.25f, 0.5f}),
          "without a layout, the first two channels");
}

// A loopback says nothing while nothing plays.
void fillsSilence() {
    Recording got;
    DeviceCapturer capturer(got.callback);
    capturer.configure(48000, 2, DeviceSampleFormat::Float32);
    capturer.begin(kStart);
    for (Duration t = 0ms; t < 1000ms; t += 10ms) {
        capturer.idle(kStart + t);
    }
    check(got.frames() > 48 * 900 && got.frames() < 48 * 1000, "silence keeps pace with the clock");
    check(std::all_of(got.samples.begin(), got.samples.end(), [](float s) { return s == 0.0f; }), "and is silent");
    // Sound starts, exactly one second in.
    const std::vector<float> sound = constant(480, 0.5f);
    for (int i = 0; i < 10; ++i) {
        const TimePoint time = kStart + 1000ms + i * 10ms;
        capturer.packet(sound.data(), 480, time, i == 0, time + 10ms);
    }
    checkEqual(got.frames(), std::size_t(48 * 1100), "sound after silence lands at its own time");
    check(got.left(47999) == 0.0f && got.left(48000) == 0.5f, "to the frame");
    // It pauses and comes back with a time inside what was already filled.
    for (Duration t = 1110ms; t <= 1500ms; t += 10ms) {
        capturer.idle(kStart + t);
    }
    const std::size_t filled = got.frames();
    check(filled > 48 * 1400, "the pause is being filled");
    const TimePoint overlapping = kStart + std::chrono::milliseconds(filled / 48 - 4);
    capturer.packet(sound.data(), 480, overlapping, false, kStart + 1500ms);
    checkNear(double(got.frames()), double(filled + 480 - 4 * 48), 48.0, "what silence already covers is not repeated");
    check(got.worstDrift() < 1.1, "the frames kept pace with the clock throughout");

    // Packets flagged silent carry no data.
    const std::size_t before = got.frames();
    capturer.packet(nullptr, 480, std::nullopt, false, kStart + 1510ms);
    check(got.frames() == before + 480 && got.left(before) == 0.0f, "a packet without data is silence of its length");
    check(!got.badBlock, "every block is in range");
}

void survivesBadTimes() {
    const std::vector<float> sound = constant(480, 0.5f);
    const auto record = [&](auto timeOf) {
        Recording got;
        DeviceCapturer capturer(got.callback);
        capturer.configure(48000, 2, DeviceSampleFormat::Float32);
        capturer.begin(kStart);
        for (int i = 0; i < 200; ++i) {
            const TimePoint time = kStart + i * 10ms;
            capturer.packet(sound.data(), 480, timeOf(i, time), false, time + 10ms);
        }
        return got;
    };
    const auto whole = [](const Recording &got) {
        return got.frames() == 48000 * 2 && std::all_of(got.samples.begin(), got.samples.end(), [](float s) { return s == 0.5f; });
    };
    check(whole(record([](int, TimePoint) { return std::optional<TimePoint>(); })), "no times: packets follow each other");
    check(whole(record([](int i, TimePoint t) { return std::optional(t + (i % 2 ? 8ms : 0ms)); })),
          "jittery times put no holes into the sound");
    check(whole(record([](int, TimePoint) { return std::optional(TimePoint{}); })), "times stuck at zero are ignored");
    check(whole(record([](int, TimePoint t) { return std::optional(t + 24h); })), "and so are times in the future");
    // A sound card 0.01% slow: no samples are made up, the times follow it.
    const Recording slow = record([](int i, TimePoint t) { return std::optional(t + i * 1us); });
    check(whole(slow), "a slow sound card's sound is left as it is");
    checkNear(toMilliseconds(slow.times.back() - (kStart + 1990ms)), 0.199, 0.1, "and the blocks' times follow its clock");
    bool ordered = true;
    const Recording jitter = record([](int i, TimePoint t) { return std::optional(t + (i % 3) * 9ms); });
    for (std::size_t i = 1; i < jitter.times.size(); ++i) {
        ordered = ordered && jitter.times[i] > jitter.times[i - 1];
    }
    check(ordered, "times always go forwards");
}

void replacesLostSound() {
    const std::vector<float> sound = constant(480, 0.5f);
    Recording got;
    DeviceCapturer capturer(got.callback);
    capturer.configure(48000, 2, DeviceSampleFormat::Float32);
    capturer.begin(kStart);
    const auto packet = [&](int number, bool afterLoss) {
        const TimePoint time = kStart + number * 10ms;
        capturer.packet(sound.data(), 480, time, afterLoss, time + 10ms);
    };
    packet(0, false);
    packet(2, true); // 1 was lost, and the device says so
    checkEqual(got.frames(), std::size_t(3 * 480), "a lost packet's place is kept");
    check(got.left(479) == 0.5f && got.left(480) == 0.0f && got.left(959) == 0.0f && got.left(960) == 0.5f, "with silence");
    packet(9, false); // a hole no jitter explains
    checkEqual(got.frames(), std::size_t(10 * 480), "a large hole is filled without being told");
    // The computer slept for an hour.
    const TimePoint later = kStart + 1h;
    capturer.idle(later);
    checkEqual(got.frames(), std::size_t(10 * 480), "an hour is not filled with silence");
    capturer.packet(sound.data(), 480, later, true, later + 10ms);
    check(got.frames() < std::size_t(16 * 480), "recording just goes on");
    check(std::abs(toMilliseconds(got.times.back() - later)) < 1.0, "at the new time");
}

// Unplugged at one rate, back at another.
void changesDevice() {
    Recording got;
    DeviceCapturer capturer(got.callback);
    capturer.configure(44100, 2, DeviceSampleFormat::Float32);
    capturer.begin(kStart);
    const std::vector<float> first = constant(441, 0.5f);
    TimePoint time = kStart;
    for (int i = 0; i < 50; ++i, time += 10ms) {
        capturer.packet(first.data(), 441, time, false, time + 10ms);
    }
    for (int i = 0; i < 100; ++i, time += 10ms) {
        capturer.idle(time); // no device
    }
    capturer.configure(96000, 1, DeviceSampleFormat::Float32);
    const std::vector<float> second(960, 0.25f);
    for (int i = 0; i < 50; ++i, time += 10ms) {
        capturer.packet(second.data(), 960, time, false, time + 10ms);
    }
    checkNear(double(got.frames()), 48000.0 * 2, 100.0, "two seconds, whatever the devices did");
    check(got.worstDrift() < 1.0, "in step with the clock across the change");
    checkNear(double(got.left(12000)), 0.5, 1e-3, "the first device's sound");
    checkEqual(got.left(48000), 0.0f, "silence between");
    checkNear(double(got.left(84000)), 0.25, 1e-3, "the second's");
}

// The machine's own devices, if it has them. The sound is thrown away.
void theRealDevice(AudioCaptureSource source, const char *what) {
    std::atomic<std::uint64_t> frames{0};
    std::atomic<bool> bad{false};
    TimePoint first{};
    TimePoint end{};
    auto opened = AudioCapture::open(source, [&](const float *stereo, int count, TimePoint time) {
        bad = bad || !stereo || count < 1 || count > AudioCapture::kMaxCallbackFrames || (frames > 0 && time < end - 5ms);
        if (frames == 0) {
            first = time;
        }
        end = time + std::chrono::microseconds(std::int64_t(count) * 1000000 / AudioCapture::kSampleRate);
        frames += std::uint64_t(count);
    });
    if (!opened) {
        const ErrorCode code = opened.error().code();
        std::printf("AudioCaptureTest: no %s (%s)\n", what, opened.error().describe().c_str());
        check(code == ErrorCode::NotFound || code == ErrorCode::Unsupported || code == ErrorCode::IoError ||
                  code == ErrorCode::PermissionDenied,
              "no device is reported as NotFound, Unsupported, PermissionDenied or IoError");
        check(!opened.error().message().empty(), "with a message saying why");
        return;
    }
    AudioCapture &capture = *opened.value();
    std::printf("AudioCaptureTest: %s \"%s\", %d Hz, %d channels\n", what, capture.deviceName().c_str(),
                capture.deviceSampleRate(), capture.deviceChannels());
    check(capture.source() == source && !capture.isRunning(), "it opens stopped");
    check(capture.deviceSampleRate() > 0 && capture.deviceChannels() > 0, "and reports its own format");
    std::this_thread::sleep_for(50ms);
    checkEqual(frames.load(), std::uint64_t(0), "nothing arrives before start()");
    const TimePoint started = Clock::now();
    check(capture.start().ok() && capture.isRunning(), "start");
    check(capture.start().ok(), "starting twice is fine");
    std::this_thread::sleep_for(1s);
    capture.stop();
    const double seconds = toSeconds(Clock::now() - started);
    check(!capture.isRunning(), "stop");
    const std::uint64_t atStop = frames.load();
    // Whether or not anything played: that is the point.
    check(double(atStop) > 48000 * (seconds - 0.4) && double(atStop) < 48000 * (seconds + 0.05), "a second of sound a second");
    if (!(double(atStop) > 48000 * (seconds - 0.4) && double(atStop) < 48000 * (seconds + 0.05))) {
        std::printf("      %llu frames in %.3f s\n", static_cast<unsigned long long>(atStop), seconds);
    }
    check(std::abs(toMilliseconds(first - started)) < 100.0, "the first frame is from when it was started");
    std::this_thread::sleep_for(100ms);
    checkEqual(frames.load(), atStop, "nothing arrives after stop()");
    check(capture.start().ok(), "it starts again");
    std::this_thread::sleep_for(400ms);
    check(frames.load() > atStop, "and records again");
    opened.value().reset(); // destroyed while running
    const std::uint64_t atDestroy = frames.load();
    std::this_thread::sleep_for(100ms);
    checkEqual(frames.load(), atDestroy, "nothing arrives after it is destroyed");
    check(!bad.load(), "every block was in range and later than the one before");
}

} // namespace

int main() {
    passesSoundThrough();
    convertsTheRate();
    readsEveryFormat();
    fillsSilence();
    survivesBadTimes();
    replacesLostSound();
    changesDevice();
    theRealDevice(AudioCaptureSource::SystemOutput, "loopback");
    theRealDevice(AudioCaptureSource::Microphone, "microphone");
    return cfw::test::finish("AudioCaptureTest");
}
