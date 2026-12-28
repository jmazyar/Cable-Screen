#include "viewer.h"
#include <httplib.h>
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_ENGINE
#define MA_NO_RESOURCE_MANAGER
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if defined(__ANDROID__)
#include <jni.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#elif defined(__linux__)
#include <gio/gio.h>
#endif

namespace {
#if defined(__ANDROID__)
JavaVM *android_vm = nullptr;
jclass android_activity_class = nullptr;
jmethodID android_keep_screen_on = nullptr;
#endif

class KeepAwake {
public:
    ~KeepAwake() { stop(); }

    bool start(std::string &error)
    {
        stop();
#if defined(__ANDROID__)
        if (!android_vm || !android_activity_class || !android_keep_screen_on) {
            error = "Android screen-awake support is unavailable.";
            return false;
        }
        JNIEnv *env = nullptr;
        bool attached = false;
        const auto state = android_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
        if (state == JNI_EDETACHED) {
            if (android_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
                error = "Cannot attach to the Android activity.";
                return false;
            }
            attached = true;
        } else if (state != JNI_OK) {
            error = "Cannot access the Android activity.";
            return false;
        }
        const auto available = env->CallStaticBooleanMethod(
            android_activity_class, android_keep_screen_on, JNI_TRUE);
        const bool failed = env->ExceptionCheck();
        if (failed)
            env->ExceptionClear();
        if (attached)
            android_vm->DetachCurrentThread();
        if (failed || available != JNI_TRUE) {
            error = "The Android activity is unavailable.";
            return false;
        }
        active_ = true;
        return true;
#elif defined(__APPLE__)
        const auto result = IOPMAssertionCreateWithName(kIOPMAssertionTypeNoDisplaySleep,
            kIOPMAssertionLevelOn, CFSTR("CableScreen Viewer connected"), &assertion_);
        if (result != kIOReturnSuccess) {
            error = "macOS could not prevent display sleep.";
            return false;
        }
        active_ = true;
        return true;
#elif defined(__linux__)
        GError *failure = nullptr;
        bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &failure);
        if (!bus_) {
            error = failure ? failure->message : "Cannot access the desktop session bus.";
            g_clear_error(&failure);
            return false;
        }
        auto *reply = g_dbus_connection_call_sync(bus_, "org.freedesktop.ScreenSaver",
            "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "Inhibit",
            g_variant_new("(ss)", "CableScreen Viewer", "Connected to a host"),
            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &failure);
        if (!reply) {
            error = failure ? failure->message : "The desktop does not support screen inhibition.";
            g_clear_error(&failure);
            g_clear_object(&bus_);
            return false;
        }
        g_variant_get(reply, "(u)", &cookie_);
        g_variant_unref(reply);
        active_ = true;
        return true;
#else
        error = "Screen-awake support is unavailable on this platform.";
        return false;
#endif
    }

    void stop()
    {
        if (!active_)
            return;
#if defined(__ANDROID__)
        JNIEnv *env = nullptr;
        bool attached = false;
        if (android_vm && android_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_EDETACHED
            && android_vm->AttachCurrentThread(&env, nullptr) == JNI_OK)
            attached = true;
        if (env && android_activity_class && android_keep_screen_on)
            env->CallStaticBooleanMethod(android_activity_class, android_keep_screen_on, JNI_FALSE);
        if (env && env->ExceptionCheck())
            env->ExceptionClear();
        if (attached)
            android_vm->DetachCurrentThread();
#elif defined(__APPLE__)
        IOPMAssertionRelease(assertion_);
        assertion_ = kIOPMNullAssertionID;
#elif defined(__linux__)
        if (bus_) {
            GError *failure = nullptr;
            auto *reply = g_dbus_connection_call_sync(bus_, "org.freedesktop.ScreenSaver",
                "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "UnInhibit",
                g_variant_new("(u)", cookie_), nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &failure);
            if (reply)
                g_variant_unref(reply);
            g_clear_error(&failure);
            g_clear_object(&bus_);
            cookie_ = 0;
        }
#endif
        active_ = false;
    }

private:
    bool active_ = false;
#if defined(__ANDROID__)
#elif defined(__APPLE__)
    IOPMAssertionID assertion_ = kIOPMNullAssertionID;
#elif defined(__linux__)
    GDBusConnection *bus_ = nullptr;
    guint cookie_ = 0;
#endif
};

struct Endpoint {
    std::string host;
    int port = 8765;
};

