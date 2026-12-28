#include <windows.h>
#include <wincrypt.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <shellapi.h>
#include <nlohmann/json.hpp>

#include "desktop.hpp"
#include "resources.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cwctype>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
bool valid_utf8(const std::string &text)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0) > 0;
}

size_t code_points(std::string_view text)
{
    return size_t(std::count_if(text.begin(), text.end(),
        [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

std::wstring base64(const void *data, size_t size)
{
    DWORD length = 0;
    const auto *bytes = static_cast<const BYTE *>(data);
    const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    if (!CryptBinaryToStringW(bytes, DWORD(size), flags, nullptr, &length))
        throw std::runtime_error("Cannot encode the driver management command.");
    std::wstring result(length, L'\0');
    if (!CryptBinaryToStringW(bytes, DWORD(size), flags, result.data(), &length))
        throw std::runtime_error("Cannot encode the driver management command.");
    result.resize(length);
    return result;
}

bool is_virtual(const wchar_t *adapter)
{
    for (DWORD i = 0;; ++i) {
        DISPLAY_DEVICEW device{};
        device.cb = sizeof(device);
        if (!EnumDisplayDevicesW(adapter, i, &device, EDD_GET_DEVICE_INTERFACE_NAME))
            return false;
        auto id = std::wstring(device.DeviceID);
        std::transform(id.begin(), id.end(), id.begin(), [](wchar_t c) { return std::towupper(c); });
        // CSX0001 is the CableScreen driver's monitor; MTT1337 is the Virtual Display Driver's.
        if (id.find(L"#CSX0001#") != std::wstring::npos || id.find(L"#MTT1337#") != std::wstring::npos)
            return true;
    }
}

// True if Windows holds a staged driver package whose INF has this lowercase name.
bool driver_staged(const wchar_t *inf)
{
    wchar_t windows[MAX_PATH];
    auto size = GetWindowsDirectoryW(windows, MAX_PATH);
    if (!size || size >= MAX_PATH)
        return false;
    auto pattern = std::wstring(windows) + L"\\System32\\DriverStore\\FileRepository\\" + inf + L"_*";
    WIN32_FIND_DATAW found{};
    auto search = FindFirstFileW(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE)
        return false;
    FindClose(search);
    return true;
}

struct SoftwareDevice {
    // Mingw does not provide swdevice.h. Match the Windows SDK's SW_DEVICE_CREATE_INFO ABI.
    struct CreateInfo {
        ULONG size;
        PCWSTR instance, hardware, compatible;
        const GUID *container;
        ULONG capabilities;
        PCWSTR description, location;
        const void *security;
    };
    using Callback = void (CALLBACK *)(HANDLE, HRESULT, void *, PCWSTR);
    using Create = HRESULT (WINAPI *)(PCWSTR, PCWSTR, const CreateInfo *, ULONG,
                                      const void *, Callback, void *, HANDLE *);
    using Close = void (WINAPI *)(HANDLE);

    HMODULE library = LoadLibraryW(L"cfgmgr32.dll");
    HANDLE device = nullptr;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<HRESULT> result = E_FAIL;
    Close close = library ? reinterpret_cast<Close>(GetProcAddress(library, "SwDeviceClose")) : nullptr;

    ~SoftwareDevice() {
        if (device)
            close(device);
        if (ready)
            CloseHandle(ready);
        if (library)
            FreeLibrary(library);
    }

    static void CALLBACK created(HANDLE, HRESULT status, void *data, PCWSTR) {
        auto &self = *static_cast<SoftwareDevice *>(data);
        self.result = status;
        SetEvent(self.ready);
    }

    void open(const std::atomic<bool> &running) {
        auto create = library ? reinterpret_cast<Create>(GetProcAddress(library, "SwDeviceCreate")) : nullptr;
        if (!create || !close || !ready)
            throw std::runtime_error("Windows software display APIs are unavailable.");
        // Prefer the CableScreen driver; otherwise use the signed Virtual Display Driver, whose
        // INF also matches the plain MttVDD hardware ID for devices that apps create on demand.
        const wchar_t *instance = nullptr, *hardware = nullptr;
        if (driver_staged(L"cablescreenvirtualdisplay.inf")) {
            instance = L"CableScreenVirtualDisplay";
            hardware = L"CableScreenVirtualDisplay\0";
        } else if (driver_staged(L"mttvdd.inf")) {
            instance = L"MttVDD";
            hardware = L"MttVDD\0";
        } else {
            throw std::runtime_error("Install the virtual display driver first: click Install driver.");
        }
        // Removable, silent install, driver required.
        CreateInfo info{sizeof(info), instance, hardware, nullptr, nullptr,
                        0x01 | 0x02 | 0x08, L"CableScreen Virtual Display", nullptr, nullptr};
        if (FAILED(create(L"CableScreen", L"HTREE\\ROOT\\0", &info, 0, nullptr, created, this, &device)))
            throw std::runtime_error("Cannot create the CableScreen virtual display.");
        auto deadline = GetTickCount64() + 10000;
        while (running && GetTickCount64() < deadline) {
            auto state = WaitForSingleObject(ready, 100);
            if (state == WAIT_OBJECT_0 && SUCCEEDED(result.load()))
                return;
            if (state != WAIT_TIMEOUT)
                break;
        }
        if (running)
            throw std::runtime_error("Cannot start the virtual display. Reinstall the driver with Install driver.");
    }
};

struct CaptureDc {
    HDC screen = GetDC(nullptr);
    HDC memory = screen ? CreateCompatibleDC(screen) : nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ original = nullptr;
    void *pixels = nullptr;
    ~CaptureDc() {
        if (original)
            SelectObject(memory, original);
        if (bitmap)
            DeleteObject(bitmap);
        if (memory)
            DeleteDC(memory);
        if (screen)
            ReleaseDC(nullptr, screen);
    }
    void initialize(int width, int height) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        if (memory)
            bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!bitmap || !(original = SelectObject(memory, bitmap)))
            throw std::runtime_error("Cannot initialize Windows screen capture.");
    }
};

template <typename T> struct ComPointer {
    T *value = nullptr;
    ~ComPointer() { if (value) value->Release(); }
    T *operator->() const { return value; }
    void **out() { return reinterpret_cast<void **>(&value); }
};

struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};

void check(HRESULT result, const char *description)
{
    if (FAILED(result))
        throw std::runtime_error(description);
}

// Windows 10 build 20348 added process loopback capture. MinGW lacks audioclientactivationparams.h,
// so these mirror the Windows SDK's AUDIOCLIENT_ACTIVATION_PARAMS layout.
struct ProcessLoopbackParams {
    DWORD target_process_id;
    DWORD mode; // PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1
};
struct ActivationParams {
    DWORD type; // AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
    ProcessLoopbackParams loopback;
};
constexpr DWORD process_loopback_build = 20348;

DWORD windows_build()
{
    using GetVersion = LONG (WINAPI *)(OSVERSIONINFOW *);
    auto *ntdll = GetModuleHandleW(L"ntdll.dll");
    auto get_version = ntdll ? reinterpret_cast<GetVersion>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    return get_version && get_version(&version) == 0 ? version.dwBuildNumber : 0;
}

class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
        else if (iid == __uuidof(IAgileObject))
            *out = static_cast<IAgileObject *>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = --references_;
        if (!remaining)
            delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *) override
    {
        SetEvent(done);
        return S_OK;
    }

