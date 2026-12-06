#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#ifdef __linux__
#include <sys/random.h>
#include <cerrno>
#endif
#endif

#include "desktop.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <jpeglib.h>
#include <stdexcept>

MonitorInfo choose_display(const Options &options, const std::vector<MonitorInfo> &available)
{
    std::vector<MonitorInfo> candidates;
    for (const auto &display : available) {
        if (options.virtual_display && !display.virtual_display)
            continue;
        if (options.extended && display.primary)
            continue;
        if (!options.extended && !options.monitor && !display.primary)
            continue;
        if (options.monitor && options.monitor != display.index)
            continue;
        candidates.push_back(display);
    }
    if (candidates.empty())
        throw std::runtime_error("The requested display is unavailable.");
    if (candidates.size() > 1)
        throw std::runtime_error("Select the secondary display to stream.");
    return candidates.front();
}

namespace {
struct JpegEncoder {
    jpeg_compress_struct compressor{};
    jpeg_error_mgr errors{};
    std::jmp_buf recovery;
    unsigned char *data = nullptr;
    unsigned long size = 0;

    static void fail(j_common_ptr compressor) {
        auto *encoder = static_cast<JpegEncoder *>(compressor->client_data);
        std::longjmp(encoder->recovery, 1);
    }

    ~JpegEncoder() {
        jpeg_destroy_compress(&compressor);
        std::free(data);
    }
};
}

GBytes *encode_frame(GdkPixbuf *source, const Options &options)
{
    auto width = gdk_pixbuf_get_width(source);
    auto height = gdk_pixbuf_get_height(source);
    double scale = std::min({1.0, double(options.width) / width, double(options.height) / height});
    auto *image = source;
    if (scale < 1)
        image = gdk_pixbuf_scale_simple(source, std::max(1, int(width * scale)),
            std::max(1, int(height * scale)), GDK_INTERP_BILINEAR);
    if (!image)
        return nullptr;
    std::unique_ptr<GdkPixbuf, decltype(&g_object_unref)> scaled(image != source ? image : nullptr, g_object_unref);
    auto encoder = std::make_unique<JpegEncoder>();
    auto &jpeg = encoder->compressor;
    jpeg.err = jpeg_std_error(&encoder->errors);
    jpeg.client_data = encoder.get();
    encoder->errors.error_exit = JpegEncoder::fail;
    if (setjmp(encoder->recovery))
        return nullptr;
    jpeg_create_compress(&jpeg);
    jpeg_mem_dest(&jpeg, &encoder->data, &encoder->size);
    jpeg.image_width = gdk_pixbuf_get_width(image);
    jpeg.image_height = gdk_pixbuf_get_height(image);
    jpeg.input_components = 3;
    jpeg.in_color_space = JCS_RGB;
    jpeg_set_defaults(&jpeg);
    jpeg_set_quality(&jpeg, options.quality, TRUE);
    jpeg_start_compress(&jpeg, TRUE);
    auto *pixels = gdk_pixbuf_get_pixels(image);
    int stride = gdk_pixbuf_get_rowstride(image);
    while (jpeg.next_scanline < jpeg.image_height) {
        auto *row = pixels + jpeg.next_scanline * stride;
        jpeg_write_scanlines(&jpeg, &row, 1);
    }
    jpeg_finish_compress(&jpeg);
    auto *result = g_bytes_new_with_free_func(encoder->data, encoder->size, std::free, encoder->data);
    encoder->data = nullptr;
    return result;
}

std::vector<Adapter> adapters()
{
    std::vector<Adapter> result;
#ifdef _WIN32
    ULONG size = 15000;
    std::vector<unsigned char> buffer(size);
    auto *first = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data());
    auto status = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
        GAA_FLAG_SKIP_DNS_SERVER, nullptr, first, &size);
    if (status == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        first = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data());
        status = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
            GAA_FLAG_SKIP_DNS_SERVER, nullptr, first, &size);
    }
    if (status == NO_ERROR) {
        for (auto *adapter = first; adapter; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
                continue;
            auto *name = g_utf16_to_utf8(reinterpret_cast<const gunichar2 *>(adapter->FriendlyName),
                                        -1, nullptr, nullptr, nullptr);
            for (auto *entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
                char address[INET_ADDRSTRLEN];
                auto *ip = reinterpret_cast<sockaddr_in *>(entry->Address.lpSockaddr);
                if (InetNtopA(AF_INET, &ip->sin_addr, address, sizeof(address)))
                    result.push_back({name ? name : "Adapter", address});
            }
            g_free(name);
        }
    }
#else
    ifaddrs *first = nullptr;
    if (getifaddrs(&first) == 0) {
        for (auto *adapter = first; adapter; adapter = adapter->ifa_next) {
            if (!adapter->ifa_addr || adapter->ifa_addr->sa_family != AF_INET
                || !(adapter->ifa_flags & IFF_UP) || (adapter->ifa_flags & IFF_LOOPBACK))
                continue;
            char address[INET_ADDRSTRLEN];
            auto *ip = reinterpret_cast<sockaddr_in *>(adapter->ifa_addr);
            if (inet_ntop(AF_INET, &ip->sin_addr, address, sizeof(address)))
                result.push_back({adapter->ifa_name, address});
        }
        freeifaddrs(first);
    }
#endif
    result.push_back({"Loopback", "127.0.0.1"});
    return result;
}

std::string random_token()
{
    std::array<unsigned char, 24> bytes;
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), bytes.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw std::runtime_error("Cannot generate a remote input token.");
#elif defined(__APPLE__)
    arc4random_buf(bytes.data(), bytes.size());
#else
    size_t offset = 0;
    while (offset < bytes.size()) {
        auto count = getrandom(bytes.data() + offset, bytes.size() - offset, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            throw std::runtime_error("Cannot generate a remote input token.");
        offset += count;
    }
#endif
    std::string token;
    for (auto byte : bytes) {
        token += "0123456789abcdef"[byte >> 4];
        token += "0123456789abcdef"[byte & 15];
    }
    return token;
}

#ifndef __linux__
bool use_portal() { return false; }
#endif
