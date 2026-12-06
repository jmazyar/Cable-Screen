#include <windows.h>
#include <glib.h>
#include <gio/gio.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <shellapi.h>
#include <nlohmann/json.hpp>

#include "desktop.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
std::string utf8(const wchar_t *text)
{
    auto *converted = g_utf16_to_utf8(reinterpret_cast<const gunichar2 *>(text), -1, nullptr, nullptr, nullptr);
    std::string result = converted ? converted : "";
    g_free(converted);
    return result;
}

std::wstring wide(const std::string &text)
{
    auto *converted = g_utf8_to_utf16(text.c_str(), -1, nullptr, nullptr, nullptr);
    std::wstring result = converted ? reinterpret_cast<wchar_t *>(converted) : L"";
    g_free(converted);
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
        if (id.find(L"#CSX0001#") != std::wstring::npos)
            return true;
    }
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
        static const wchar_t hardware[] = L"CableScreenVirtualDisplay\0";
        CreateInfo info{sizeof(info), L"CableScreenVirtualDisplay", hardware, nullptr, nullptr,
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
            throw std::runtime_error("Cannot start the CableScreen virtual display. Stage the signed Windows driver first.");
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
    void initialize(const MonitorInfo &display) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = display.width;
        info.bmiHeader.biHeight = -display.height;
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

void capture_audio(const std::atomic<bool> &running, const AudioFrame &publish,
                   const std::string &device_id)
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
    if (device_id.empty()) {
        check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device.value),
            "The Windows default playback device is unavailable.");
    } else {
        const auto id = wide(device_id);
        check(enumerator->GetDevice(id.c_str(), &device.value),
            "The selected Windows playback device is unavailable.");
    }
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.out()),
        "Cannot open the Windows playback endpoint.");

    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 16;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
        1000000, 0, &format, nullptr), "Cannot start WASAPI loopback capture.");
    check(client->GetService(__uuidof(IAudioCaptureClient), capture.out()), "Cannot open the WASAPI capture stream.");
    check(client->Start(), "Cannot start the Windows audio stream.");

    constexpr size_t packet_size = 48000 * 2 * 2 / 20;
    std::vector<guint8> pending;
    while (running) {
        UINT32 frames = 0;
        check(capture->GetNextPacketSize(&frames), "Windows audio capture stopped.");
        while (frames && running) {
            BYTE *bytes = nullptr;
            DWORD flags = 0;
            check(capture->GetBuffer(&bytes, &frames, &flags, nullptr, nullptr), "Cannot read Windows audio.");
            auto length = frames * format.nBlockAlign;
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
                pending.resize(pending.size() + length, 0);
            else
                pending.insert(pending.end(), bytes, bytes + length);
            check(capture->ReleaseBuffer(frames), "Cannot release the Windows audio buffer.");
            check(capture->GetNextPacketSize(&frames), "Windows audio capture stopped.");
        }
        size_t used = pending.size() / packet_size * packet_size;
        if (used) {
            publish(g_bytes_new(pending.data() + used - packet_size, packet_size), "48000,2");
            pending.erase(pending.begin(), pending.begin() + used);
        }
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
    if (!text || !*text || !g_utf8_validate(text, -1, nullptr))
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
    if (!vk && g_utf8_strlen(text, -1) != 1)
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
    ~DirectPointer() { reset(); }

    bool inject(JsonObject *event, const MonitorInfo &monitor)
    {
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
            reset();
            device_ = CreateSyntheticPointerDevice(type_, 1, POINTER_FEEDBACK_NONE);
        }
        if (!device_)
            return phase == "cancel" || phase == "up";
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
        if (finished || !injected)
            reset();
        else {
            if (timeout_)
                g_source_remove(timeout_);
            timeout_ = g_timeout_add_seconds(4, [](gpointer data) -> gboolean {
                auto &self = *static_cast<DirectPointer *>(data);
                self.timeout_ = 0;
                self.reset();
                return G_SOURCE_REMOVE;
            }, this);
        }
        return injected;
    }

private:
    void reset()
    {
        if (timeout_) {
            g_source_remove(timeout_);
            timeout_ = 0;
        }
        if (device_)
            DestroySyntheticPointerDevice(device_);
        device_ = nullptr;
    }

    POINTER_INPUT_TYPE type_;
    HSYNTHETICPOINTERDEVICE device_ = nullptr;
    guint timeout_ = 0;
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
            audio_ = std::thread([this, audio = std::move(audio), error = std::move(audio_error),
                                  device_id = options.audio_device_id] {
                try {
                    capture_audio(running_, audio, device_id);
                } catch (const std::exception &detail) {
                    error(detail.what());
                }
            });
        }
    }

    bool input(const char *body, gsize length) override {
        auto event = JsonObject::parse(body, body + length, nullptr, false);
        if (!event.is_object())
            return false;
        const auto *type = string_member(&event, "type");
        std::lock_guard lock(mutex_);
        if (!type || !monitor_)
            return false;
        const std::string_view kind = type;
        if (kind == "pen")
            return pen_.inject(&event, *monitor_);
        if (kind == "touch")
            return touch_.inject(&event, *monitor_);
        return kind == "key" ? key(&event) : pointer(&event, kind, *monitor_);
    }