std::optional<Endpoint> parse_endpoint(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == text.npos)
        return {};
    text = text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    if (text.starts_with("http://"))
        text.remove_prefix(7);
    if (text.ends_with('/'))
        text.remove_suffix(1);
    const auto colon = text.find(':');
    auto host = text.substr(0, colon);
    auto octets = host;
    for (int i = 0; i < 4; ++i) {
        auto dot = octets.find('.');
        if ((dot == octets.npos) != (i == 3))
            return {};
        const auto part = octets.substr(0, dot);
        unsigned value = 0;
        const auto result = std::from_chars(part.data(), part.data() + part.size(), value);
        if (result.ec != std::errc{} || result.ptr != part.data() + part.size() || value > 255)
            return {};
        if (i < 3)
            octets.remove_prefix(dot + 1);
    }
    Endpoint endpoint{std::string(host)};
    if (colon != text.npos) {
        const auto port = text.substr(colon + 1);
        const auto result = std::from_chars(port.data(), port.data() + port.size(), endpoint.port);
        if (result.ec != std::errc{} || result.ptr != port.data() + port.size()
            || endpoint.port < 1 || endpoint.port > 65535)
            return {};
    }
    return endpoint;
}

class AudioOutput {
public:
    AudioOutput() : initialized_(ma_context_init(nullptr, 0, nullptr, &context_) == MA_SUCCESS)
    {
        if (!initialized_)
            return;
        ma_device_info *devices = nullptr;
        ma_uint32 count = 0;
        if (ma_context_get_devices(&context_, &devices, &count, nullptr, nullptr) == MA_SUCCESS && count)
            outputs_.assign(devices, devices + count);
    }

    ~AudioOutput()
    {
        stop();
        if (initialized_)
            ma_context_uninit(&context_);
    }

    std::shared_ptr<slint::Model<slint::SharedString>> names() const
    {
        auto model = std::make_shared<slint::VectorModel<slint::SharedString>>();
        model->push_back("System default");
        for (const auto &output : outputs_)
            model->push_back(output.name);
        return model;
    }

    bool start(const Endpoint &endpoint, int index)
    {
        stop();
        if (!initialized_)
            return false;
        auto config = ma_device_config_init(ma_device_type_playback);
        config.playback.format = ma_format_s16;
        config.playback.channels = 2;
        config.sampleRate = 48000;
        if (index > 0 && static_cast<size_t>(index) <= outputs_.size())
            config.playback.pDeviceID = &outputs_[index - 1].id;
        config.pUserData = this;
        config.dataCallback = [](ma_device *device, void *output, const void *, ma_uint32 frames) {
            auto &self = *static_cast<AudioOutput *>(device->pUserData);
            auto *samples = static_cast<int16_t *>(output);
            std::scoped_lock lock(self.mutex_);
            const auto count = std::min<size_t>(frames * 2, self.queue_.size());
            for (size_t i = 0; i < count; ++i) {
                samples[i] = self.queue_.front();
                self.queue_.pop_front();
            }
            std::fill(samples + count, samples + frames * 2, 0);
        };
        if (ma_device_init(&context_, &config, &device_) != MA_SUCCESS)
            return false;
        active_ = true;
        if (ma_device_start(&device_) != MA_SUCCESS) {
            stop();
            return false;
        }
        client_ = std::make_unique<httplib::Client>(endpoint.host, endpoint.port);
        client_->set_connection_timeout(4);
        client_->set_read_timeout(6);
        client_->set_keep_alive(true);
        stopping_ = false;
        worker_ = std::thread([this] { receive(); });
        return true;
    }

    void stop()
    {
        if (worker_.joinable()) {
            stopping_ = true;
            client_->stop();
            worker_.join();
        }
        client_.reset();
        if (active_) {
            ma_device_uninit(&device_);
            active_ = false;
        }
        queue_.clear();
        failed_ = false;
    }

    bool failed()
    {
        std::scoped_lock lock(mutex_);
        return failed_;
    }

private:
    void receive()
    {
        std::string sequence = "0";
        while (!stopping_) {
            std::string pcm;
            auto response = client_->Get("/audio?after=" + sequence,
                [&](const char *bytes, size_t count) {
                    if (count > 192000 - pcm.size() || stopping_)
                        return false;
                    pcm.append(bytes, count);
                    return true;
                });
            if (stopping_)
                return;
            if (response && response->status == 204)
                continue;
            const auto next = response ? response->get_header_value("X-Frame-Sequence") : "";
            std::scoped_lock lock(mutex_);
            if (!response || response->status != 200
                || response->get_header_value("X-Audio-Format") != "48000,2"
                || next.empty() || next.find_first_not_of("0123456789") != next.npos
                || pcm.empty() || pcm.size() % 4 != 0) {
                failed_ = true;
                return;
            }
            sequence = next;
            for (size_t i = 0; i < pcm.size(); i += 2) {
                const auto lo = static_cast<uint8_t>(pcm[i]);
                const auto hi = static_cast<uint8_t>(pcm[i + 1]);
                queue_.push_back(static_cast<int16_t>(lo | (hi << 8)));
            }
            while (queue_.size() > 24000)
                queue_.pop_front();
        }
    }

