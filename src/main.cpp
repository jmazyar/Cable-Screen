#include "desktop.hpp"
#include "server.hpp"
#include "main.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>

#ifndef _WIN32
#include <glib-unix.h>
#include <signal.h>
#else
#include <commdlg.h>
#include <shellapi.h>
#include <windows.h>
#endif

namespace {
class Session {
public:
    explicit Session(const Options &options)
        : desktop(make_desktop()),
          server(video, options.audio ? &audio : nullptr,
                 options.input ? Server::Input([this](auto bytes, auto size) {
                     auto frame = video.read();
                     return frame.sequence && frame.error.empty() && desktop->input(bytes, size);
                 }) : Server::Input{}, options.input ? random_token() : "")
    {
        server.listen(options.bind, options.viewer, options.port);
        desktop->start(options, [this, options](GdkPixbuf *image) {
            if (auto *bytes = encode_frame(image, options))
                video.publish(bytes);
            else
                video.fail("Cannot encode a screen frame.");
        }, [this](GBytes *bytes, std::string format) {
            audio.publish(bytes, std::move(format));
        }, [this](std::string error) {
            video.fail(std::move(error));
        }, [this](std::string error) {
            audio.fail(std::move(error));
        });
    }

    ~Session() { desktop.reset(); }
    Frames video, audio;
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
    std::vector<std::string> monitor_items{use_portal() ? "Choose in system picker" : "Automatic"};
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
    options.audio = state.ui->get_audio_enabled();
    options.input = state.ui->get_input_enabled();

    try {
        state.session = std::make_unique<Session>(options);
    } catch (const std::exception &error) {
        status(state, error.what());
        return;
    }
    state.ui->set_viewer_url(slint::SharedString(state.session->server.url() + "/"));
    state.ui->set_running(true);
    status(state, use_portal()
        ? "Choose a display in the system screen-sharing picker."
        : "Waiting for screen capture...");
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
            status(state, "Streaming. Open the viewer URL in your browser.");
        }
    });
}

#ifdef _WIN32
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
            data_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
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
#endif

