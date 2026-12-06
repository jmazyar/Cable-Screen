#include "desktop.hpp"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <libportal/portal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace {
using XConnection = std::unique_ptr<::Display, decltype(&XCloseDisplay)>;

std::vector<MonitorInfo> enumerate(::Display *connection)
{
    auto root = DefaultRootWindow(connection);
    int count = 0, major = 0, minor = 0;
    auto *monitors = XRRQueryVersion(connection, &major, &minor)
        && (major > 1 || (major == 1 && minor >= 5))
        ? XRRGetMonitors(connection, root, True, &count) : nullptr;
    std::vector<MonitorInfo> result;
    bool primary = false;
    for (int i = 0; i < count; ++i) {
        const auto &m = monitors[i];
        auto *name = XGetAtomName(connection, m.name);
        result.push_back({i + 1, name ? name : "Display", m.x, m.y, m.width, m.height, bool(m.primary)});
        if (name)
            XFree(name);
        primary |= bool(m.primary);
    }
    if (monitors)
        XRRFreeMonitors(monitors);
    if (result.empty()) {
        auto *screen = DefaultScreenOfDisplay(connection);
        result.push_back({1, "X11 desktop", 0, 0, WidthOfScreen(screen), HeightOfScreen(screen), true});
    } else if (!primary) {
        result.front().primary = true;
    }
    return result;
}

unsigned channel(unsigned long pixel, unsigned long mask)
{
    if (!mask)
        return 0;
    auto shift = __builtin_ctzl(mask);
    return ((pixel & mask) >> shift) * 255 / (mask >> shift);
}

class X11Desktop final : public Desktop {
public:
    ~X11Desktop() override {
        running_ = false;
        if (worker_.joinable())
            worker_.join();
    }

    void start(const Options &options, VideoFrame frame, AudioFrame, CaptureError error, CaptureError) override
    {
        XConnection connection(XOpenDisplay(nullptr), XCloseDisplay);
        if (!connection)
            throw std::runtime_error("Cannot open the X11 display.");
        auto display = choose_display(options, enumerate(connection.get()));
        running_ = true;
        worker_ = std::thread([this, display, connection = std::move(connection), fps = options.fps,
                               frame = std::move(frame), error = std::move(error)] {
            using namespace std::chrono;
            auto next_check = steady_clock::now() + seconds(1);
            auto root = DefaultRootWindow(connection.get());
            while (running_) {
                auto now = steady_clock::now();
                if (now >= next_check) {
                    const auto current = enumerate(connection.get());
                    bool found = false;
                    for (const auto &candidate : current) {
                        if (candidate.name == display.name && candidate.x == display.x && candidate.y == display.y
                            && candidate.width == display.width && candidate.height == display.height)
                            found = true;
                    }
                    if (!found) {
                        error("The X11 display layout changed. Restart the stream.");
                        return;
                    }
                    next_check = now + seconds(1);
                }
                XWindowAttributes attributes{};
                if (!XGetWindowAttributes(connection.get(), root, &attributes)
                    || display.x < 0 || display.y < 0 || display.x + display.width > attributes.width
                    || display.y + display.height > attributes.height) {
                    error("The selected X11 display is outside the desktop.");
                    return;
                }
                auto *image = XGetImage(connection.get(), root, display.x, display.y, display.width,
                                        display.height, AllPlanes, ZPixmap);
                if (!image) {
                    error("X11 screen capture failed.");
                    return;
                }
                auto *pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, display.width, display.height);
                auto *pixels = gdk_pixbuf_get_pixels(pixbuf);
                const auto stride = gdk_pixbuf_get_rowstride(pixbuf);
                const bool bgrx = image->bits_per_pixel == 32 && image->byte_order == LSBFirst
                    && image->red_mask == 0xff0000 && image->green_mask == 0xff00 && image->blue_mask == 0xff;
                for (int y = 0; y < display.height; ++y) {
                    auto *row = pixels + y * stride;
                    if (bgrx) {
                        auto *source = reinterpret_cast<const guchar *>(image->data) + y * image->bytes_per_line;
                        for (int x = 0; x < display.width; ++x, source += 4, row += 3) {
                            row[0] = source[2];
                            row[1] = source[1];
                            row[2] = source[0];
                        }
                    } else {
                        for (int x = 0; x < display.width; ++x) {
                            auto pixel = XGetPixel(image, x, y);
                            *row++ = channel(pixel, image->red_mask);
                            *row++ = channel(pixel, image->green_mask);
                            *row++ = channel(pixel, image->blue_mask);
                        }
                    }
                }
                XDestroyImage(image);
                frame(pixbuf);
                g_object_unref(pixbuf);
                std::this_thread::sleep_until(now + microseconds(1000000 / fps));
            }
        });
    }