private:
    ~ActivationHandler() { if (done) CloseHandle(done); }
    std::atomic<ULONG> references_ = 1;
};

// Opens a capture client for every process except CableScreen. The audio is tapped before the
// speakers, so the host's playback device can be muted without silencing the stream.
bool open_process_loopback(ComPointer<IAudioClient> &client)
{
    if (windows_build() < process_loopback_build)
        return false;
    using Activate = HRESULT (WINAPI *)(LPCWSTR, REFIID, PROPVARIANT *,
        IActivateAudioInterfaceCompletionHandler *, IActivateAudioInterfaceAsyncOperation **);
    auto *library = LoadLibraryW(L"mmdevapi.dll");
    auto activate = library ? reinterpret_cast<Activate>(GetProcAddress(library, "ActivateAudioInterfaceAsync")) : nullptr;
    if (!activate)
        return false;
    ActivationParams params{1, {GetCurrentProcessId(), 1}};
    PROPVARIANT variant{};
    variant.vt = VT_BLOB;
    variant.blob.cbSize = sizeof(params);
    variant.blob.pBlobData = reinterpret_cast<BYTE *>(&params);
    auto *handler = new ActivationHandler;
    ComPointer<IActivateAudioInterfaceAsyncOperation> operation;
    HRESULT result = E_FAIL;
    ComPointer<IUnknown> activated;
    if (handler->done && SUCCEEDED(activate(L"VAD\\Process_Loopback", __uuidof(IAudioClient), &variant,
            handler, &operation.value))
        && WaitForSingleObject(handler->done, 5000) == WAIT_OBJECT_0)
        operation->GetActivateResult(&result, &activated.value);
    handler->Release();
    return SUCCEEDED(result) && activated.value
        && SUCCEEDED(activated->QueryInterface(__uuidof(IAudioClient), client.out()));
}