    ma_context context_{};
    ma_device device_{};
    bool initialized_, active_ = false, failed_ = false;
    std::vector<ma_device_info> outputs_;
    std::mutex mutex_;
    std::deque<int16_t> queue_;
    std::unique_ptr<httplib::Client> client_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};

class Viewer {
public:
    ~Viewer() { disconnect(); }

    void connect(Endpoint endpoint)
    {
        disconnect();
        client_ = std::make_unique<httplib::Client>(endpoint.host, endpoint.port);
        client_->set_connection_timeout(4);
        client_->set_read_timeout(6);
        client_->set_keep_alive(true);
        stopping_ = false;
        worker_ = std::thread([this] { receive(); });
        input_client_ = std::make_unique<httplib::Client>(endpoint.host, endpoint.port);
        input_client_->set_connection_timeout(4);
        input_client_->set_read_timeout(4);
        input_client_->set_keep_alive(true);
        const auto origin = "http://" + endpoint.host
            + (endpoint.port == 80 ? "" : ":" + std::to_string(endpoint.port));
        input_stopping_ = false;
        input_worker_ = std::thread([this, origin] { send_input(origin); });
    }

    void disconnect()
    {
        stop_input();
        if (worker_.joinable()) {
            stopping_ = true;
            client_->stop();
            worker_.join();
        }
        client_.reset();
        frame_.clear();
        failure_.clear();
    }

    void queue_input(std::string event)
    {
        std::scoped_lock lock(input_mutex_);
        if (input_queue_.size() < 32)
            input_queue_.push_back(std::move(event));
        input_ready_.notify_one();
    }

    bool input_failed() { return input_failed_.exchange(false); }

    void stop_input()
    {
        if (input_worker_.joinable()) {
            {
                std::scoped_lock lock(input_mutex_);
                input_stopping_ = true;
            }
            input_ready_.notify_one();
            input_client_->stop();
            input_worker_.join();
        }
        input_client_.reset();
        input_queue_.clear();
        input_failed_ = false;
    }

    void clear_input()
    {
        std::scoped_lock lock(input_mutex_);
        input_queue_.clear();
    }

    std::pair<std::string, std::string> take_update()
    {
        std::scoped_lock lock(mutex_);
        return {std::exchange(frame_, {}), std::exchange(failure_, {})};
    }

private:
    void send_input(const std::string &origin)
    {
        std::string token;
        while (!input_stopping_) {
            std::string event;
            {
                std::unique_lock lock(input_mutex_);
                input_ready_.wait(lock, [&] { return input_stopping_ || !input_queue_.empty(); });
                if (input_stopping_)
                    return;
                event = std::move(input_queue_.front());
                input_queue_.pop_front();
            }
            if (token.empty()) {
                const auto response = input_client_->Get("/input-token");
                if (response && response->status == 200 && response->body.size() == 48
                    && response->body.find_first_not_of("0123456789abcdef") == std::string::npos)
                    token = response->body;
            }
            if (!token.empty() && !input_stopping_) {
                const auto response = input_client_->Post("/input",
                    {{"Origin", origin}, {"X-CableScreen-Input", token}}, event, "application/json");
                if (response && response->status == 204)
                    continue;
                token.clear();
            }
            clear_input();
            input_failed_ = true;
        }
    }

    void receive()
    {
        std::string sequence = "0";
        unsigned retries = 0;
        while (!stopping_) {
            std::string jpeg;
            auto response = client_->Get("/frame?after=" + sequence,
                [&](const char *bytes, size_t count) {
                    constexpr size_t limit = 16 * 1024 * 1024;
                    if (count > limit - jpeg.size() || stopping_)
                        return false;
                    jpeg.append(bytes, count);
                    return true;
                });
            if (stopping_)
                return;
            if ((!response || response->status == 429 || response->status == 503)
                && retries++ < 3) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200 * retries));
                continue;
            }
            if (response && response->status == 204)
                continue;
            std::string next = response ? response->get_header_value("X-Frame-Sequence") : "";
            uint64_t value = 0;
            const auto parsed = std::from_chars(next.data(), next.data() + next.size(), value);
            std::scoped_lock lock(mutex_);
            if (!response || response->status != 200 || jpeg.empty() || value == 0
                || parsed.ec != std::errc{} || parsed.ptr != next.data() + next.size()) {
                failure_ = response ? "The host did not return a video frame."
                                    : "Could not receive video. Check the URL and host firewall.";
                return;
            }
            sequence = std::move(next);
            retries = 0;
            frame_ = std::move(jpeg);
        }
    }

    std::mutex mutex_;
    std::string frame_;
    std::string failure_;
    std::unique_ptr<httplib::Client> client_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
    std::mutex input_mutex_;
    std::condition_variable input_ready_;
    std::deque<std::string> input_queue_;
    std::atomic<bool> input_failed_{false};
    std::unique_ptr<httplib::Client> input_client_;
    std::atomic<bool> input_stopping_{false};
    std::thread input_worker_;
};

