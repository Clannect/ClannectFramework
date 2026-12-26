#pragma once

// Recording: what the computer is playing (loopback), or the microphone.
// The mirror image of AudioDevice: the system calls the application whenever
// there is more sound.
//
//     auto capture = AudioCapture::open(AudioCaptureSource::SystemOutput,
//         [&](const float *stereo, int frames, TimePoint time) { recorder.add(stereo, frames, time); });
//     if (capture) capture.value()->start();
//
// The callback always gets 48 kHz stereo 32-bit float, interleaved (left,
// right), whatever the hardware delivers. A mono microphone arrives on both
// sides. Surround sound is mixed down to stereo, the centre and the side and
// rear channels at -3 dB and without the subwoofer channel; the mix is not
// scaled down, so loud surround sound can exceed 1.0.
//
// To record both the system and the microphone, open two captures: they stay
// separate tracks, and the times below line them up.
//
// The stream has no holes. Windows delivers nothing at all from a loopback
// while no application plays sound; that time is filled with silence, so the
// frames received keep pace with the clock and can be written to a file next
// to video. The same goes for a microphone that is unplugged. Silence arrives
// up to about 0.15 s late, because only then is it certain. After a stall of
// more than two seconds (the computer slept, the callback was stuck) the time
// jumps instead of being filled.
//
// `time` is when the block's first frame was heard, on the same clock as
// Clock::now(). A sound card's clock runs very slightly faster or slower than
// the computer's, so in a recording of hours the frame count and the times
// drift apart by some milliseconds: whoever needs exact sync follows `time`.
//
// Backends:
//   Windows  WASAPI, shared mode. SystemOutput is the default output device's
//            loopback, Microphone the default input device. Sound played in
//            exclusive mode, and protected content, cannot be captured.
//   Others   none yet: open() fails with Unsupported.
//
// The default device is followed, as AudioDevice does: when the user picks
// another one the capture moves to it with no call from the application, and
// while there is none at all it delivers silence.
//
// The callback runs on the capture's own thread. It must not call start(),
// stop() or the destructor, and should return quickly: Windows keeps about
// 0.2 s of sound for a callback that is late, and what does not fit is lost
// (its place is filled with silence). It is never called before start() is,
// and never after stop() or the destructor returns.
//
// Threads: open(), start(), stop() and the destructor from any thread except
// the callback's (stop() from the callback is a contract violation), one at
// a time. The other functions from any thread.
// Allocates: when opened and when the device changes; nothing per callback.

#include <cstdint>
#include <functional>
#include <memory>

#include "cfw/core/Clock.h"
#include "cfw/core/Result.h"
#include "cfw/core/String.h"

namespace cfw {

enum class AudioCaptureSource : std::uint8_t {
    SystemOutput, // everything the default output plays, this application's own sound included
    Microphone,   // the default input
};

// `frames` frames (2 * frames floats) of 48 kHz stereo, between 1 and
// AudioCapture::kMaxCallbackFrames and varying from call to call. The samples
// are valid only during the call, and are always finite numbers.
using AudioCaptureCallback = std::function<void(const float *interleavedStereo, int frames, TimePoint time)>;

class AudioCapture {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kChannels = 2;
    static constexpr int kMaxCallbackFrames = 4096;

    // Opens the source's default device, stopped. Fails with NotFound when
    // the system has no such device, PermissionDenied when the user's privacy
    // settings keep applications from the microphone, Unsupported when the
    // platform has no backend, and IoError when the device refuses to open;
    // the message says which. `callback` must not be empty (a contract).
    [[nodiscard]] static Result<std::unique_ptr<AudioCapture>> open(AudioCaptureSource source,
                                                                    AudioCaptureCallback callback);

    // Stops (as stop() does) and closes the device.
    virtual ~AudioCapture();
    AudioCapture(const AudioCapture &) = delete;
    AudioCapture &operator=(const AudioCapture &) = delete;

    // Starts recording: the first block's time is about now. Does nothing if
    // already running.
    [[nodiscard]] virtual Result<void> start() = 0;
    // Hands over what was recorded up to now, then stops. When stop() returns
    // the callback is not running and will not be called again until start().
    // Does nothing if stopped.
    virtual void stop() = 0;
    [[nodiscard]] virtual bool isRunning() const noexcept = 0;

    [[nodiscard]] virtual AudioCaptureSource source() const noexcept = 0;
    // What the device is called ("Microphone (USB Audio)"; for SystemOutput
    // the output's name), for logs and settings screens; empty when the
    // system does not say.
    [[nodiscard]] virtual String deviceName() const = 0;
    // The device's own rate and channel count, before conversion.
    [[nodiscard]] virtual int deviceSampleRate() const noexcept = 0;
    [[nodiscard]] virtual int deviceChannels() const noexcept = 0;
    // How many times the stream moved to another device since it was opened.
    [[nodiscard]] virtual std::uint64_t deviceChanges() const noexcept = 0;

protected:
    AudioCapture() = default;
};

} // namespace cfw
