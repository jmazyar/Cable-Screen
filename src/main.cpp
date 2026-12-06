#include "desktop.hpp"
#include "server.hpp"

#include <gtk/gtk.h>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

#ifndef _WIN32
#include <glib-unix.h>
#include <signal.h>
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

struct Window {
    GtkWindow *window{};
    GtkDropDown *adapter{}, *mode{}, *monitor{}, *resolution{};
    GtkEntry *viewer{}, *url{};
    GtkCheckButton *audio{}, *input{};
    GtkWidget *start{}, *stop{}, *refresh{}, *copy{};
#ifdef _WIN32
    GtkWidget *install_driver{}, *remove_driver{};
#endif
    GtkLabel *status{};
    std::vector<Adapter> addresses;
    std::vector<MonitorInfo> monitors;
    std::unique_ptr<Session> session;
    guint timer = 0;
    bool has_frame = false;
    bool refreshing_adapters = false;
    std::string suggested_viewer;

    ~Window() {
        if (timer)
            g_source_remove(timer);
    }
};

GtkDropDown *dropdown(GtkGrid *grid, int row, const char *label, const char *const *items)
{
    auto *widget = gtk_drop_down_new_from_strings(items);
    gtk_widget_set_hexpand(widget, TRUE);
    auto *caption = gtk_label_new(label);
    gtk_widget_set_halign(caption, GTK_ALIGN_START);
    gtk_grid_attach(grid, caption, 0, row, 1, 1);
    gtk_grid_attach(grid, widget, 1, row, 1, 1);
    return GTK_DROP_DOWN(widget);
}

void status(Window &ui, const std::string &message)
{
    gtk_label_set_text(ui.status, message.c_str());
}

void clear_suggestion(Window &ui)
{
    if (!ui.suggested_viewer.empty() && ui.suggested_viewer == gtk_editable_get_text(GTK_EDITABLE(ui.viewer)))
        gtk_editable_set_text(GTK_EDITABLE(ui.viewer), "");
    ui.suggested_viewer.clear();
}

void refresh(Window &ui, bool suggest = false)
{
    auto selected = gtk_drop_down_get_selected(ui.adapter);
    auto previous = selected < ui.addresses.size() ? ui.addresses[selected] : Adapter{};
    ui.addresses = adapters();
    auto match = std::find_if(ui.addresses.begin(), ui.addresses.end(), [&](const Adapter &adapter) {
        return adapter.name == previous.name && adapter.address == previous.address
            && adapter.index == previous.index;
    });
    auto *addresses = gtk_string_list_new(nullptr);
    for (const auto &adapter : ui.addresses) {
        auto title = adapter.name + " (" + adapter.address + ")";
        gtk_string_list_append(addresses, title.c_str());
    }
    ui.refreshing_adapters = true;
    gtk_drop_down_set_model(ui.adapter, G_LIST_MODEL(addresses));
    g_object_unref(addresses);
    if (match != ui.addresses.end())
        gtk_drop_down_set_selected(ui.adapter, guint(match - ui.addresses.begin()));
    ui.refreshing_adapters = false;

    ui.monitors = displays();
    auto *monitors = gtk_string_list_new(nullptr);
    gtk_string_list_append(monitors, use_portal() ? "Choose in system picker" : "Automatic");
    for (const auto &display : ui.monitors) {
        auto title = std::to_string(display.index) + " · " + display.name + " · "
            + std::to_string(display.width) + " × " + std::to_string(display.height)
            + (display.primary ? " (primary)" : "");
        gtk_string_list_append(monitors, title.c_str());
    }
    gtk_drop_down_set_model(ui.monitor, G_LIST_MODEL(monitors));
    g_object_unref(monitors);
    gtk_drop_down_set_selected(ui.monitor, 0);

    if (!suggest)
        return;
    clear_suggestion(ui);
    if (match == ui.addresses.end()) {
        status(ui, "Select the adapter connected to the viewer, then click Refresh.");
        return;
    }
    if (*gtk_editable_get_text(GTK_EDITABLE(ui.viewer))) {
        status(ui, "Adapters and displays refreshed. Your viewer address was kept.");
        return;
    }
    if (match->address == "127.0.0.1") {
        status(ui, "Loopback is selected. Leave the viewer address blank to test on this computer.");
        return;
    }
    auto candidates = viewer_candidates(*match);
    if (candidates.size() == 1) {
        ui.suggested_viewer = candidates.front();
        gtk_editable_set_text(GTK_EDITABLE(ui.viewer), ui.suggested_viewer.c_str());
        status(ui, "Suggested viewer IP. Verify it on the viewer device before starting.");
    } else if (candidates.empty()) {
        status(ui, "No viewer IP found on this adapter. Connect the viewer or enter its IPv4 address.");
    } else {
        status(ui, "Multiple devices found on this adapter. Enter the viewer’s IPv4 address.");
    }
}

