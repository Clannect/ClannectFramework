// Windows: WASAPI capture in shared mode. One thread owns every COM object:
// it opens the endpoint, empties the audio engine's buffer whenever there is
// something in it, and hands the sound over through DeviceCapturer.
//
// SystemOutput is the default render endpoint opened with the loopback flag;
// Microphone is the default capture endpoint. Apart from that flag the two
// are the same. The thread looks every 10 ms (the engine's own period) and
// not only when the engine signals: a loopback signals nothing while nothing
// plays, and nothing at all before Windows 10 1703.
//
// The default device is followed as AudioDeviceWasapi.cpp does it: a
// notification or a failing call makes the thread close the endpoint and open
// the new default, trying twice a second while there is none.
//
// The interface and class ids are spelled out here, so nothing depends on
// which import libraries a toolchain ships.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <objbase.h>
#include <propidl.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <optional>
#include <thread>

#include "DeviceCapture.h"
#include "cfw/audio/AudioCapture.h"
#include "cfw/core/Contract.h"
#include "cfw/core/Utf8.h"

namespace cfw {

namespace {

using detail::DeviceSampleFormat;

constexpr GUID kClsidDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
constexpr GUID kIidDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
constexpr GUID kIidNotificationClient = {0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};
constexpr GUID kIidAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
constexpr GUID kIidAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
constexpr GUID kIidUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr PROPERTYKEY kFriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};

constexpr WORD kFormatExtensible = 0xFFFE;
constexpr WORD kFormatFloat = 3;
constexpr WORD kFormatPcm = 1;

// What the engine keeps for a callback that is late, in 100 ns units.
constexpr REFERENCE_TIME kBufferLength = 2000000;
constexpr DWORD kLookEveryMs = 10;

template <class T> void release(T *&pointer) noexcept {
    if (pointer) {
        pointer->Release();
        pointer = nullptr;
    }
}

// Tells the capture thread that the default device of its kind changed. COM
// objects delete themselves in Release, so the interface has no virtual
// destructor.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif
class DefaultCaptureWatcher final : public IMMNotificationClient {
public:
    DefaultCaptureWatcher(EDataFlow flow, std::atomic<bool> &changed, HANDLE wake)
        : m_flow(flow), m_changed(changed), m_wake(wake) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override {
        if (!object) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, kIidUnknown) || IsEqualGUID(riid, kIidNotificationClient)) {
            *object = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++m_refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long refs = --m_refs;
        if (refs == 0) {
            delete this;
        }
        return ULONG(refs);
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == m_flow && role == eConsole) {
            m_changed.store(true);
            SetEvent(m_wake);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    ~DefaultCaptureWatcher() = default;
    EDataFlow m_flow;
    std::atomic<bool> &m_changed;
    HANDLE m_wake;
    std::atomic<long> m_refs{1};
};
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

String describe(HRESULT result) {
    char text[32];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(result));
    return text;
}

// WASAPI's packet times are the performance counter in 100 ns units. Going by
// a packet's age keeps this right whatever Clock counts from.
TimePoint fromPerformanceTime(UINT64 hundredNs) noexcept {
    LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    const TimePoint now = Clock::now();
    const std::int64_t whole = counter.QuadPart / frequency.QuadPart;
    const std::int64_t rest = counter.QuadPart % frequency.QuadPart;
    const std::int64_t nowHundredNs = whole * 10000000 + rest * 10000000 / frequency.QuadPart;
    // Limited to an hour either way, so that nonsense cannot overflow.
    constexpr std::int64_t kHour = 36000000000;
    const std::int64_t age = std::clamp(nowHundredNs - std::int64_t(hundredNs), -kHour, kHour);
    return now - std::chrono::duration_cast<Duration>(std::chrono::nanoseconds(age * 100));
}

