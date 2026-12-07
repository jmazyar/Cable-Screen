#pragma once

#include <cstddef>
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

// A captured frame in 32-bit BGRX layout, top row first.
struct Image {
    int width = 0, height = 0;
    std::size_t stride = 0;
    const unsigned char *pixels = nullptr;
};

using VideoFrame = std::function<void(const Image &)>;
using AudioFrame = std::function<void(std::string bytes, std::string format)>;
using CaptureError = std::function<void(std::string)>;

class Desktop {
public:
    virtual ~Desktop() = default;
    virtual void start(const Options &, VideoFrame, AudioFrame, CaptureError, CaptureError) = 0;
    virtual bool input(const char *, std::size_t) { return false; }
};

std::unique_ptr<Desktop> make_desktop();
std::vector<MonitorInfo> displays();
std::vector<Adapter> adapters();
std::vector<std::string> viewer_candidates(const Adapter &);
MonitorInfo choose_display(const Options &, const std::vector<MonitorInfo> &);
std::string random_token();

// Reuses one libjpeg compressor for every frame of a stream.
class JpegEncoder {
public:
    explicit JpegEncoder(int quality);
    ~JpegEncoder();
    JpegEncoder(const JpegEncoder &) = delete;
    JpegEncoder &operator=(const JpegEncoder &) = delete;
    // Returns an empty string if encoding fails.
    std::string encode(const Image &);

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Largest size that fits the stream limits while keeping the aspect ratio.
void fit_frame(const Options &, int width, int height, int &out_width, int &out_height);
std::string utf8(const wchar_t *);
std::wstring wide(const std::string &);
// True if Windows can stream host audio while the host's own speakers are muted.
bool host_speakers_mutable();
void initialize_desktop();
void manage_driver(const std::string &action, const std::string &inf_path = {});
