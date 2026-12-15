#include "desktop.hpp"
#include "server.hpp"
#include "main.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>

namespace {
class Session {
public:
    explicit Session(const Options &options)
        : desktop(make_desktop()),
          server(video, options.audio ? &audio : nullptr,
                 options.input ? Server::Input([this](auto bytes, auto size) {
                     auto frame = video.read();
                     return frame.sequence && frame.error.empty() && desktop->input(bytes, size);
                 }) : Server::Input{}, options.input ? random_token() : "",
                 options.tls_certificate, options.tls_private_key)
    {
        audio_to_viewer = options.audio;
        server.listen(options.bind, options.viewer, static_cast<std::uint16_t>(options.port));
        // The encoder lives in the capture callback, which always runs on the capture thread.
        auto encoder = std::make_shared<JpegEncoder>(options.quality);
        desktop->start(options, [this, encoder](const Image &image) {
            auto bytes = encoder->encode(image);
            if (!bytes.empty())
                video.publish(std::move(bytes));
            else
                video.fail("Cannot encode a screen frame.");
        }, [this](std::string bytes, std::string format) {
            audio.publish(std::move(bytes), std::move(format));
        }, [this](std::string error) {
            video.fail(std::move(error));
        }, [this](std::string error) {
            audio.fail(std::move(error));
        });
    }

    ~Session()
    {
        // HTTP handlers run on worker threads; stop them before the desktop they call into goes away.
        server.stop();
        desktop.reset();
    }
    Frames video, audio;
    bool audio_to_viewer = false;
    std::unique_ptr<Desktop> desktop;
    Server server;
};

std::shared_ptr<slint::Model<slint::SharedString>> model_from(const std::vector<std::string> &items)
{
    auto model = std::make_shared<slint::VectorModel<slint::SharedString>>();
    for (const auto &item : items)
        model->push_back(slint::SharedString(item));
    return model;
}

struct WindowState {
    explicit WindowState(slint::ComponentHandle<MainWindow> handle) : ui(std::move(handle)) {}