// Mutes the host's playback device while it exists and restores the previous state afterwards.
class SpeakerMute {
public:
    explicit SpeakerMute(IMMDevice *device)
    {
        BOOL muted = FALSE;
        if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, volume_.out()))
            && SUCCEEDED(volume_->GetMute(&muted)) && !muted)
            changed_ = SUCCEEDED(volume_->SetMute(TRUE, nullptr));
    }
    ~SpeakerMute()
    {
        if (changed_)
            volume_->SetMute(FALSE, nullptr);
    }
    SpeakerMute(const SpeakerMute &) = delete;
    SpeakerMute &operator=(const SpeakerMute &) = delete;

private:
    ComPointer<IAudioEndpointVolume> volume_;
    bool changed_ = false;
};

// Streams the host's audio to the viewer. Where Windows supports process loopback, the host's
// speakers are muted for the duration; otherwise the default playback device is captured as is.
void capture_audio(const std::atomic<bool> &running, const AudioFrame &publish)
{
    using namespace std::chrono;
    ComApartment apartment;
    check(apartment.result, "Cannot initialize Windows audio.");
    ComPointer<IMMDeviceEnumerator> enumerator;
    ComPointer<IMMDevice> device;
    ComPointer<IAudioClient> client;
    ComPointer<IAudioCaptureClient> capture;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), enumerator.out()), "Cannot enumerate Windows audio devices.");
    check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device.value),
        "The Windows default playback device is unavailable.");
    const bool process_loopback = open_process_loopback(client);
    if (!process_loopback)
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.out()),
            "Cannot open the Windows playback endpoint.");

    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 16;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
        | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (process_loopback)
        flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &format, nullptr),
        "Cannot start WASAPI loopback capture.");
    std::unique_ptr<void, decltype(&CloseHandle)> ready(nullptr, CloseHandle);
    if (process_loopback) {
        ready.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!ready || FAILED(client->SetEventHandle(ready.get())))
            throw std::runtime_error("Cannot start Windows audio capture.");
    }
    check(client->GetService(__uuidof(IAudioCaptureClient), capture.out()), "Cannot open the WASAPI capture stream.");
    check(client->Start(), "Cannot start the Windows audio stream.");
    std::optional<SpeakerMute> mute;
    if (process_loopback)
        mute.emplace(device.value);

    constexpr size_t packet_size = 48000 * 2 * 2 / 20;
    std::vector<unsigned char> pending;
    while (running) {
        UINT32 frames = 0;
        check(capture->GetNextPacketSize(&frames), "Windows audio capture stopped.");
        while (frames && running) {
            BYTE *bytes = nullptr;
            DWORD buffer_flags = 0;
            check(capture->GetBuffer(&bytes, &frames, &buffer_flags, nullptr, nullptr), "Cannot read Windows audio.");
            auto length = frames * format.nBlockAlign;
            if (buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT)
                pending.resize(pending.size() + length, 0);
            else
                pending.insert(pending.end(), bytes, bytes + length);
            check(capture->ReleaseBuffer(frames), "Cannot release the Windows audio buffer.");
            check(capture->GetNextPacketSize(&frames), "Windows audio capture stopped.");
        }
        size_t used = pending.size() / packet_size * packet_size;
        if (used) {
            publish(std::string(reinterpret_cast<const char *>(pending.data() + used - packet_size), packet_size),
                "48000,2");
            pending.erase(pending.begin(), pending.begin() + used);
        }
        if (ready)
            WaitForSingleObject(ready.get(), 20);
        else
            std::this_thread::sleep_for(milliseconds(10));
    }
    client->Stop();
}

using JsonObject = nlohmann::json;

const JsonObject *member(const JsonObject *object, const char *name)
{
    const auto item = object->find(name);
    return item != object->end() ? &*item : nullptr;
}

