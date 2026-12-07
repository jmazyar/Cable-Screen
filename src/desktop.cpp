#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <bcrypt.h>

#include "desktop.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

#include <jpeglib.h>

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

void fit_frame(const Options &options, int width, int height, int &out_width, int &out_height)
{
    const double scale = std::min({1.0, double(options.width) / width, double(options.height) / height});
    out_width = std::max(1, int(width * scale));
    out_height = std::max(1, int(height * scale));
}

struct JpegEncoder::State {
    jpeg_compress_struct compressor{};
    jpeg_error_mgr errors{};
    jpeg_destination_mgr destination{};
    std::jmp_buf recovery;
    std::string output;
    std::vector<JSAMPROW> rows;
    std::vector<JSAMPLE> rgb;
    size_t expected_size = 256 * 1024;
    int quality;

    static void fail(j_common_ptr compressor)
    {
        std::longjmp(static_cast<State *>(compressor->client_data)->recovery, 1);
    }

    // libjpeg destination manager that appends straight into `output`.
    static void start(j_compress_ptr compressor)
    {
        auto &self = *static_cast<State *>(compressor->client_data);
        self.output.resize(self.expected_size);
        self.destination.next_output_byte = reinterpret_cast<JOCTET *>(self.output.data());
        self.destination.free_in_buffer = self.output.size();
    }

    static boolean grow(j_compress_ptr compressor)
    {
        auto &self = *static_cast<State *>(compressor->client_data);
        const auto used = self.output.size();
        self.output.resize(used * 2);
        self.destination.next_output_byte = reinterpret_cast<JOCTET *>(self.output.data() + used);
        self.destination.free_in_buffer = self.output.size() - used;
        return TRUE;
    }

    static void finish(j_compress_ptr compressor)
    {
        auto &self = *static_cast<State *>(compressor->client_data);
        self.output.resize(self.output.size() - self.destination.free_in_buffer);
    }
};

JpegEncoder::JpegEncoder(int quality) : state_(std::make_unique<State>())
{
    auto &state = *state_;
    state.quality = quality;
    state.compressor.err = jpeg_std_error(&state.errors);
    state.errors.error_exit = State::fail;
    state.compressor.client_data = &state;
    jpeg_create_compress(&state.compressor);
    state.destination.init_destination = State::start;
    state.destination.empty_output_buffer = State::grow;
    state.destination.term_destination = State::finish;
    state.compressor.dest = &state.destination;
}

JpegEncoder::~JpegEncoder()
{
    jpeg_destroy_compress(&state_->compressor);
}

std::string JpegEncoder::encode(const Image &image)
{
    auto &state = *state_;
    auto &jpeg = state.compressor;
    if (setjmp(state.recovery)) {
        jpeg_abort_compress(&jpeg);
        return {};
    }
    jpeg.image_width = JDIMENSION(image.width);
    jpeg.image_height = JDIMENSION(image.height);
#ifdef JCS_EXTENSIONS
    // libjpeg-turbo reads the capture buffer directly, so no RGB copy is needed.
    jpeg.input_components = 4;
    jpeg.in_color_space = JCS_EXT_BGRX;
#else
    jpeg.input_components = 3;
    jpeg.in_color_space = JCS_RGB;
#endif
    jpeg_set_defaults(&jpeg);
    jpeg.dct_method = JDCT_ISLOW;
    if (state.quality >= 95) {
        // Full chroma resolution preserves the edges of colored text and icons.
        for (int component = 0; component < jpeg.num_components; ++component) {
            jpeg.comp_info[component].h_samp_factor = 1;
            jpeg.comp_info[component].v_samp_factor = 1;
        }
    }
    jpeg_set_quality(&jpeg, state.quality, TRUE);
    jpeg_start_compress(&jpeg, TRUE);
#ifdef JCS_EXTENSIONS
    state.rows.resize(size_t(image.height));
    for (int y = 0; y < image.height; ++y)
        state.rows[size_t(y)] = const_cast<JSAMPROW>(image.pixels + size_t(y) * image.stride);
    while (jpeg.next_scanline < jpeg.image_height)
        jpeg_write_scanlines(&jpeg, state.rows.data() + jpeg.next_scanline,
            jpeg.image_height - jpeg.next_scanline);
#else
    auto &row = state.rgb;
    row.resize(size_t(image.width) * 3);
    while (jpeg.next_scanline < jpeg.image_height) {
        const auto *in = image.pixels + size_t(jpeg.next_scanline) * image.stride;
        for (int x = 0; x < image.width; ++x, in += 4) {
            row[size_t(x) * 3] = in[2];
            row[size_t(x) * 3 + 1] = in[1];
            row[size_t(x) * 3 + 2] = in[0];
        }
        auto *pointer = row.data();
        jpeg_write_scanlines(&jpeg, &pointer, 1);
    }
#endif
    jpeg_finish_compress(&jpeg);
    state.expected_size = std::max<size_t>(64 * 1024, state.output.size() + state.output.size() / 4);
    return std::move(state.output);
}

std::string utf8(const wchar_t *text)
{
    if (!text || !*text)
        return {};
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1)
        return {};
    std::string result(size_t(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
    result.pop_back();
    return result;
}

std::wstring wide(const std::string &text)
{
    if (text.empty())
        return {};
    const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    if (size <= 0)
        return {};
    std::wstring result(size_t(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), result.data(), size);
    return result;
}

std::vector<Adapter> adapters()
{
    std::vector<Adapter> result;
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
            const auto name = utf8(adapter->FriendlyName);
            for (auto *entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
                char address[INET_ADDRSTRLEN];
                auto *ip = reinterpret_cast<sockaddr_in *>(entry->Address.lpSockaddr);
                if (InetNtopA(AF_INET, &ip->sin_addr, address, sizeof(address))) {
                    unsigned prefix = entry->OnLinkPrefixLength;
                    auto mask = prefix > 0 && prefix <= 32 ? UINT32_MAX << (32 - prefix) : 0;
                    result.push_back({name.empty() ? "Adapter" : name, address, mask, adapter->IfIndex});
                }
            }
        }
    }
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
    return result;
}

std::string random_token()
{
    std::array<unsigned char, 24> bytes;
    if (BCryptGenRandom(nullptr, bytes.data(), bytes.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw std::runtime_error("Cannot generate a remote input token.");
    std::string token;
    for (auto byte : bytes) {
        token += "0123456789abcdef"[byte >> 4];
        token += "0123456789abcdef"[byte & 15];
    }
    return token;
}
