// Platforms without a capture backend: opening reports Unsupported.

#include "cfw/audio/AudioCapture.h"
#include "cfw/core/Contract.h"

namespace cfw {

Result<std::unique_ptr<AudioCapture>> AudioCapture::open(AudioCaptureSource, AudioCaptureCallback callback) {
    require(bool(callback), "AudioCapture::open: the callback is empty");
    return Error(ErrorCode::Unsupported, "no sound capture backend for this platform");
}

} // namespace cfw