const char *string_member(JsonObject *object, const char *name)
{
    auto *node = member(object, name);
    return node && node->is_string() ? node->get_ref<const std::string &>().c_str() : nullptr;
}

std::optional<double> number(JsonObject *object, const char *name, double min, double max)
{
    auto *node = member(object, name);
    if (!node || !node->is_number())
        return {};
    auto value = node->get<double>();
    if (!std::isfinite(value) || value < min || value > max)
        return {};
    return value;
}

bool boolean(JsonObject *object, const char *name)
{
    auto *node = member(object, name);
    return node && node->is_boolean() && node->get<bool>();
}

bool key(JsonObject *event)
{
    auto *text = string_member(event, "key");
    if (!text || !*text || !valid_utf8(text))
        return false;
    const std::pair<std::string_view, WORD> special[] = {
        {"ArrowLeft", VK_LEFT}, {"ArrowUp", VK_UP}, {"ArrowRight", VK_RIGHT}, {"ArrowDown", VK_DOWN},
        {"Backspace", VK_BACK}, {"Delete", VK_DELETE}, {"Enter", VK_RETURN}, {"Escape", VK_ESCAPE},
        {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT}, {"Tab", VK_TAB},
    };
    WORD vk = 0;
    for (auto [name, code] : special)
        if (name == text)
            vk = code;
    std::string_view name(text);
    if (name.size() == 2 && name[0] == 'F' && name[1] >= '1' && name[1] <= '9')
        vk = VK_F1 + name[1] - '1';
    if (name == "F10" || name == "F11" || name == "F12")
        vk = VK_F10 + name[2] - '0';

    auto unicode = wide(text);
    auto ctrl = boolean(event, "ctrl");
    auto alt = boolean(event, "alt");
    auto shift = boolean(event, "shift");
    if (!vk && code_points(text) != 1)
        return true;
    if (!vk && (ctrl || alt)) {
        auto mapped = VkKeyScanW(unicode.front());
        if (mapped == -1)
            return false;
        vk = LOBYTE(mapped);
        shift |= (HIBYTE(mapped) & 1) != 0;
    }

    std::vector<INPUT> events;
    auto add = [&](WORD code, WORD scan, DWORD flags) {
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki = {code, scan, flags, 0, 0};
        events.push_back(input);
    };
    if (ctrl) add(VK_CONTROL, 0, 0);
    if (alt) add(VK_MENU, 0, 0);
    if (shift && vk) add(VK_SHIFT, 0, 0);
    if (vk) {
        add(vk, 0, 0);
        add(vk, 0, KEYEVENTF_KEYUP);
    } else {
        for (auto unit : unicode) {
            add(0, unit, KEYEVENTF_UNICODE);
            add(0, unit, KEYEVENTF_UNICODE | KEYEVENTF_KEYUP);
        }
    }
    if (shift && vk) add(VK_SHIFT, 0, KEYEVENTF_KEYUP);
    if (alt) add(VK_MENU, 0, KEYEVENTF_KEYUP);
    if (ctrl) add(VK_CONTROL, 0, KEYEVENTF_KEYUP);
    return SendInput(UINT(events.size()), events.data(), sizeof(INPUT)) == events.size();
}

bool pointer(JsonObject *event, std::string_view type, const MonitorInfo &monitor)
{
    auto x = number(event, "x", 0, 1);
    auto y = number(event, "y", 0, 1);
    if (!x || !y)
        return false;
    auto move = [&](double x, double y) {
        return SetCursorPos(monitor.x + std::lround(x * (monitor.width - 1)),
                            monitor.y + std::lround(y * (monitor.height - 1)));
    };
    auto send = [](DWORD flags, DWORD distance = 0) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi = {0, 0, distance, flags, 0, 0};
        return SendInput(1, &input, sizeof(input)) == 1;
    };
    if (type == "move")
        return move(*x, *y);
    if (type == "scroll") {
        auto dx = number(event, "dx", -3, 3), dy = number(event, "dy", -3, 3);
        return dx && dy && move(*x, *y)
            && (!*dx || send(MOUSEEVENTF_HWHEEL, DWORD(std::lround(*dx * WHEEL_DELTA))))
            && (!*dy || send(MOUSEEVENTF_WHEEL, DWORD(std::lround(*dy * WHEEL_DELTA))));
    }
    if (type != "click" && type != "drag")
        return false;
    auto button = number(event, "button", 0, 2);
    if (!button || std::floor(*button) != *button)
        return false;
    const DWORD down[] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN};
    const DWORD up[] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP};
    auto index = int(*button);
    auto start_x = type == "drag" ? number(event, "startX", 0, 1) : x;
    auto start_y = type == "drag" ? number(event, "startY", 0, 1) : y;
    if (!start_x || !start_y || !move(*start_x, *start_y) || !send(down[index]))
        return false;
    auto moved = type != "drag" || move(*x, *y);
    return send(up[index]) && moved;
}