void active(Window &ui, bool enabled)
{
    gtk_widget_set_sensitive(ui.start, !enabled);
    gtk_widget_set_sensitive(ui.stop, enabled);
    gtk_widget_set_sensitive(ui.refresh, !enabled);
    gtk_widget_set_sensitive(ui.copy, enabled);
#ifdef _WIN32
    gtk_widget_set_sensitive(ui.install_driver, !enabled);
    gtk_widget_set_sensitive(ui.remove_driver, !enabled);
#endif
    gtk_widget_set_sensitive(GTK_WIDGET(ui.adapter), !enabled);
    gtk_widget_set_sensitive(GTK_WIDGET(ui.viewer), !enabled);
    gtk_widget_set_sensitive(GTK_WIDGET(ui.mode), !enabled);
    gtk_widget_set_sensitive(GTK_WIDGET(ui.monitor), !enabled && !use_portal());
    gtk_widget_set_sensitive(GTK_WIDGET(ui.resolution), !enabled);
    if (ui.audio) {
        gtk_widget_set_sensitive(GTK_WIDGET(ui.audio), !enabled);
        gtk_widget_set_sensitive(GTK_WIDGET(ui.input), !enabled);
    }
}

void stop(Window &ui)
{
    if (ui.timer) {
        g_source_remove(ui.timer);
        ui.timer = 0;
    }
    ui.session.reset();
    ui.has_frame = false;
    gtk_editable_set_text(GTK_EDITABLE(ui.url), "");
    active(ui, false);
    status(ui, "Host stopped.");
}

void start(Window &ui)
{
    auto adapter = gtk_drop_down_get_selected(ui.adapter);
    if (adapter >= ui.addresses.size()) {
        status(ui, "Select a network adapter.");
        return;
    }
    Options options;
    options.bind = ui.addresses[adapter].address;
    const auto *viewer = gtk_editable_get_text(GTK_EDITABLE(ui.viewer));
    options.viewer = viewer;
    if (options.viewer.empty() && options.bind == "127.0.0.1")
        options.viewer = options.bind;
    auto mode = gtk_drop_down_get_selected(ui.mode);
    options.extended = mode != 0;
    options.virtual_display = mode == 2;
    auto monitor = gtk_drop_down_get_selected(ui.monitor);
    if (!options.virtual_display && monitor > 0 && monitor <= ui.monitors.size())
        options.monitor = ui.monitors[monitor - 1].index;
    switch (gtk_drop_down_get_selected(ui.resolution)) {
    case 1: options.width = 1920; options.height = 1200; break;
    case 2: options.width = 1280; options.height = 800; break;
    }
    options.audio = ui.audio && gtk_check_button_get_active(ui.audio);
    options.input = ui.input && gtk_check_button_get_active(ui.input);
    try {
        ui.session = std::make_unique<Session>(options);
    } catch (const std::exception &error) {
        status(ui, error.what());
        return;
    }
    gtk_editable_set_text(GTK_EDITABLE(ui.url), (ui.session->server.url() + "/").c_str());
    active(ui, true);
    status(ui, use_portal() ? "Choose a display in the system screen-sharing picker." : "Waiting for screen capture…");
    ui.timer = g_timeout_add(250, +[](gpointer data) -> gboolean {
        auto &ui = *static_cast<Window *>(data);
        auto video = ui.session->video.read();
        if (!video.error.empty()) {
            auto error = video.error;
            ui.timer = 0;
            stop(ui);
            status(ui, error);
            return G_SOURCE_REMOVE;
        }
        auto audio = ui.session->audio.read();
        if (!audio.error.empty()) {
            status(ui, "Audio unavailable. " + audio.error);
        } else if (video.sequence && !ui.has_frame) {
            ui.has_frame = true;
            status(ui, "Streaming. Open the viewer URL in your browser.");
        }
        return G_SOURCE_CONTINUE;
    }, &ui);
}

enum class ActionIcon { start, stop, refresh, copy, install, remove };

