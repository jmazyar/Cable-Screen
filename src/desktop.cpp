#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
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
#ifndef _WIN32
#include <fstream>
#include <sstream>
#endif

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
                if (InetNtopA(AF_INET, &ip->sin_addr, address, sizeof(address))) {
                    unsigned prefix = entry->OnLinkPrefixLength;
                    auto mask = prefix > 0 && prefix <= 32 ? UINT32_MAX << (32 - prefix) : 0;
                    result.push_back({name ? name : "Adapter", address, mask, adapter->IfIndex});
                }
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
            if (inet_ntop(AF_INET, &ip->sin_addr, address, sizeof(address))) {
                auto *mask = reinterpret_cast<sockaddr_in *>(adapter->ifa_netmask);
                result.push_back({adapter->ifa_name, address, mask ? ntohl(mask->sin_addr.s_addr) : 0});
            }
        }
        freeifaddrs(first);
    }
#endif
    result.push_back({"Loopback", "127.0.0.1"});
    return result;
}

std::vector<std::string> viewer_candidates(const Adapter &adapter)
{
    std::vector<std::string> result;
    in_addr local_address{};
    if (!adapter.netmask || inet_pton(AF_INET, adapter.address.c_str(), &local_address) != 1)
        return result;
    auto local = ntohl(local_address.s_addr);
    auto mask = adapter.netmask;
    auto network = local & mask;
    auto add = [&](const std::string &candidate) {
        in_addr address{};
        if (inet_pton(AF_INET, candidate.c_str(), &address) != 1)
            return;
        auto ip = ntohl(address.s_addr);
        bool has_broadcast = (~mask & 3u) == 3u;
        if (ip == local || (ip & mask) != network || ip == 0 || ip == UINT32_MAX
            || (ip >> 24) == 127 || (ip >> 28) == 14
            || (has_broadcast && (ip == network || ip == (network | ~mask))))
            return;
        if (std::find(result.begin(), result.end(), candidate) == result.end())
            result.push_back(candidate);
    };

#ifdef _WIN32
    MIB_IPNET_TABLE2 *table = nullptr;
    if (GetIpNetTable2(AF_INET, &table) == NO_ERROR) {
        std::unique_ptr<MIB_IPNET_TABLE2, decltype(&FreeMibTable)> entries(table, FreeMibTable);
        for (ULONG i = 0; i < entries->NumEntries; ++i) {
            const auto &entry = entries->Table[i];
            if (entry.InterfaceIndex != adapter.index || entry.IsRouter || !entry.PhysicalAddressLength
                || entry.State <= NlnsIncomplete || entry.State == NlnsPermanent)
                continue;
            char address[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &entry.Address.Ipv4.sin_addr, address, sizeof(address)))
                add(address);
        }
    }
#elif defined(__APPLE__)
    std::array<const gchar *, 5> args{"/usr/sbin/arp", "-an", "-i", adapter.name.c_str(), nullptr};
    gchar *stdout_text = nullptr;
    gint exit_status = 0;
    if (g_spawn_sync(nullptr, const_cast<gchar **>(args.data()), nullptr, G_SPAWN_STDERR_TO_DEV_NULL,
            nullptr, nullptr, &stdout_text, nullptr, &exit_status, nullptr)
        && g_spawn_check_wait_status(exit_status, nullptr) && stdout_text) {
        std::istringstream output(stdout_text);
        std::string line;
        while (std::getline(output, line)) {
            std::istringstream fields(line);
            std::string host, address, at, hardware, on, interface;
            if (fields >> host >> address >> at >> hardware >> on >> interface
                && address.starts_with('(') && address.ends_with(')')
                && at == "at" && hardware.find(':') != std::string::npos
                && on == "on" && interface == adapter.name)
                add(address.substr(1, address.size() - 2));
        }
    }
    g_free(stdout_text);
#else
    std::ifstream cache("/proc/net/arp");
    std::string line;
    std::getline(cache, line); // Header
    while (std::getline(cache, line)) {
        std::istringstream fields(line);
        std::string address, hardware, mac, mask, interface;
        unsigned flags;
        if (fields >> address >> hardware >> std::hex >> flags >> mac >> mask >> interface
            && interface == adapter.name && (flags & 0x02) && !(flags & 0x08))
            add(address);
    }
#endif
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