class DirectPointer {
public:
    explicit DirectPointer(POINTER_INPUT_TYPE type) : type_(type) {}
    ~DirectPointer()
    {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        changed_.notify_all();
        if (watchdog_.joinable())
            watchdog_.join();
        if (contact_)
            lift(true);
        reset();
    }

    bool inject(JsonObject *event, const MonitorInfo &monitor)
    {
        std::lock_guard lock(mutex_);
        const auto *phase_text = string_member(event, "phase");
        const std::string_view phase = phase_text ? phase_text : "";
        const auto x = number(event, "x", 0, 1), y = number(event, "y", 0, 1);
        const auto pressure = number(event, "pressure", 0, 1);
        const auto tilt_x = number(event, "tiltX", -90, 90);
        const auto tilt_y = number(event, "tiltY", -90, 90);
        if (!x || !y || !pressure || (type_ == PT_PEN && (!tilt_x || !tilt_y)))
            return false;
        if (phase != "down" && phase != "move" && phase != "up" && phase != "cancel")
            return false;
        if (phase == "down") {
            // End a stroke the viewer never finished before starting the next one.
            if (contact_)
                lift(true);
            // The device lives for the whole session: creating one per stroke delays every stroke.
            if (!device_)
                device_ = CreateSyntheticPointerDevice(type_, 1, POINTER_FEEDBACK_NONE);
            if (!device_)
                return false;
            if (!watchdog_.joinable())
                watchdog_ = std::thread([this] { watch(); });
        } else if (!contact_) {
            // A late sample from a stroke that already ended or timed out: nothing to do.
            return true;
        }
        const bool finished = phase == "up" || phase == "cancel";
        POINTER_TYPE_INFO packet{};
        packet.type = type_;
        auto &info = type_ == PT_PEN ? packet.penInfo.pointerInfo : packet.touchInfo.pointerInfo;
        info.pointerType = type_;
        info.pointerId = 1;
        info.ptPixelLocation.x = monitor.x - GetSystemMetrics(SM_XVIRTUALSCREEN)
            + std::lround(*x * (monitor.width - 1));
        info.ptPixelLocation.y = monitor.y - GetSystemMetrics(SM_YVIRTUALSCREEN)
            + std::lround(*y * (monitor.height - 1));
        info.pointerFlags = phase == "down" ? POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT
            : finished ? POINTER_FLAG_UP : POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        if (phase == "cancel")
            info.pointerFlags |= POINTER_FLAG_CANCELED;
        if (type_ == PT_PEN) {
            packet.penInfo.penMask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
            packet.penInfo.pressure = std::lround(*pressure * 1024);
            packet.penInfo.tiltX = std::lround(*tilt_x);
            packet.penInfo.tiltY = std::lround(*tilt_y);
        } else {
            packet.touchInfo.touchMask = TOUCH_MASK_PRESSURE;
            packet.touchInfo.pressure = std::lround(*pressure * 1024);
        }
        const bool injected = InjectSyntheticPointerInput(device_, &packet, 1);
        if (!injected) {
            contact_ = false;
            reset();
        } else if (finished) {
            contact_ = false;
        } else {
            contact_ = true;
            last_ = packet;
            // Lift the contact if the viewer stops sending events mid-gesture.
            expiry_ = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            changed_.notify_all();
        }
        return injected;
    }

private:
    // Ends the current contact where it last was. Call with the mutex held.
    void lift(bool cancel)
    {
        auto packet = last_;
        auto &info = type_ == PT_PEN ? packet.penInfo.pointerInfo : packet.touchInfo.pointerInfo;
        info.pointerFlags = POINTER_FLAG_UP | (cancel ? POINTER_FLAG_CANCELED : POINTER_FLAG_NONE);
        if (device_ && !InjectSyntheticPointerInput(device_, &packet, 1))
            reset();
        contact_ = false;
    }