GtkWidget *icon_button(ActionIcon icon, const char *label)
{
    auto *button = gtk_button_new();
    auto *content = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    gtk_widget_set_halign(GTK_WIDGET(content), GTK_ALIGN_CENTER);
    auto *image = GTK_DRAWING_AREA(gtk_drawing_area_new());
    gtk_drawing_area_set_content_width(image, 16);
    gtk_drawing_area_set_content_height(image, 16);
    gtk_drawing_area_set_draw_func(image, +[](GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data) {
        GdkRGBA color;
        gtk_widget_get_color(GTK_WIDGET(area), &color);
        gdk_cairo_set_source_rgba(cr, &color);
        cairo_translate(cr, (width - 16) / 2.0, (height - 16) / 2.0);
        cairo_set_line_width(cr, 1.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        switch (static_cast<ActionIcon>(GPOINTER_TO_INT(data))) {
        case ActionIcon::start:
            cairo_move_to(cr, 5, 2.5);
            cairo_line_to(cr, 13, 8);
            cairo_line_to(cr, 5, 13.5);
            cairo_close_path(cr);
            cairo_fill(cr);
            break;
        case ActionIcon::stop:
            cairo_rectangle(cr, 3.5, 3.5, 9, 9);
            cairo_fill(cr);
            break;
        case ActionIcon::refresh:
            cairo_arc(cr, 8, 8, 5, 0.1, 5.5);
            cairo_stroke(cr);
            cairo_move_to(cr, 12.5, 2);
            cairo_line_to(cr, 12.5, 5.5);
            cairo_line_to(cr, 9, 5.5);
            cairo_stroke(cr);
            break;
        case ActionIcon::copy:
            cairo_move_to(cr, 4, 11);
            cairo_line_to(cr, 2.5, 11);
            cairo_line_to(cr, 2.5, 2.5);
            cairo_line_to(cr, 9.5, 2.5);
            cairo_line_to(cr, 9.5, 4);
            cairo_rectangle(cr, 6, 5.5, 7.5, 8);
            cairo_stroke(cr);
            break;
        case ActionIcon::install:
        case ActionIcon::remove:
            cairo_move_to(cr, 3, 10.5);
            cairo_line_to(cr, 3, 13.5);
            cairo_line_to(cr, 13, 13.5);
            cairo_line_to(cr, 13, 10.5);
            cairo_move_to(cr, 8, 2.5);
            cairo_line_to(cr, 8, 9.5);
            if (static_cast<ActionIcon>(GPOINTER_TO_INT(data)) == ActionIcon::install) {
                cairo_move_to(cr, 5, 6.5);
                cairo_line_to(cr, 8, 9.5);
                cairo_line_to(cr, 11, 6.5);
            } else {
                cairo_move_to(cr, 5, 5.5);
                cairo_line_to(cr, 8, 2.5);
                cairo_line_to(cr, 11, 5.5);
            }
            cairo_stroke(cr);
            break;
        }
    }, GINT_TO_POINTER(static_cast<int>(icon)), nullptr);
    gtk_box_append(content, GTK_WIDGET(image));
    gtk_box_append(content, gtk_label_new(label));
    gtk_button_set_child(GTK_BUTTON(button), GTK_WIDGET(content));
    return button;
}

void activate(GtkApplication *app, gpointer)
{
    if (auto *window = gtk_application_get_active_window(app)) {
        gtk_window_present(window);
        return;
    }
    auto *window = GTK_WINDOW(gtk_application_window_new(app));
    auto *state = new Window;
    auto &ui = *state;
    ui.window = window;
    g_object_set_data_full(G_OBJECT(window), "cablescreen", state,
                           +[](gpointer ptr) { delete static_cast<Window *>(ptr); });
    gtk_window_set_title(window, "CableScreen");
    gtk_window_set_default_size(window, 720, 470);
    gtk_widget_add_css_class(GTK_WIDGET(window), "cablescreen-window");
    auto *display = gtk_widget_get_display(GTK_WIDGET(window));
    auto *theme = gtk_icon_theme_get_for_display(display);
    gtk_icon_theme_add_resource_path(theme, "/com/cablescreen/icons");
    gtk_window_set_icon_name(window, "com.cablescreen.host");
    auto *style = gtk_css_provider_new();
    gtk_css_provider_load_from_resource(style, "/com/cablescreen/window.css");
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(style),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(style);
    auto *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    auto *scroll = GTK_SCROLLED_WINDOW(gtk_scrolled_window_new());
    gtk_scrolled_window_set_policy(scroll, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(scroll, box);
    gtk_window_set_child(window, GTK_WIDGET(scroll));
    auto *banner = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14));
    gtk_widget_add_css_class(GTK_WIDGET(banner), "cablescreen-banner");
    auto *logo = gtk_image_new_from_resource("/com/cablescreen/icons/128x128/apps/com.cablescreen.host.png");
    gtk_image_set_pixel_size(GTK_IMAGE(logo), 58);
    gtk_box_append(banner, logo);
    auto *heading = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 4));
    gtk_widget_set_valign(GTK_WIDGET(heading), GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(GTK_WIDGET(heading), TRUE);
    auto *title = gtk_label_new("CableScreen");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_widget_add_css_class(title, "cablescreen-brand");
    gtk_box_append(heading, title);
    ui.status = GTK_LABEL(gtk_label_new("Ready to stream."));
    gtk_label_set_wrap(ui.status, TRUE);
    gtk_label_set_xalign(ui.status, 0);
    gtk_widget_add_css_class(GTK_WIDGET(ui.status), "cablescreen-status");
    gtk_box_append(heading, GTK_WIDGET(ui.status));
    gtk_box_append(banner, GTK_WIDGET(heading));
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(banner));

    auto *grid = GTK_GRID(gtk_grid_new());
    gtk_grid_set_row_spacing(grid, 10);
    gtk_grid_set_column_spacing(grid, 12);
    gtk_widget_add_css_class(GTK_WIDGET(grid), "cablescreen-settings");
    auto *settings = GTK_FRAME(gtk_frame_new(nullptr));
    gtk_frame_set_child(settings, GTK_WIDGET(grid));
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(settings));

    const char *empty[] = {nullptr};
