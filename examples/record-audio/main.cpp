// Records what the computer plays, or the microphone, into a WAV file.
//
//     cfw-record-audio <file.wav> [--microphone] [--seconds <n>]
//
// Ten seconds of the system's sound by default. The file is 48 kHz stereo
// 32-bit float, exactly what the capture delivers.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "cfw/audio/AudioCapture.h"
#include "cfw/io/FileSystem.h"

using namespace cfw;

namespace {

void put(std::vector<std::byte> &to, std::uint32_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
        to.push_back(std::byte(value >> (8 * i) & 0xFFu));
    }
}

void put(std::vector<std::byte> &to, const char *fourCharacters) {
    for (int i = 0; i < 4; ++i) {
        to.push_back(std::byte(fourCharacters[i]));
    }
}

std::vector<std::byte> wavFile(const std::vector<float> &stereo) {
    const auto dataBytes = std::uint32_t(stereo.size() * sizeof(float));
    std::vector<std::byte> file;
    file.reserve(44 + stereo.size() * sizeof(float));
    put(file, "RIFF");
    put(file, 36 + dataBytes, 4);
    put(file, "WAVE");
    put(file, "fmt ");
    put(file, 16, 4);
    put(file, 3, 2); // float
    put(file, 2, 2); // channels
    put(file, AudioCapture::kSampleRate, 4);
    put(file, AudioCapture::kSampleRate * 8, 4); // bytes a second
    put(file, 8, 2);                             // bytes a frame
    put(file, 32, 2);                            // bits a sample
    put(file, "data");
    put(file, dataBytes, 4);
    const auto *bytes = reinterpret_cast<const std::byte *>(stereo.data());
    file.insert(file.end(), bytes, bytes + dataBytes);
    return file;
}

} // namespace

int main(int argc, char **argv) {
    const char *path = nullptr;
    AudioCaptureSource source = AudioCaptureSource::SystemOutput;
    int seconds = 10;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--microphone") == 0) {
            source = AudioCaptureSource::Microphone;
        } else if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
        } else {
            path = argv[i];
        }
    }
    if (!path || seconds < 1 || seconds > 3600) {
        std::fprintf(stderr, "usage: cfw-record-audio <file.wav> [--microphone] [--seconds <1-3600>]\n");
        return 2;
    }

    // Room for everything up front, so the callback never allocates.
    std::vector<float> recorded;
    recorded.reserve(std::size_t(seconds + 1) * AudioCapture::kSampleRate * 2);
    auto capture = AudioCapture::open(source, [&](const float *stereo, int frames, TimePoint) {
        const std::size_t room = recorded.capacity() - recorded.size();
        recorded.insert(recorded.end(), stereo, stereo + std::min(room, std::size_t(frames) * 2));
    });
    if (!capture) {
        std::fprintf(stderr, "cannot record: %s\n", capture.error().describe().c_str());
        return 1;
    }
    AudioCapture &device = *capture.value();
    std::printf("recording %d s from %s (%d Hz, %d channels)\n", seconds, device.deviceName().c_str(),
                device.deviceSampleRate(), device.deviceChannels());
    if (Result<void> started = device.start(); !started) {
        std::fprintf(stderr, "cannot start: %s\n", started.error().describe().c_str());
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    device.stop();

    const std::vector<std::byte> file = wavFile(recorded);
    if (Result<void> written = writeFileAtomic(Path(path), Span<const std::byte>(file)); !written) {
        std::fprintf(stderr, "cannot write %s: %s\n", path, written.error().describe().c_str());
        return 1;
    }
    std::printf("%s: %.2f s\n", path, double(recorded.size() / 2) / AudioCapture::kSampleRate);
    return 0;
}
