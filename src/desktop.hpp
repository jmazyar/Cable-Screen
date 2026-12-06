#pragma once

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct MonitorInfo {
    int index;
    std::string name;
    int x, y, width, height;
    bool primary;
    bool virtual_display = false;
};

struct Options {
    std::string bind = "127.0.0.1";
    std::string viewer = "127.0.0.1";
    std::string tls_certificate;
    std::string tls_private_key;
    std::string audio_device_id;
    unsigned port = 8765;
    int monitor = 0;
    int width = 2560, height = 1600, fps = 30, quality = 90;
    bool extended = false, virtual_display = false, audio = false, input = false;
};

struct Adapter {
    std::string name;
    std::string address;
    std::uint32_t netmask = 0;
    unsigned index = 0;
};

struct AudioDevice {
    std::string name;
    std::string id;
};

using VideoFrame = std::function<void(GdkPixbuf *)>;
using AudioFrame = std::function<void(GBytes *, std::string)>;
using CaptureError = std::function<void(std::string)>;

class Desktop {
public:
    virtual ~Desktop() = default;
    virtual void start(const Options &, VideoFrame, AudioFrame, CaptureError, CaptureError) = 0;
    virtual bool input(const char *, gsize) { return false; }
};

std::unique_ptr<Desktop> make_desktop();
std::vector<MonitorInfo> displays();
std::vector<Adapter> adapters();
std::vector<std::string> viewer_candidates(const Adapter &);
std::vector<AudioDevice> audio_devices();
MonitorInfo choose_display(const Options &, const std::vector<MonitorInfo> &);
std::string random_token();
GBytes *encode_frame(GdkPixbuf *, const Options &);
void initialize_desktop();
void manage_driver(const std::string &action, const std::string &inf_path = {});