class WasapiCapture final : public AudioCapture {
public:
    WasapiCapture(AudioCaptureSource source, AudioCaptureCallback callback)
        : m_source(source), m_callback(std::move(callback)), m_capturer(m_callback) {
        m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_packetReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    ~WasapiCapture() override {
        if (m_thread.joinable()) {
            command(Command::Quit);
            m_thread.join();
        }
        CloseHandle(m_wake);
        CloseHandle(m_packetReady);
    }

    // Starts the capture thread and waits for it to open the endpoint.
    Result<void> initialise() {
        m_thread = std::thread([this] { run(); });
        std::unique_lock lock(m_mutex);
        m_changedState.wait(lock, [this] { return m_opened; });
        if (m_openError) {
            Error error = std::move(*m_openError);
            lock.unlock();
            command(Command::Quit);
            m_thread.join();
            return error;
        }
        return success();
    }

    Result<void> start() override {
        command(Command::Run);
        return success();
    }
    void stop() override {
        require(std::this_thread::get_id() != m_thread.get_id(), "AudioCapture::stop called from the capture callback");
        command(Command::Stop);
    }
    bool isRunning() const noexcept override { return m_running.load(); }
    AudioCaptureSource source() const noexcept override { return m_source; }
    String deviceName() const override {
        const std::lock_guard lock(m_mutex);
        return m_name;
    }
    int deviceSampleRate() const noexcept override { return m_deviceRate.load(); }
    int deviceChannels() const noexcept override { return m_deviceChannels.load(); }
    std::uint64_t deviceChanges() const noexcept override { return m_changes.load(); }

private:
    enum class Command { Stop, Run, Quit };

    // Hands the thread a command and waits until it has taken effect: after
    // Stop returns, the callback is not running.
    void command(Command wanted) {
        std::unique_lock lock(m_mutex);
        m_wanted = wanted;
        const std::uint64_t serial = ++m_commandSerial;
        SetEvent(m_wake);
        m_changedState.wait(lock, [&] { return m_handledSerial >= serial || m_exited; });
    }

    [[nodiscard]] EDataFlow flow() const noexcept {
        return m_source == AudioCaptureSource::SystemOutput ? eRender : eCapture;
    }

    // ---- The capture thread ----

    HRESULT openEndpoint(Error &failure) {
        const bool loopback = m_source == AudioCaptureSource::SystemOutput;
        IMMDevice *device = nullptr;
        HRESULT result = m_enumerator->GetDefaultAudioEndpoint(flow(), eConsole, &device);
        if (FAILED(result)) {
            failure = Error(ErrorCode::NotFound, loopback ? "no default output device" : "no default input device");
            return result;
        }
        failure = Error(ErrorCode::IoError, loopback ? "the output device could not be opened for capture"
                                                     : "the input device could not be opened");
        result = device->Activate(kIidAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&m_client));
        WAVEFORMATEX *format = nullptr;
        if (SUCCEEDED(result)) {
            result = m_client->GetMixFormat(&format);
        }
        DeviceSampleFormat sampleFormat = DeviceSampleFormat::Float32;
        std::uint32_t channelMask = 0;
        if (SUCCEEDED(result)) {
            WORD tag = format->wFormatTag;
            if (tag == kFormatExtensible && format->cbSize >= 22) {
                const auto *extensible = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(format);
                const GUID &subtype = extensible->SubFormat;
                tag = IsEqualGUID(subtype, kSubtypeFloat) ? kFormatFloat : IsEqualGUID(subtype, kSubtypePcm) ? kFormatPcm : WORD(0);
                channelMask = extensible->dwChannelMask;
            }
            const WORD bytes = WORD(format->nChannels ? format->nBlockAlign / format->nChannels : 0);
            if (tag == kFormatFloat && bytes == 4) {
                sampleFormat = DeviceSampleFormat::Float32;
            } else if (tag == kFormatPcm && bytes == 2) {
                sampleFormat = DeviceSampleFormat::Int16;
            } else if (tag == kFormatPcm && bytes == 3) {
                sampleFormat = DeviceSampleFormat::Int24;
            } else if (tag == kFormatPcm && bytes == 4) {
                sampleFormat = DeviceSampleFormat::Int32;
            } else {
                failure = Error(ErrorCode::IoError, "the device's mix format is not PCM or float");
                result = E_FAIL;
            }
        }
        if (SUCCEEDED(result)) {
            const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | (loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0u);
            result = m_client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBufferLength, 0, format, nullptr);
        }
        if (SUCCEEDED(result)) {
            result = m_client->SetEventHandle(m_packetReady);
        }
        if (SUCCEEDED(result)) {
            result = m_client->GetService(kIidAudioCaptureClient, reinterpret_cast<void **>(&m_capture));
        }
        if (SUCCEEDED(result)) {
            m_capturer.configure(int(format->nSamplesPerSec), int(format->nChannels), sampleFormat, channelMask);
            m_deviceRate.store(int(format->nSamplesPerSec));
            m_deviceChannels.store(int(format->nChannels));
            String name;
            IPropertyStore *properties = nullptr;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties))) {
                PROPVARIANT value;
                PropVariantInit(&value);
                if (SUCCEEDED(properties->GetValue(kFriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
                    name = utf16ToUtf8Lossy(
                        std::u16string_view(reinterpret_cast<const char16_t *>(value.pwszVal), wcslen(value.pwszVal)));
                }
                PropVariantClear(&value);
                properties->Release();
            }
            const std::lock_guard lock(m_mutex);
            m_name = std::move(name);
        } else {
            if (result == E_ACCESSDENIED) {
                failure = Error(ErrorCode::PermissionDenied,
                                "Windows does not let this application record (Settings > Privacy & security > Microphone)");
            } else if (result == AUDCLNT_E_DEVICE_IN_USE) {
                failure = Error(ErrorCode::IoError, "another application uses the device exclusively");
            }
            closeEndpoint();
        }
        if (format) {
            CoTaskMemFree(format);
        }
        device->Release();
        return result;
    }

    void closeEndpoint() noexcept {
        if (m_client && m_started) {
            m_client->Stop();
        }
        m_started = false;
        release(m_capture);
        release(m_client);
    }

    // Hands over everything the engine has. False: the endpoint is gone.
    bool drain() noexcept {
        bool any = false;
        for (;;) {
            UINT32 waiting = 0;
            if (FAILED(m_capture->GetNextPacketSize(&waiting))) {
                return false;
            }
            if (waiting == 0) {
                break;
            }
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePosition = 0;
            UINT64 performanceTime = 0;
            const HRESULT got = m_capture->GetBuffer(&data, &frames, &flags, &devicePosition, &performanceTime);
            if (FAILED(got)) {
                return false;
            }
            if (got == AUDCLNT_S_BUFFER_EMPTY || frames == 0) {
                break;
            }
            std::optional<TimePoint> time;
            if (!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) {
                time = fromPerformanceTime(performanceTime);
            }
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            m_capturer.packet(silent ? nullptr : data, int(frames), time,
                              (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0, Clock::now());
            any = true;
            if (FAILED(m_capture->ReleaseBuffer(frames))) {
                return false;
            }
        }
        if (!any) {
            // Nothing to say, or gone? Wine answers the calls above as if a
            // dead stream were only quiet; this one tells.
            UINT32 padding = 0;
            if (FAILED(m_client->GetCurrentPadding(&padding))) {
                return false;
            }
            m_capturer.idle(Clock::now());
        }
        return true;
    }

    void run() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Error failure(ErrorCode::Unsupported, "the system's audio service is not available");
        HRESULT result = CoCreateInstance(kClsidDeviceEnumerator, nullptr, CLSCTX_ALL, kIidDeviceEnumerator,
                                          reinterpret_cast<void **>(&m_enumerator));
        if (SUCCEEDED(result)) {
            result = openEndpoint(failure);
        }
        {
            const std::lock_guard lock(m_mutex);
            if (FAILED(result)) {
                m_openError = std::move(failure).with("hresult", describe(result));
            }
            m_opened = true;
        }
        m_changedState.notify_all();
        DefaultCaptureWatcher *watcher = nullptr;
        if (SUCCEEDED(result)) {
            watcher = new DefaultCaptureWatcher(flow(), m_defaultChanged, m_wake);
            m_enumerator->RegisterEndpointNotificationCallback(watcher);
            // The engine buffers for us, so this needs to be prompt, not
            // real-time: no need for the system's "Pro Audio" class.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        }

        bool running = false;
        auto lastAttempt = Clock::now();
        for (;;) {
            const HANDLE handles[2] = {m_wake, m_packetReady};
            WaitForMultipleObjects(2, handles, FALSE, running ? kLookEveryMs : INFINITE);

            Command wanted;
            std::uint64_t serial;
            {
                const std::lock_guard lock(m_mutex);
                wanted = m_wanted;
                serial = m_commandSerial;
            }
            if (FAILED(result)) {
                wanted = Command::Quit; // never opened: only leaving is left
            }
            const bool shouldRun = wanted == Command::Run;
            if (shouldRun != running) {
                running = shouldRun;
                if (running) {
                    m_capturer.begin(Clock::now());
                    if (m_client) {
                        m_started = SUCCEEDED(m_client->Start());
                    }
                } else if (m_client) {
                    drain();
                    m_client->Stop();
                    m_client->Reset();
                    m_started = false;
                }
                m_running.store(running);
            }
            {
                const std::lock_guard lock(m_mutex);
                m_handledSerial = serial;
            }
            m_changedState.notify_all();
            if (wanted == Command::Quit) {
                break;
            }

            bool reopen = m_defaultChanged.exchange(false);
            if (running && !reopen) {
                if (m_client && m_started) {
                    reopen = !drain();
                } else {
                    m_capturer.idle(Clock::now()); // no device: silence
                }
            }
            const auto now = Clock::now();
            if (running && !m_started && now - lastAttempt > std::chrono::milliseconds(500)) {
                reopen = true;
            }
            if (reopen) {
                closeEndpoint();
                lastAttempt = now;
                Error ignored(ErrorCode::Unknown, {});
                if (SUCCEEDED(openEndpoint(ignored))) {
                    m_changes.fetch_add(1);
                    if (running) {
                        m_started = SUCCEEDED(m_client->Start());
                    }
                }
            }
        }

        closeEndpoint();
        if (watcher) {
            m_enumerator->UnregisterEndpointNotificationCallback(watcher);
            watcher->Release();
        }
        release(m_enumerator);
        if (SUCCEEDED(com)) {
            CoUninitialize();
        }
        {
            const std::lock_guard lock(m_mutex);
            m_exited = true;
        }
        m_running.store(false);
        m_changedState.notify_all();
    }

    const AudioCaptureSource m_source;
    AudioCaptureCallback m_callback;
    detail::DeviceCapturer m_capturer;
    HANDLE m_wake = nullptr;
    HANDLE m_packetReady = nullptr;
    std::thread m_thread;

    mutable std::mutex m_mutex;
    std::condition_variable m_changedState;
    bool m_opened = false;
    bool m_exited = false;
    std::optional<Error> m_openError;
    Command m_wanted = Command::Stop;
    std::uint64_t m_commandSerial = 0;
    std::uint64_t m_handledSerial = 0;
    String m_name;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_defaultChanged{false};
    std::atomic<int> m_deviceRate{0};
    std::atomic<int> m_deviceChannels{0};
    std::atomic<std::uint64_t> m_changes{0};

    // The capture thread's own.
    IMMDeviceEnumerator *m_enumerator = nullptr;
    IAudioClient *m_client = nullptr;
    IAudioCaptureClient *m_capture = nullptr;
    bool m_started = false;
};

} // namespace

Result<std::unique_ptr<AudioCapture>> AudioCapture::open(AudioCaptureSource source, AudioCaptureCallback callback) {
    require(bool(callback), "AudioCapture::open: the callback is empty");
    auto capture = std::make_unique<WasapiCapture>(source, std::move(callback));
    if (Result<void> opened = capture->initialise(); !opened) {
        return std::move(opened).error();
    }
    return std::unique_ptr<AudioCapture>(std::move(capture));
}

} // namespace cfw