private:
    DirectPointer pen_{PT_PEN};
    DirectPointer touch_{PT_TOUCH};

    void record(const Options &options, const VideoFrame &frame) {
        using namespace std::chrono;
        std::unique_ptr<SoftwareDevice> device;
        if (options.virtual_display) {
            device = std::make_unique<SoftwareDevice>();
            device->open(running_);
            auto deadline = steady_clock::now() + seconds(12);
            auto extend_at = steady_clock::now() + seconds(1);
            while (running_ && steady_clock::now() < deadline) {
                auto available = displays();
                auto selected = std::find_if(available.begin(), available.end(),
                    [](const auto &display) { return display.virtual_display && !display.primary; });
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
                throw std::runtime_error("The CableScreen virtual display did not become active.");
        }
        const auto display = *monitor_;
        CaptureDc dc;
        dc.initialize(display);
        auto image = std::unique_ptr<GdkPixbuf, decltype(&g_object_unref)>(
            gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, display.width, display.height),
            g_object_unref);
        if (!image)
            throw std::runtime_error("Cannot allocate the screen capture buffer.");
        auto *data = gdk_pixbuf_get_pixels(image.get());
        const auto stride = gdk_pixbuf_get_rowstride(image.get());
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
            if (!BitBlt(dc.memory, 0, 0, display.width, display.height, dc.screen,
                        display.x, display.y, SRCCOPY | CAPTUREBLT)) {
                if (++capture_failures >= 10)
                    throw std::runtime_error("Windows screen capture failed repeatedly.");
                std::this_thread::sleep_until(now + interval);
                continue;
            }
            capture_failures = 0;
            GdiFlush();
            auto *source = static_cast<const guchar *>(dc.pixels);
            for (int y = 0; y < display.height; ++y) {
                auto *out = data + y * stride;
                auto *in = source + size_t(y) * display.width * 4;
                for (int x = 0; x < display.width; ++x, in += 4, out += 3) {
                    out[0] = in[2];
                    out[1] = in[1];
                    out[2] = in[0];
                }
            }
            frame(image.get());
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

std::vector<AudioDevice> audio_devices()
{
    std::packaged_task<std::vector<AudioDevice>()> enumerate([] {
        ComApartment apartment;
        check(apartment.result, "Cannot initialize Windows audio.");
        ComPointer<IMMDeviceEnumerator> enumerator;
        ComPointer<IMMDeviceCollection> collection;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), enumerator.out()), "Cannot enumerate Windows audio devices.");
        check(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection.value),
            "Cannot list Windows playback devices.");
        UINT count = 0;
        check(collection->GetCount(&count), "Cannot count Windows playback devices.");
        std::vector<AudioDevice> result{{"Default playback device", ""}};
        for (UINT index = 0; index < count; ++index) {
            ComPointer<IMMDevice> device;
            check(collection->Item(index, &device.value), "Cannot read a Windows playback device.");
            LPWSTR raw_id = nullptr;
            check(device->GetId(&raw_id), "Cannot read a Windows playback device ID.");
            std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(raw_id, CoTaskMemFree);
            ComPointer<IPropertyStore> properties;
            check(device->OpenPropertyStore(STGM_READ, &properties.value),
                "Cannot read Windows playback device properties.");
            PROPVARIANT value;
            PropVariantInit(&value);
            const auto property_result = properties->GetValue(PKEY_Device_FriendlyName, &value);
            if (FAILED(property_result)) {
                PropVariantClear(&value);
                check(property_result, "Cannot read a Windows playback device name.");
            }
            const auto name = value.vt == VT_LPWSTR && value.pwszVal
                ? utf8(value.pwszVal) : utf8(id.get());
            PropVariantClear(&value);
            result.push_back({name, utf8(id.get())});
        }
        return result;
    });
    auto result = enumerate.get_future();
    std::thread(std::move(enumerate)).join();
    return result.get();
}

void initialize_desktop()
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}

std::unique_ptr<Desktop> make_desktop() { return std::make_unique<WindowsDesktop>(); }

void manage_driver(const std::string &action, const std::string &inf_path)
{
    if ((action != "Install" && action != "Remove") || (action == "Install" && inf_path.empty())
        || inf_path.find('"') != std::string::npos)
        throw std::runtime_error("Choose Install with a signed INF, or Remove.");
    auto script = std::unique_ptr<GBytes, decltype(&g_bytes_unref)>(
        g_resources_lookup_data("/com/cablescreen/driver/Manage-Driver.ps1",
            G_RESOURCE_LOOKUP_FLAGS_NONE, nullptr), g_bytes_unref);
    if (!script)
        throw std::runtime_error("Cannot load CableScreen driver management.");
    gsize length = 0;
    auto *source = static_cast<const char *>(g_bytes_get_data(script.get(), &length));
    auto command = L"& {\n" + wide(std::string(source, length)) + L"\n} -Action " + wide(action);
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
    auto encoded = std::unique_ptr<gchar, decltype(&g_free)>(
        g_base64_encode(reinterpret_cast<const guchar *>(command.data()),
            command.size() * sizeof(wchar_t)), g_free);
    wchar_t system[MAX_PATH];
    auto size = GetSystemDirectoryW(system, MAX_PATH);
    if (!size || size >= MAX_PATH)
        throw std::runtime_error("Cannot locate Windows PowerShell.");
    std::wstring shell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    auto arguments = L"-NoProfile -EncodedCommand " + wide(encoded.get());
    auto result = ShellExecuteW(nullptr, L"runas", shell.c_str(), arguments.c_str(), nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32)
        throw std::runtime_error("Windows did not launch driver management.");
}