private:
    std::atomic<bool> running_ = false;
    std::thread worker_;
};

struct PortalCapture {
    VideoFrame frame;
    CaptureError error;
    XdpPortal *portal = nullptr;
    XdpSession *session = nullptr;
    GCancellable *cancel = g_cancellable_new();
    GstElement *pipeline = nullptr;
    guint bus_watch = 0;
    int fd = -1;
    bool stopped = false;
    int fps = 30;
    gint64 last = 0;

    void stop() {
        stopped = true;
        g_cancellable_cancel(cancel);
        if (bus_watch)
            g_source_remove(bus_watch);
        if (pipeline) {
            gst_element_set_state(pipeline, GST_STATE_NULL);
            gst_object_unref(pipeline);
        }
        if (session) {
            g_signal_handlers_disconnect_by_data(session, this);
            xdp_session_close(session);
            g_object_unref(session);
        }
        if (fd >= 0)
            close(fd);
        g_clear_object(&portal);
        g_clear_object(&cancel);
    }

    void fail(GError *detail, const char *fallback) {
        if (!stopped)
            error(detail ? detail->message : fallback);
        g_clear_error(&detail);
    }

    static GstFlowReturn sample(GstAppSink *sink, gpointer data) {
        auto &self = *static_cast<PortalCapture *>(data);
        auto *sample = gst_app_sink_pull_sample(sink);
        if (!sample)
            return GST_FLOW_EOS;
        auto now = g_get_monotonic_time();
        GstVideoInfo info;
        GstVideoFrame pixels;
        if (now - self.last >= G_TIME_SPAN_SECOND / self.fps
            && gst_video_info_from_caps(&info, gst_sample_get_caps(sample))
            && gst_video_frame_map(&pixels, &info, gst_sample_get_buffer(sample), GST_MAP_READ)) {
            auto *image = gdk_pixbuf_new_from_data(
                static_cast<const guchar *>(GST_VIDEO_FRAME_PLANE_DATA(&pixels, 0)), GDK_COLORSPACE_RGB,
                FALSE, 8, GST_VIDEO_INFO_WIDTH(&info), GST_VIDEO_INFO_HEIGHT(&info),
                GST_VIDEO_FRAME_PLANE_STRIDE(&pixels, 0), nullptr, nullptr);
            self.last = now;
            self.frame(image);
            g_object_unref(image);
            gst_video_frame_unmap(&pixels);
        }
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    void play() {
        auto *streams = xdp_session_get_streams(session);
        guint32 node = 0;
        GVariant *properties = nullptr;
        if (!streams || !g_variant_n_children(streams)) {
            fail(nullptr, "The screen-sharing portal returned no display.");
            return;
        }
        g_variant_get_child(streams, 0, "(u@a{sv})", &node, &properties);
        g_variant_unref(properties);
        fd = xdp_session_open_pipewire_remote(session);
        if (fd < 0) {
            fail(nullptr, "Cannot open the portal's PipeWire stream.");
            return;
        }
        auto description = "pipewiresrc fd=" + std::to_string(fd) + " path=" + std::to_string(node)
            + " ! videoconvert ! video/x-raw,format=RGB ! appsink name=frames drop=true max-buffers=1 sync=false";
        GError *detail = nullptr;
        pipeline = gst_parse_launch(description.c_str(), &detail);
        if (detail || !pipeline) {
            fail(detail, "Cannot start PipeWire capture.");
            return;
        }
        auto *sink = gst_bin_get_by_name(GST_BIN(pipeline), "frames");
        GstAppSinkCallbacks callbacks{};
        callbacks.new_sample = sample;
        gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, this, nullptr);
        gst_object_unref(sink);
        auto *bus = gst_element_get_bus(pipeline);
        bus_watch = gst_bus_add_watch(bus, +[](GstBus *, GstMessage *message, gpointer data) -> gboolean {
            auto &self = *static_cast<PortalCapture *>(data);
            if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
                GError *error = nullptr;
                gst_message_parse_error(message, &error, nullptr);
                self.fail(error, "PipeWire capture failed.");
            } else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
                self.fail(nullptr, "The screen-sharing session ended.");
            }
            return G_SOURCE_CONTINUE;
        }, this);
        gst_object_unref(bus);
        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
            fail(nullptr, "Cannot start the PipeWire pipeline.");
    }
};