    slint::ComponentHandle<MainWindow> ui;
    std::vector<Adapter> addresses;
    std::vector<MonitorInfo> monitors;
    std::unique_ptr<Session> session;
    slint::Timer timer;
    bool has_frame = false;
    bool refreshing_adapters = false;
    std::string suggested_viewer;
};

void status(WindowState &state, const std::string &message)
{
    state.ui->set_status_text(slint::SharedString(message));
}

void clear_suggestion(WindowState &state)
{
    if (!state.suggested_viewer.empty()
        && std::string(state.ui->get_viewer_ip()) == state.suggested_viewer)
        state.ui->set_viewer_ip("");
    state.suggested_viewer.clear();
}

void discover(WindowState &state)
{
    clear_suggestion(state);
    state.ui->set_viewer_candidates(model_from({}));
    const auto selected = state.ui->get_adapter_index();
    if (selected < 0 || static_cast<size_t>(selected) >= state.addresses.size())
        return;
    const auto &adapter = state.addresses[static_cast<size_t>(selected)];
    if (adapter.address == "127.0.0.1") {
        status(state, "Loopback is selected. Leave the viewer address blank for a local test.");
        return;
    }
    const auto candidates = viewer_candidates(adapter);
    state.ui->set_viewer_candidates(model_from(candidates));
    if (candidates.size() == 1 && std::string(state.ui->get_viewer_ip()).empty()) {
        state.suggested_viewer = candidates.front();
        state.ui->set_viewer_ip(slint::SharedString(state.suggested_viewer));
        status(state, "Suggested viewer IP. Verify it before starting.");
    } else if (candidates.size() > 1) {
        status(state, "Choose a discovered viewer or enter an IPv4 address.");
    } else if (std::string(state.ui->get_viewer_ip()).empty()) {
        status(state, "No viewer IP found on this adapter. Enter the viewer’s IPv4 address.");
    } else {
        status(state, "Viewer address ready.");
    }
}

void refresh(WindowState &state, bool suggest = false)
{
    const auto selected = state.ui->get_adapter_index();
    const auto previous = selected >= 0 && static_cast<size_t>(selected) < state.addresses.size()
        ? state.addresses[static_cast<size_t>(selected)] : Adapter{};

    state.addresses = adapters();
    auto match = std::find_if(state.addresses.begin(), state.addresses.end(), [&](const Adapter &adapter) {
        return adapter.name == previous.name && adapter.address == previous.address
            && adapter.index == previous.index;
    });

    std::vector<std::string> adapter_items;
    for (const auto &adapter : state.addresses)
        adapter_items.push_back(adapter.name + " (" + adapter.address + ")");
    state.refreshing_adapters = true;
    state.ui->set_adapter_items(model_from(adapter_items));
    if (match != state.addresses.end())
        state.ui->set_adapter_index(static_cast<int>(match - state.addresses.begin()));
    else if (!state.addresses.empty())
        state.ui->set_adapter_index(0);
    state.refreshing_adapters = false;

    state.monitors = displays();
    std::vector<std::string> monitor_items{"Automatic"};
    for (const auto &display : state.monitors) {
        monitor_items.push_back(std::to_string(display.index) + " · " + display.name + " · "
            + std::to_string(display.width) + " × " + std::to_string(display.height)
            + (display.primary ? " (primary)" : ""));
    }
    state.ui->set_monitor_items(model_from(monitor_items));
    state.ui->set_monitor_index(0);

    if (suggest)
        discover(state);
}

void stop(WindowState &state)
{
    state.timer.stop();
    state.session.reset();
    state.has_frame = false;
    state.ui->set_viewer_url("");
    state.ui->set_native_url("");
    state.ui->set_running(false);
    status(state, "Host stopped.");
}

void start(WindowState &state)
{
    const auto adapter = state.ui->get_adapter_index();
    if (adapter < 0 || static_cast<size_t>(adapter) >= state.addresses.size()) {
        status(state, "Select a network adapter.");
        return;
    }

    Options options;
    options.bind = state.addresses[static_cast<size_t>(adapter)].address;
    options.viewer = std::string(state.ui->get_viewer_ip());
    if (options.viewer.empty() && options.bind == "127.0.0.1")
        options.viewer = options.bind;

    const auto mode = state.ui->get_mode_index();
    options.extended = mode != 0;
    options.virtual_display = mode == 2;
    const auto monitor = state.ui->get_monitor_index();
    if (!options.virtual_display && monitor > 0
        && static_cast<size_t>(monitor) <= state.monitors.size())
        options.monitor = state.monitors[static_cast<size_t>(monitor - 1)].index;
    switch (state.ui->get_resolution_index()) {
    case 1: options.width = 1920; options.height = 1200; break;
    case 2: options.width = 1280; options.height = 800; break;
    }
    switch (state.ui->get_video_profile()) {
    case 0: options.fps = 20; options.quality = 78; break;
    case 2: options.quality = 95; break;
    }
    options.audio = state.ui->get_audio_output() == 1;
    options.input = state.ui->get_input_enabled();
    options.tls_certificate = std::string(state.ui->get_tls_certificate_path());
    options.tls_private_key = std::string(state.ui->get_tls_private_key_path());

    try {
        state.session = std::make_unique<Session>(options);
    } catch (const std::exception &error) {
        status(state, error.what());
        return;
    }
    state.ui->set_viewer_url(slint::SharedString(state.session->server.url() + "/"));
    state.ui->set_native_url(slint::SharedString(state.session->server.native_url() + "/"));
    state.ui->set_running(true);
    status(state, "Waiting for screen capture...");
    state.timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(250), [&state] {
        if (!state.session)
            return;
        const auto video = state.session->video.read();
        if (!video.error.empty()) {
            const auto error = video.error;
            stop(state);
            status(state, error);
            return;
        }
        const auto audio = state.session->audio.read();
        if (!audio.error.empty()) {
            status(state, "Audio unavailable. " + audio.error);
        } else if (video.sequence && !state.has_frame) {
            state.has_frame = true;
            std::string message = "Streaming. Open the viewer URL on the viewer device.";
            if (state.session->audio_to_viewer)
                message += host_speakers_mutable()
                    ? " Audio plays on the viewer; host speakers are muted until you stop."
                    : " Audio plays on the viewer and, on this Windows version, also on the host.";
            status(state, message);
        }
    });
}