#ifdef _WIN32
    const char *modes[] = {"Mirror", "Existing display", "Extend with CableScreen driver", nullptr};
#else
    const char *modes[] = {"Mirror", "Existing display", nullptr};
#endif
    const char *portal_modes[] = {"Choose in system picker", nullptr};
    const char *resolutions[] = {"2560 × 1600", "1920 × 1200", "1280 × 800", nullptr};
    ui.adapter = dropdown(grid, 0, "Host network adapter", empty);
    auto *viewer_label = gtk_label_new("Viewer IPv4 address");
    gtk_widget_set_halign(viewer_label, GTK_ALIGN_START);
    gtk_grid_attach(grid, viewer_label, 0, 1, 1, 1);
    ui.viewer = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_placeholder_text(ui.viewer, "Address of the device running the browser");
    gtk_grid_attach(grid, GTK_WIDGET(ui.viewer), 1, 1, 1, 1);
    ui.mode = dropdown(grid, 2, "Display mode", use_portal() ? portal_modes : modes);
    ui.monitor = dropdown(grid, 3, "Display", empty);
    ui.resolution = dropdown(grid, 4, "Maximum resolution", resolutions);
#ifdef _WIN32
    auto *options = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(options));
    ui.audio = GTK_CHECK_BUTTON(gtk_check_button_new_with_label("Windows audio"));
    gtk_check_button_set_active(ui.audio, TRUE);
    gtk_box_append(options, GTK_WIDGET(ui.audio));
    ui.input = GTK_CHECK_BUTTON(gtk_check_button_new_with_label("Allow remote keyboard and mouse"));
    gtk_box_append(options, GTK_WIDGET(ui.input));
    auto *driver_buttons = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(driver_buttons));
    ui.install_driver = icon_button(ActionIcon::install, "Install virtual display driver");
    ui.remove_driver = icon_button(ActionIcon::remove, "Remove driver");
    gtk_box_append(driver_buttons, ui.install_driver);
    gtk_box_append(driver_buttons, ui.remove_driver);
    g_signal_connect(ui.install_driver, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        auto &ui = *static_cast<Window *>(data);
        auto *dialog = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dialog, "Choose the signed CableScreen driver INF");
        gtk_file_dialog_set_accept_label(dialog, "Install");
        auto *filter = gtk_file_filter_new();
        gtk_file_filter_add_pattern(filter, "CableScreenVirtualDisplay.inf");
        auto *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
        g_list_store_append(filters, filter);
        gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
        g_object_unref(filters);
        g_object_unref(filter);
        auto *window = new GWeakRef;
        g_weak_ref_init(window, G_OBJECT(ui.window));
        gtk_file_dialog_open(dialog, ui.window, nullptr,
            +[](GObject *object, GAsyncResult *result, gpointer data) {
                auto *weak = static_cast<GWeakRef *>(data);
                auto *window = G_OBJECT(g_weak_ref_get(weak));
                g_weak_ref_clear(weak);
                delete weak;
                auto *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(object), result, nullptr);
                if (window && file) {
                    auto &ui = *static_cast<Window *>(g_object_get_data(window, "cablescreen"));
                    if (!ui.session) {
                        auto *path = g_file_get_path(file);
                        try {
                            manage_driver("Install", path ? path : "");
                            status(ui, "Follow the Windows driver installation prompt.");
                        } catch (const std::exception &error) {
                            status(ui, error.what());
                        }
                        g_free(path);
                    }
                }
                g_clear_object(&file);
                g_clear_object(&window);
            }, window);
        g_object_unref(dialog);
    }), &ui);
    g_signal_connect(ui.remove_driver, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        auto &ui = *static_cast<Window *>(data);
        try {
            manage_driver("Remove");
            status(ui, "Follow the Windows driver removal prompt.");
        } catch (const std::exception &error) {
            status(ui, error.what());
        }
    }), &ui);