std::string json_string(std::string_view value)
{
    std::string result = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char ch : value) {
        if (ch < 32) {
            result += "\\u00";
            result += hex[ch >> 4];
            result += hex[ch & 15];
        } else {
            if (ch == '\\' || ch == '"')
                result += '\\';
            result += static_cast<char>(ch);
        }
    }
    return result + '"';
}

void run_viewer()
{
    auto ui = ViewerWindow::create();
    Viewer viewer;
    AudioOutput audio;
    KeepAwake keep_awake;
    std::optional<Endpoint> connected;
    ui->set_audio_outputs(audio.names());
    slint::Timer timer;
    ui->on_connect([&] {
        const auto endpoint = parse_endpoint(std::string_view(ui->get_address()));
        if (!endpoint) {
            ui->set_status("Enter a host IPv4 address or its HTTP viewer URL.");
            return;
        }
        viewer.connect(*endpoint);
        connected = endpoint;
        std::string wake_error;
        ui->set_wake_status(keep_awake.start(wake_error)
            ? slint::SharedString{}
            : slint::SharedString("Could not keep the screen awake: " + wake_error));
        ui->set_frame(slint::Image{});
        ui->set_connected(true);
        ui->set_status("Connecting…");
    });
    ui->on_disconnect([&] {
        keep_awake.stop();
        audio.stop();
        connected.reset();
        viewer.disconnect();
        ui->set_audio_playing(false);
        ui->set_audio_status("");
        ui->set_wake_status("");
        ui->set_control(false);
        ui->set_frame(slint::Image{});
        ui->set_connected(false);
        ui->set_status("Disconnected.");
    });
    ui->on_mouse_click([&](float x, float y) {
        viewer.queue_input("{\"type\":\"click\",\"button\":0,\"x\":"
            + std::to_string(x) + ",\"y\":" + std::to_string(y) + "}");
    });
    ui->on_key_input([&](const slint::SharedString &key, bool ctrl, bool alt, bool shift) {
        auto boolean = [](bool value) { return value ? "true" : "false"; };
        viewer.queue_input("{\"type\":\"key\",\"key\":" + json_string(std::string_view(key))
            + ",\"ctrl\":" + boolean(ctrl) + ",\"alt\":" + boolean(alt)
            + ",\"shift\":" + boolean(shift) + "}");
    });
    ui->on_toggle_audio([&] {
        if (ui->get_audio_playing()) {
            audio.stop();
            ui->set_audio_playing(false);
            ui->set_audio_status("");
        } else if (connected) {
            const bool started = audio.start(*connected, ui->get_audio_output());
            ui->set_audio_playing(started);
            ui->set_audio_status(started ? "" : "Could not open this audio output.");
        }
    });
    timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(20), [&] {
        if (viewer.input_failed()) {
            ui->set_control(false);
            ui->set_input_status("Windows input is unavailable. Enable remote input on the host.");
        }
        if (!ui->get_control())
            viewer.clear_input();
        if (audio.failed()) {
            audio.stop();
            ui->set_audio_playing(false);
            ui->set_audio_status("Host audio is unavailable. Check Windows audio on the host.");
        }
        auto [frame, failure] = viewer.take_update();
        if (!failure.empty()) {
            keep_awake.stop();
            audio.stop();
            connected.reset();
            viewer.disconnect();
            ui->set_audio_playing(false);
            ui->set_audio_status("");
            ui->set_wake_status("");
            ui->set_control(false);
            ui->set_connected(false);
            ui->set_status(slint::SharedString(failure));
        } else if (!frame.empty()) {
            const auto *pixels = reinterpret_cast<const uint8_t *>(frame.data());
            auto image = slint::Image::load_from_data({pixels, frame.size()}, "jpg");
            if (image.size().width > 0) {
                ui->set_frame(image);
                ui->set_status("Live");
            }
        }
    });
    ui->run();
}
}

#ifdef __ANDROID__
extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *)
{
    JNIEnv *env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
        return JNI_ERR;
    auto local = env->FindClass("com/cablescreen/viewer/CableScreenActivity");
    if (!local)
        return JNI_ERR;
    android_activity_class = reinterpret_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    if (!android_activity_class)
        return JNI_ERR;
    android_keep_screen_on = env->GetStaticMethodID(android_activity_class, "setKeepScreenOn", "(Z)Z");
    if (!android_keep_screen_on)
        return JNI_ERR;
    android_vm = vm;
    return JNI_VERSION_1_6;
}

extern "C" void slint_main() { run_viewer(); }
#else
int main() { run_viewer(); }
#endif