std::string choose_driver_inf()
{
    wchar_t path[MAX_PATH]{};
    constexpr wchar_t filter[] =
        L"CableScreen virtual display driver\0CableScreenVirtualDisplay.inf\0All files\0*.*\0";
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = path;
    dialog.nMaxFile = MAX_PATH;
    dialog.lpstrTitle = L"Choose the signed CableScreen driver INF";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) {
        if (CommDlgExtendedError())
            throw std::runtime_error("Windows could not open the driver file picker.");
        return {};
    }
    const auto size = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1)
        throw std::runtime_error("Cannot read the selected driver path.");
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, path, -1, result.data(), size, nullptr, nullptr);
    result.pop_back();
    return result;
}

class TrayIcon {
public:
    explicit TrayIcon(std::function<void()> restore, std::function<void()> quit)
        : restore_(std::move(restore)), quit_(std::move(quit))
    {
        WNDCLASSW klass{};
        klass.lpfnWndProc = procedure;
        klass.hInstance = GetModuleHandleW(nullptr);
        klass.lpszClassName = L"CableScreenTrayWindow";
        if (!RegisterClassW(&klass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("Cannot register the Windows tray window.");
        window_ = CreateWindowExW(0, klass.lpszClassName, L"CableScreen", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, klass.hInstance, this);
        if (!window_)
            throw std::runtime_error("Cannot create the Windows tray window.");

        data_.cbSize = sizeof(data_);
        data_.hWnd = window_;
        data_.uID = 1;
        data_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        data_.uCallbackMessage = tray_message;
        data_.hIcon = LoadIconW(klass.hInstance, MAKEINTRESOURCEW(1));
        if (!data_.hIcon)
            data_.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
        wcscpy_s(data_.szTip, L"CableScreen");
        if (!Shell_NotifyIconW(NIM_ADD, &data_)) {
            DestroyWindow(window_);
            window_ = nullptr;
            throw std::runtime_error("Cannot add CableScreen to the Windows notification area.");
        }
    }

    ~TrayIcon()
    {
        if (window_) {
            Shell_NotifyIconW(NIM_DELETE, &data_);
            DestroyWindow(window_);
        }
        UnregisterClassW(L"CableScreenTrayWindow", GetModuleHandleW(nullptr));
    }

    TrayIcon(const TrayIcon &) = delete;
    TrayIcon &operator=(const TrayIcon &) = delete;

private:
    static constexpr UINT tray_message = WM_APP + 17;
    HWND window_{};
    NOTIFYICONDATAW data_{};
    std::function<void()> restore_;
    std::function<void()> quit_;

    void show_menu()
    {
        POINT point{};
        GetCursorPos(&point);
        auto menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 1, L"Show CableScreen");
        AppendMenuW(menu, MF_STRING, 2, L"Exit");
        SetForegroundWindow(window_);
        const auto selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
            point.x, point.y, 0, window_, nullptr);
        DestroyMenu(menu);
        PostMessageW(window_, WM_NULL, 0, 0);
        if (selected == 1)
            restore_();
        else if (selected == 2)
            quit_();
    }

    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
    {
        auto *self = reinterpret_cast<TrayIcon *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            auto *create = reinterpret_cast<CREATESTRUCTW *>(lparam);
            self = static_cast<TrayIcon *>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self)
            return DefWindowProcW(window, message, wparam, lparam);
        if (message == tray_message) {
            if (lparam == WM_LBUTTONUP || lparam == WM_LBUTTONDBLCLK)
                self->restore_();
            else if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU)
                self->show_menu();
            return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }
};

std::atomic<bool> interrupted = false;

BOOL WINAPI console_handler(DWORD)
{
    interrupted = true;
    return TRUE;
}

constexpr const char *usage = R"(Usage: CableScreen [OPTION...] — CableScreen host

  --bind IP              Host IPv4 address
  --viewer-ip IP         Allowed viewer IPv4 address
  --port PORT            Listen port (0 for automatic, default 8765)
  --monitor INDEX        Display index
  --width PIXELS         Maximum width
  --height PIXELS        Maximum height
  --fps FPS              Maximum frames per second
  --quality QUALITY      JPEG quality
  --mirror               Mirror the primary display
  --extended             Stream a secondary display
  --virtual-display      Add a virtual monitor for the stream and extend to it
  --audio                Play host audio on the viewer instead of the host
  --input                Allow remote keyboard, mouse, touch and pen
  --tls-cert PATH        TLS certificate in PEM format
  --tls-key PATH         TLS private key in PEM format
  --driver ACTION        Manage the virtual display driver: Download (fetch and
                         install the signed driver), Install (with --inf) or Remove
  --inf PATH             Path to a signed CableScreen driver INF
  --list-monitors        List available displays
  --version              Show the app version
  -h, --help             Show this help
)";