    void watch()
    {
        std::unique_lock lock(mutex_);
        while (!quit_) {
            if (contact_ && std::chrono::steady_clock::now() >= expiry_)
                lift(true);
            if (contact_)
                changed_.wait_until(lock, expiry_);
            else
                changed_.wait(lock);
        }
    }

    void reset()
    {
        if (device_)
            DestroySyntheticPointerDevice(device_);
        device_ = nullptr;
    }

    POINTER_INPUT_TYPE type_;
    HSYNTHETICPOINTERDEVICE device_ = nullptr;
    POINTER_TYPE_INFO last_{};
    bool contact_ = false;
    std::chrono::steady_clock::time_point expiry_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool quit_ = false;
    std::thread watchdog_;
};

class WindowsDesktop final : public Desktop {
public:
    ~WindowsDesktop() override {
        running_ = false;
        if (video_.joinable()) video_.join();
        if (audio_.joinable()) audio_.join();
    }

    void start(const Options &options, VideoFrame frame, AudioFrame audio,
               CaptureError error, CaptureError audio_error) override
    {
        if (!options.virtual_display)
            monitor_ = choose_display(options, displays());
        running_ = true;
        video_ = std::thread([this, options, frame = std::move(frame), error = std::move(error)] {
            try {
                record(options, frame);
            } catch (const std::exception &detail) {
                error(detail.what());
            }
        });
        if (options.audio) {
            audio_ = std::thread([this, audio = std::move(audio), error = std::move(audio_error)] {
                try {
                    capture_audio(running_, audio);
                } catch (const std::exception &detail) {
                    error(detail.what());
                }
            });
        }
    }

    bool input(const char *body, std::size_t length) override {
        auto event = JsonObject::parse(body, body + length, nullptr, false);
        std::lock_guard lock(mutex_);
        if (!monitor_)
            return false;
        // Pen and touch samples arrive in batches, oldest first, so none are lost between requests.
        if (event.is_array()) {
            if (event.empty() || event.size() > 128)
                return false;
            for (auto &sample : event)
                if (!sample.is_object() || !direct(&sample))
                    return false;
            return true;
        }
        if (!event.is_object())
            return false;
        const auto *type = string_member(&event, "type");
        if (!type)
            return false;
        const std::string_view kind = type;
        if (kind == "pen" || kind == "touch")
            return direct(&event);
        return kind == "key" ? key(&event) : pointer(&event, kind, *monitor_);
    }

private:
    // Call with mutex_ held.
    bool direct(JsonObject *event)
    {
        const auto *type = string_member(event, "type");
        const std::string_view kind = type ? type : "";
        if (kind == "pen")
            return pen_.inject(event, *monitor_);
        if (kind == "touch")
            return touch_.inject(event, *monitor_);
        return false;
    }

    DirectPointer pen_{PT_PEN};
    DirectPointer touch_{PT_TOUCH};