#endif
    auto *buttons = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(buttons));
    gtk_widget_add_css_class(GTK_WIDGET(buttons), "cablescreen-actions");
    ui.start = icon_button(ActionIcon::start, "Start");
    gtk_widget_add_css_class(ui.start, "suggested-action");
    ui.stop = icon_button(ActionIcon::stop, "Stop");
    ui.refresh = icon_button(ActionIcon::refresh, "Refresh adapters and displays");
    gtk_widget_set_tooltip_text(ui.refresh, "Refresh adapters and displays and look up a viewer IP");
    gtk_box_append(buttons, ui.start);
    gtk_box_append(buttons, ui.stop);
    gtk_box_append(buttons, ui.refresh);
    g_signal_connect(ui.start, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) {
        start(*static_cast<Window *>(p));
    }), state);
    g_signal_connect(ui.stop, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) {
        stop(*static_cast<Window *>(p));
    }), state);
    g_signal_connect(ui.refresh, "clicked", G_CALLBACK(+[](GtkButton *, gpointer p) {
        refresh(*static_cast<Window *>(p), true);
    }), state);
    g_signal_connect(ui.adapter, "notify::selected", G_CALLBACK(+[](GObject *, GParamSpec *, gpointer p) {
        auto &ui = *static_cast<Window *>(p);
        if (!ui.refreshing_adapters && !ui.suggested_viewer.empty()) {
            clear_suggestion(ui);
            status(ui, "Adapter changed. Click Refresh to look up a viewer IP.");
        }
    }), state);

    ui.url = GTK_ENTRY(gtk_entry_new());
    gtk_editable_set_editable(GTK_EDITABLE(ui.url), FALSE);
    gtk_entry_set_placeholder_text(ui.url, "Viewer URL");
    gtk_widget_set_hexpand(GTK_WIDGET(ui.url), TRUE);
    auto *viewer_link = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(viewer_link, GTK_WIDGET(ui.url));
    ui.copy = icon_button(ActionIcon::copy, "Copy URL");
    gtk_box_append(viewer_link, ui.copy);
    g_signal_connect(ui.copy, "clicked", G_CALLBACK(+[](GtkButton *button, gpointer data) {
        auto &ui = *static_cast<Window *>(data);
        auto *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(button));
        gdk_clipboard_set_text(clipboard, gtk_editable_get_text(GTK_EDITABLE(ui.url)));
        status(ui, "Viewer URL copied.");
    }), &ui);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(viewer_link));
    refresh(ui);
    active(ui, false);
    gtk_window_present(window);
}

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
    // Report failed startup or capture from the event loop so asynchronous backends can finish.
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
}

int main(int argc, char **argv)
{
#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
    initialize_desktop();
#endif
    try {
        if (argc > 1)
            return command_line(argc, argv);
        auto *app = gtk_application_new("com.cablescreen.host", G_APPLICATION_NON_UNIQUE);
        g_signal_connect(app, "activate", G_CALLBACK(activate), nullptr);
        int result = g_application_run(G_APPLICATION(app), argc, argv);
        g_object_unref(app);
        return result;
    } catch (const std::exception &error) {
        g_printerr("%s\n", error.what());
        return 1;
    }
}