// Minimal GNU-style parser: accepts "--name value" and "--name=value".
class Arguments {
public:
    Arguments(int argc, char **argv) : arguments_(argv + 1, argv + argc) {}

    bool done() const { return index_ >= arguments_.size(); }

    std::string_view next()
    {
        std::string_view argument = arguments_[index_++];
        inline_value_.reset();
        if (const auto equals = argument.find('='); argument.starts_with("--") && equals != std::string_view::npos) {
            inline_value_ = std::string(argument.substr(equals + 1));
            argument = argument.substr(0, equals);
        }
        current_ = argument;
        return argument;
    }

    std::string text()
    {
        if (inline_value_)
            return *std::exchange(inline_value_, std::nullopt);
        if (done())
            throw std::runtime_error("Missing value for " + current_ + ".");
        return arguments_[index_++];
    }

    int integer()
    {
        const auto value = text();
        int result = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
        if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
            throw std::runtime_error("Invalid number for " + current_ + ": " + value);
        return result;
    }

    void flag() const
    {
        if (inline_value_)
            throw std::runtime_error(current_ + " does not take a value.");
    }

private:
    std::vector<std::string> arguments_;
    size_t index_ = 0;
    std::string current_;
    std::optional<std::string> inline_value_;
};

int command_line(int argc, char **argv)
{
    Options options;
    int port = static_cast<int>(options.port);
    bool viewer_given = false, mirror = false, extended = false, virtual_display = false;
    bool list = false;
    std::string driver_action, inf_path;
    Arguments arguments(argc, argv);
    while (!arguments.done()) {
        const auto name = arguments.next();
        if (name == "--bind") options.bind = arguments.text();
        else if (name == "--viewer-ip") { options.viewer = arguments.text(); viewer_given = true; }
        else if (name == "--port") port = arguments.integer();
        else if (name == "--monitor") options.monitor = arguments.integer();
        else if (name == "--width") options.width = arguments.integer();
        else if (name == "--height") options.height = arguments.integer();
        else if (name == "--fps") options.fps = arguments.integer();
        else if (name == "--quality") options.quality = arguments.integer();
        else if (name == "--tls-cert") options.tls_certificate = arguments.text();
        else if (name == "--tls-key") options.tls_private_key = arguments.text();
        else if (name == "--driver") driver_action = arguments.text();
        else if (name == "--inf") inf_path = arguments.text();
        else if (name == "--mirror") { arguments.flag(); mirror = true; }
        else if (name == "--extended") { arguments.flag(); extended = true; }
        else if (name == "--virtual-display") { arguments.flag(); virtual_display = true; }
        else if (name == "--audio") { arguments.flag(); options.audio = true; }
        else if (name == "--input") { arguments.flag(); options.input = true; }
        else if (name == "--list-monitors") { arguments.flag(); list = true; }
        else if (name == "--version") {
            std::printf("CableScreen " CABLESCREEN_VERSION "\n");
            return 0;
        } else if (name == "--help" || name == "-h") {
            std::fputs(usage, stdout);
            return 0;
        } else {
            throw std::runtime_error("Unknown option " + std::string(name) + ". Use --help for options.");
        }
    }
    if (!driver_action.empty()) {
        manage_driver(driver_action, inf_path);
        return 0;
    }
    if (list) {
        for (const auto &display : displays())
            std::printf("%d %s %dx%d%s\n", display.index, display.name.c_str(),
                display.width, display.height, display.primary ? " PRIMARY" : "");
        return 0;
    }
    if (mirror + extended + virtual_display > 1 || (virtual_display && options.monitor))
        throw std::runtime_error("Select one display mode. Virtual Extend chooses its own monitor.");
    if (port < 0 || port > 65535 || options.fps < 1 || options.fps > 60 || options.monitor < 0
        || options.width < 64 || options.width > 7680 || options.height < 64 || options.height > 4320
        || options.quality < 1 || options.quality > 95)
        throw std::runtime_error("Invalid port, FPS, monitor, resolution or JPEG quality.");
    if (options.bind != "127.0.0.1" && !viewer_given)
        throw std::runtime_error("Specify the viewer IPv4 address with --viewer-ip.");
    if (options.tls_certificate.empty() != options.tls_private_key.empty())
        throw std::runtime_error("Specify both --tls-cert and --tls-key.");
    if (!options.tls_certificate.empty() && port == 65535)
        throw std::runtime_error("HTTPS needs the next port for native viewers; choose a port below 65535.");
    options.port = static_cast<unsigned>(port);
    options.extended = extended || virtual_display;
    options.virtual_display = virtual_display;
    Session session(options);
    std::printf("Open %s/ in your browser.\n", session.server.url().c_str());
    if (session.server.native_url() != session.server.url())
        std::printf("Open %s/ in the native viewer.\n", session.server.native_url().c_str());
    std::printf("Press Ctrl+C to stop.\n");
    std::fflush(stdout);
    SetConsoleCtrlHandler(console_handler, TRUE);
    while (!interrupted) {
        const auto error = session.video.read().error;
        if (!error.empty()) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return 0;
}

int run_gui()
{
    auto ui = MainWindow::create();
    WindowState state(ui);
    std::unique_ptr<TrayIcon> tray;
    try {
        tray = std::make_unique<TrayIcon>([&ui] { ui->show(); }, [] { slint::quit_event_loop(); });
        ui->set_tray_available(true);
        ui->on_minimize_to_tray_requested([&ui] { ui->hide(); });
    } catch (const std::exception &error) {
        status(state, error.what());
    }
    ui->on_install_driver_requested([&state] {
        if (state.session) {
            status(state, "Stop the stream before changing the display driver.");
            return;
        }
        try {
            auto path = choose_driver_inf();
            if (path.empty()) {
                status(state, "Driver installation cancelled.");
                return;
            }
            manage_driver("Install", path);
            status(state, "Follow the Windows driver installation prompt.");
        } catch (const std::exception &error) {
            status(state, error.what());
        }
    });
    ui->on_remove_driver_requested([&state] {
        try {
            manage_driver("Remove");
            status(state, "Follow the Windows driver removal prompt.");
        } catch (const std::exception &error) {
            status(state, error.what());
        }
    });
    ui->on_download_driver_requested([&state] {
        if (state.session) {
            status(state, "Stop the stream before changing the display driver.");
            return;
        }
        try {
            manage_driver("Download");
            status(state, "Approve the Windows prompt. When the driver is installed, choose Extend with virtual display and Start.");
        } catch (const std::exception &error) {
            status(state, error.what());
        }
    });
    ui->set_mode_items(model_from({"Mirror", "Existing display", "Extend with virtual display"}));
    ui->on_start_requested([&state] { start(state); });
    ui->on_stop_requested([&state] { stop(state); });
    ui->on_refresh_requested([&state] { refresh(state, true); });
    ui->on_adapter_selection_changed([&state] {
        if (!state.refreshing_adapters)
            discover(state);
    });
    ui->on_viewer_selected([&state](slint::SharedString value) {
        state.suggested_viewer = std::string(value);
        state.ui->set_viewer_ip(value);
    });
    // Closing the window quits the app; Minimize to tray is the way to keep it running.
    ui->window().on_close_requested([] {
        slint::quit_event_loop();
        return slint::CloseRequestResponse::HideWindow;
    });
    refresh(state, true);
    if (tray) {
        ui->show();
        slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
        return 0;
    }
    ui->run();
    return 0;
}

}

int main(int argc, char **argv)
{
    if (argc > 1) {
        if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
            FILE *stream;
            freopen_s(&stream, "CONOUT$", "w", stdout);
            freopen_s(&stream, "CONOUT$", "w", stderr);
        }
    }
    try {
        initialize_desktop();
        if (argc > 1)
            return command_line(argc, argv);
        return run_gui();
    } catch (const std::exception &error) {
        if (argc == 1) {
            const auto message = std::string("CableScreen could not start:\n") + error.what();
            MessageBoxA(nullptr, message.c_str(), "CableScreen", MB_OK | MB_ICONERROR);
        } else {
            std::fprintf(stderr, "%s\n", error.what());
        }
        return 1;
    }
}