    void record(const Options &options, const VideoFrame &frame) {
        using namespace std::chrono;
        std::unique_ptr<SoftwareDevice> device;
        const auto find_virtual = [](const std::vector<MonitorInfo> &available) {
            return std::find_if(available.begin(), available.end(),
                [](const auto &display) { return display.virtual_display && !display.primary; });
        };
        if (options.virtual_display) {
            // A virtual monitor that is already on, such as one another app added, is used as is.
            auto present = displays();
            if (auto selected = find_virtual(present); selected != present.end()) {
                std::lock_guard lock(mutex_);
                monitor_ = *selected;
            } else {
                device = std::make_unique<SoftwareDevice>();
                device->open(running_);
            }
            auto deadline = steady_clock::now() + seconds(12);
            auto extend_at = steady_clock::now() + seconds(1);
            while (!monitor_ && running_ && steady_clock::now() < deadline) {
                auto available = displays();
                auto selected = find_virtual(available);
                if (selected != available.end()) {
                    std::lock_guard lock(mutex_);
                    monitor_ = *selected;
                    break;
                }
                if (steady_clock::now() >= extend_at) {
                    SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
                    extend_at = steady_clock::now() + seconds(2);
                }
                std::this_thread::sleep_for(milliseconds(250));
            }
            if (!running_)
                return;
            if (!monitor_)
                throw std::runtime_error("The virtual display did not become active.");
        }
        const auto display = *monitor_;
        int width = 0, height = 0;
        fit_frame(options, display.width, display.height, width, height);
        const bool scaled = width != display.width || height != display.height;
        CaptureDc dc;
        dc.initialize(width, height);
        if (scaled) {
            // GDI scales while copying, so the encoder only ever sees the output size.
            SetStretchBltMode(dc.memory, HALFTONE);
            SetBrushOrgEx(dc.memory, 0, 0, nullptr);
        }
        const Image image{width, height, size_t(width) * 4, static_cast<const unsigned char *>(dc.pixels)};
        const auto interval = microseconds(1000000 / options.fps);
        unsigned capture_failures = 0;
        auto next_check = steady_clock::now() + seconds(1);
        while (running_) {
            auto now = steady_clock::now();
            if (now >= next_check) {
                auto current = displays();
                auto same = std::find_if(current.begin(), current.end(), [&](const auto &item) {
                    return item.name == display.name && item.x == display.x && item.y == display.y
                        && item.width == display.width && item.height == display.height
                        && item.virtual_display == display.virtual_display && item.primary == display.primary;
                });
                if (same == current.end())
                    throw std::runtime_error("Windows display layout changed. Restart the stream.");
                next_check = now + seconds(1);
            }
            // No CAPTUREBLT: it makes Windows hide and redraw the cursor on every copy, so the
            // pointer flickers. With desktop composition the copy includes layered windows anyway.
            const bool copied = scaled
                ? StretchBlt(dc.memory, 0, 0, width, height, dc.screen, display.x, display.y,
                             display.width, display.height, SRCCOPY)
                : BitBlt(dc.memory, 0, 0, width, height, dc.screen, display.x, display.y, SRCCOPY);
            if (!copied) {
                if (++capture_failures >= 10)
                    throw std::runtime_error("Windows screen capture failed repeatedly.");
                std::this_thread::sleep_until(now + interval);
                continue;
            }
            capture_failures = 0;
            GdiFlush();
            frame(image);
            std::this_thread::sleep_until(now + interval);
        }
    }

    std::atomic<bool> running_ = false;
    std::thread video_, audio_;
    std::mutex mutex_;
    std::optional<MonitorInfo> monitor_;
};
}

std::vector<MonitorInfo> displays()
{
    std::vector<MonitorInfo> result;
    EnumDisplayMonitors(nullptr, nullptr, +[](HMONITOR handle, HDC, LPRECT, LPARAM data) -> BOOL {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(handle, reinterpret_cast<MONITORINFO *>(&info))) {
            auto &result = *reinterpret_cast<std::vector<MonitorInfo> *>(data);
            auto rect = info.rcMonitor;
            result.push_back({int(result.size()) + 1, utf8(info.szDevice), int(rect.left), int(rect.top),
                int(rect.right - rect.left), int(rect.bottom - rect.top),
                bool(info.dwFlags & MONITORINFOF_PRIMARY), is_virtual(info.szDevice)});
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
}

bool host_speakers_mutable()
{
    return windows_build() >= process_loopback_build;
}

void initialize_desktop()
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}

std::unique_ptr<Desktop> make_desktop() { return std::make_unique<WindowsDesktop>(); }

void manage_driver(const std::string &action, const std::string &inf_path)
{
    if ((action != "Install" && action != "Download" && action != "Remove")
        || (action == "Install" && inf_path.empty()) || inf_path.find('"') != std::string::npos)
        throw std::runtime_error("Choose Download, Install with a signed INF, or Remove.");
    auto command = L"& {\n" + wide(std::string(resources::manage_driver_script)) + L"\n} -Action " + wide(action);
    if (action == "Install") {
        auto path = wide(inf_path);
        std::wstring escaped;
        for (auto character : path) {
            escaped += character;
            if (character == L'\'')
                escaped += character;
        }
        command += L" -InfPath '" + escaped + L"'";
    }
    const auto encoded = base64(command.data(), command.size() * sizeof(wchar_t));
    wchar_t system[MAX_PATH];
    auto size = GetSystemDirectoryW(system, MAX_PATH);
    if (!size || size >= MAX_PATH)
        throw std::runtime_error("Cannot locate Windows PowerShell.");
    std::wstring shell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    auto arguments = L"-NoProfile -EncodedCommand " + encoded;
    auto result = ShellExecuteW(nullptr, L"runas", shell.c_str(), arguments.c_str(), nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32)
        throw std::runtime_error("Windows did not launch driver management.");
}