int command_line(int argc, char **argv)
{
    Options options;
    gchar *bind = nullptr, *viewer = nullptr;
    gint port = options.port;
    gboolean mirror = FALSE, extended = FALSE, virtual_display = FALSE, audio = FALSE, input = FALSE;
    gboolean list = FALSE, version = FALSE;
#ifdef _WIN32
    gchar *driver = nullptr, *inf = nullptr;
#endif
    GOptionEntry entries[] = {
        {"bind", 0, 0, G_OPTION_ARG_STRING, &bind, "Host IPv4 address", "IP"},
        {"viewer-ip", 0, 0, G_OPTION_ARG_STRING, &viewer, "Allowed viewer IPv4 address", "IP"},
        {"port", 0, 0, G_OPTION_ARG_INT, &port, "Listen port (0 for automatic, default 8765)", "PORT"},
        {"monitor", 0, 0, G_OPTION_ARG_INT, &options.monitor, "Display index", "INDEX"},
        {"width", 0, 0, G_OPTION_ARG_INT, &options.width, "Maximum width", "PIXELS"},
        {"height", 0, 0, G_OPTION_ARG_INT, &options.height, "Maximum height", "PIXELS"},
        {"fps", 0, 0, G_OPTION_ARG_INT, &options.fps, "Maximum frames per second", "FPS"},
        {"quality", 0, 0, G_OPTION_ARG_INT, &options.quality, "JPEG quality", "QUALITY"},
        {"mirror", 0, 0, G_OPTION_ARG_NONE, &mirror, "Mirror the primary display", nullptr},
        {"extended", 0, 0, G_OPTION_ARG_NONE, &extended, "Stream a secondary display", nullptr},
#ifdef _WIN32
        {"virtual-display", 0, 0, G_OPTION_ARG_NONE, &virtual_display, "Use the CableScreen driver", nullptr},
        {"audio", 0, 0, G_OPTION_ARG_NONE, &audio, "Stream Windows playback audio", nullptr},
        {"input", 0, 0, G_OPTION_ARG_NONE, &input, "Allow remote keyboard and mouse", nullptr},
        {"driver", 0, 0, G_OPTION_ARG_STRING, &driver, "Manage the Windows driver (Install or Remove)", "ACTION"},
        {"inf", 0, 0, G_OPTION_ARG_FILENAME, &inf, "Path to signed driver INF", "PATH"},
#endif
        {"list-monitors", 0, 0, G_OPTION_ARG_NONE, &list, "List available displays", nullptr},
        {"version", 0, 0, G_OPTION_ARG_NONE, &version, "Show the app version", nullptr},
        {},
    };
    auto *parser = g_option_context_new("— CableScreen host");
    g_option_context_add_main_entries(parser, entries, nullptr);
    GError *error = nullptr;
    bool parsed = g_option_context_parse(parser, &argc, &argv, &error);
    g_option_context_free(parser);
    const bool viewer_given = viewer != nullptr;
    if (bind)
        options.bind = bind;
    if (viewer)
        options.viewer = viewer;
    g_free(bind);
    g_free(viewer);
#ifdef _WIN32
    std::string driver_action = driver ? driver : "", inf_path = inf ? inf : "";
    g_free(driver);
    g_free(inf);
#endif
    if (!parsed) {
        std::string message = error->message;
        g_error_free(error);
        throw std::runtime_error(message);
    }
    if (argc != 1)
        throw std::runtime_error("Unexpected arguments. Use --help for options.");
    if (version) {
        g_print("CableScreen " CABLESCREEN_VERSION "\n");
        return 0;
    }
#ifdef _WIN32
    if (!driver_action.empty()) {
        manage_driver(driver_action, inf_path);
        return 0;
    }
#endif
    if (list) {
        if (use_portal())
            g_print("Select a display in the system picker when streaming starts.\n");
        for (const auto &display : displays())
            g_print("%d %s %dx%d%s\n", display.index, display.name.c_str(),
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
    options.port = port;
    options.extended = extended || virtual_display;
    options.virtual_display = virtual_display;
    options.audio = audio;
    options.input = input;
    Session session(options);
    g_print("Open %s/ in your browser.\n", session.server.url().c_str());
    std::fflush(stdout);
    auto *loop = g_main_loop_new(nullptr, FALSE);
#ifndef _WIN32
    auto quit = +[](gpointer data) -> gboolean {
        g_main_loop_quit(static_cast<GMainLoop *>(data));
        return G_SOURCE_CONTINUE;
    };
    auto interrupt = g_unix_signal_add(SIGINT, quit, loop);
    auto terminate = g_unix_signal_add(SIGTERM, quit, loop);
#endif
    struct Monitor { Session *session; GMainLoop *loop; bool failed = false; } monitor{&session, loop};
    auto timer = g_timeout_add(250, +[](gpointer data) -> gboolean {
        auto &monitor = *static_cast<Monitor *>(data);
        auto error = monitor.session->video.read().error;
        if (!error.empty()) {
            monitor.failed = true;
            g_printerr("%s\n", error.c_str());
            g_main_loop_quit(monitor.loop);
        }
        return G_SOURCE_CONTINUE;
    }, &monitor);
    g_main_loop_run(loop);
    g_source_remove(timer);
#ifndef _WIN32
    g_source_remove(interrupt);
    g_source_remove(terminate);
#endif
    g_main_loop_unref(loop);
    return monitor.failed ? 1 : 0;
}

int run_gui()
{
    auto ui = MainWindow::create();
    slint::Timer server_events;
    server_events.start(slint::TimerMode::Repeated, std::chrono::milliseconds(8), [] {
        for (int i = 0; i < 32 && g_main_context_iteration(nullptr, FALSE); ++i) {}
    });
    WindowState state(ui);
    ui->set_is_windows(
#ifdef _WIN32
        true
#else
        false
#endif
    );
#ifdef _WIN32
    ui->set_audio_enabled(true);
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
        const auto result = ShellExecuteW(nullptr, L"open",
            L"https://github.com/VirtualDrivers/Virtual-Display-Driver/releases",
            nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) <= 32)
            status(state, "Could not open the signed driver download page.");
        else
            status(state, "After installing the driver and adding a monitor, refresh and choose Existing display.");
    });
#endif
    if (use_portal())
        ui->set_mode_items(model_from({"Choose in system picker"}));
#ifdef _WIN32
    else
        ui->set_mode_items(model_from({"Mirror", "Existing display", "Extend with CableScreen driver"}));
#else
    else
        ui->set_mode_items(model_from({"Mirror", "Existing display"}));
#endif
    ui->set_monitor_selectable(!use_portal());
    ui->set_audio_enabled(
#ifdef _WIN32
        true
#else
        false
#endif
    );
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
    refresh(state);
#ifdef _WIN32
    if (tray) {
        ui->show();
        slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
        return 0;
    }
#endif
    ui->run();
    return 0;
}
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    if (argc > 1) {
        if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
            FILE *stream;
            freopen_s(&stream, "CONOUT$", "w", stdout);
            freopen_s(&stream, "CONOUT$", "w", stderr);
        }
    }
#endif
#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
    initialize_desktop();
#endif
    try {
        if (argc > 1)
            return command_line(argc, argv);
        return run_gui();
    } catch (const std::exception &error) {
#ifdef _WIN32
        if (argc == 1) {
            const auto message = std::string("CableScreen could not start:\n") + error.what();
            MessageBoxA(nullptr, message.c_str(), "CableScreen", MB_OK | MB_ICONERROR);
        } else {
            g_printerr("%s\n", error.what());
        }
#else
        g_printerr("%s\n", error.what());
#endif
        return 1;
    }
}