using PortalRef = std::shared_ptr<PortalCapture>;

class WaylandDesktop final : public Desktop {
public:
    ~WaylandDesktop() override {
        if (capture_)
            capture_->stop();
    }

    void start(const Options &options, VideoFrame frame, AudioFrame, CaptureError error, CaptureError) override
    {
        if (options.monitor || options.extended)
            throw std::runtime_error("On Wayland, select the display in the system picker.");
        GError *detail = nullptr;
        if (!gst_init_check(nullptr, nullptr, &detail)) {
            std::string message = detail->message;
            g_error_free(detail);
            throw std::runtime_error(message);
        }
        auto *source = gst_element_factory_find("pipewiresrc");
        if (!source)
            throw std::runtime_error("Install the GStreamer PipeWire plugin to share a Wayland display.");
        gst_object_unref(source);

        capture_ = std::make_shared<PortalCapture>();
        auto &capture = *capture_;
        capture.frame = std::move(frame);
        capture.error = std::move(error);
        capture.fps = options.fps;
        capture.portal = xdp_portal_new();
        if (!capture.portal)
            throw std::runtime_error("Cannot connect to the desktop screen-sharing portal.");
        xdp_portal_create_screencast_session(capture.portal, XDP_OUTPUT_MONITOR,
            XDP_SCREENCAST_FLAG_NONE, XDP_CURSOR_MODE_HIDDEN, XDP_PERSIST_MODE_NONE, nullptr,
            capture.cancel, +[](GObject *object, GAsyncResult *result, gpointer data) {
                std::unique_ptr<PortalRef> owner(static_cast<PortalRef *>(data));
                auto &self = **owner;
                GError *error = nullptr;
                auto *session = xdp_portal_create_screencast_session_finish(XDP_PORTAL(object), result, &error);
                if (self.stopped || !session) {
                    if (session) {
                        xdp_session_close(session);
                        g_object_unref(session);
                    }
                    self.fail(error, "Cannot create a screen-sharing session.");
                    return;
                }
                self.session = session;
                g_signal_connect(session, "closed", G_CALLBACK(+[](XdpSession *, gpointer data) {
                    static_cast<PortalCapture *>(data)->fail(nullptr, "The screen-sharing session ended.");
                }), &self);
                xdp_session_start(session, nullptr, self.cancel,
                    +[](GObject *object, GAsyncResult *result, gpointer data) {
                        std::unique_ptr<PortalRef> owner(static_cast<PortalRef *>(data));
                        auto &self = **owner;
                        GError *error = nullptr;
                        auto started = xdp_session_start_finish(XDP_SESSION(object), result, &error);
                        if (!started || self.stopped) {
                            self.fail(error, "Screen sharing was cancelled.");
                            return;
                        }
                        self.play();
                    }, new PortalRef(*owner));
            }, new PortalRef(capture_));
    }

private:
    PortalRef capture_;
};
}

bool use_portal()
{
    auto *backend = g_getenv("GDK_BACKEND");
    if (backend && std::strcmp(backend, "x11") == 0)
        return false;
    return (g_getenv("WAYLAND_DISPLAY") && *g_getenv("WAYLAND_DISPLAY"))
        || g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0;
}

void initialize_desktop() { XInitThreads(); }

std::vector<MonitorInfo> displays()
{
    if (use_portal())
        return {};
    XConnection connection(XOpenDisplay(nullptr), XCloseDisplay);
    return connection ? enumerate(connection.get()) : std::vector<MonitorInfo>{};
}

std::unique_ptr<Desktop> make_desktop()
{
    if (use_portal())
        return std::make_unique<WaylandDesktop>();
    return std::make_unique<X11Desktop>();
}
