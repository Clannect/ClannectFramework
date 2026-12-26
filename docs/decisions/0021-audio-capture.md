# 0021 — Audio capture: WASAPI loopback and the microphone

**Status:** accepted, 2026-12-26. Clannect Capture records a game's sound and the player's voice next to the video.
On Linux it has its own way to; on Windows CFW had nothing to offer it, because `AudioDevice` (0018) only plays.

## What was built

| Piece | How |
|---|---|
| `AudioCapture` | `AudioDevice` turned round: the capture's thread calls `void(const float *stereo, int frames, TimePoint time)` with 48 kHz stereo float. |
| `AudioCaptureWasapi.cpp` | Shared mode, one thread that owns every COM object. The system's sound is the default output opened with `AUDCLNT_STREAMFLAGS_LOOPBACK`; the microphone is the default input. The rest is the same for both. |
| `DeviceCapture.h` | Between the hardware and the callback, without OS calls and with the clock passed in: sample formats, the mix to stereo, the rate, and a stream that is continuous in time. |

## Decisions

- **A stream without holes.** A WASAPI loopback delivers nothing while nothing plays, so frames written one after
  another would slide against the video. After 100 ms without a packet the time is filled with silence, up to 30 ms
  before now; the next packet then goes where its own timestamp says, and what silence already covered is dropped.
- **Every block has a time**, on `Clock`, from the packet's performance counter value. It follows the sound card's
  clock slowly, so jitter does not show, and leaves the choice of correcting drift to whoever writes the file.
- **Timestamps are not trusted blindly.** Some drivers' jitter or are nonsense. A packet leaves a hole only when it
  is over 30 ms late or Windows flags a loss, and times that cannot be true are ignored.
- **Surround is mixed down, not cut to two channels:** in films and games the voices are in the centre channel.
- **The thread looks every 10 ms** besides waiting for the engine's event, which a loopback only signals since
  Windows 10 1703, and never while nothing plays.
- **A raised thread priority, not the "Pro Audio" class** that playback uses. The engine keeps 200 ms for a late
  reader, so capture does not need it, and it would have meant another run-time library load.
- **`AudioDeviceWasapi.cpp` was left alone.** The two backends repeat some COM declarations; sharing them would have
  changed a file on the security allowlist for no gain in behaviour.

## Not done

- Capture on Linux and macOS; choosing a device other than the default.
- One application's sound only. Windows 10 2004 and later can do that with the same `IAudioClient`, activated for
  a process: it would be a third `AudioCaptureSource` feeding the same `DeviceCapturer`.

## Verification: an honest limit

`DeviceCapturer` is tested to the sample and, for resampled tones, to about two microseconds, on Linux and under
Wine. The WASAPI code ran under Wine against PipeWire's virtual devices, where a tone was recorded through each source
at its exact level. It has not run on a real Windows machine. Following a change of the default device, Bluetooth and
surround devices, and a microphone blocked by the privacy settings have not been tried.
