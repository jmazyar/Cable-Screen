#include "server.hpp"

#include <httplib.h>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
void require(bool condition, const char *description)
{
    if (!condition)
        throw std::runtime_error(description);
}

struct Reply {
    int code = 0;
    std::string body;
    std::string sequence;
    std::string format;
};

Reply request(const std::string &base, const std::string &path, const char *method = "GET",
              const std::string &origin = {}, const std::string &token = {})
{
    httplib::Client client(base);
    client.set_read_timeout(6, 0);
    httplib::Headers headers;
    if (!origin.empty())
        headers.emplace("Origin", origin);
    if (!token.empty())
        headers.emplace("X-CableScreen-Input", token);
    auto result = std::string_view(method) == "POST"
        ? client.Post(path, headers, "{}", "application/json")
        : client.Get(path, headers);
    if (!result)
        throw std::runtime_error("Request failed: " + httplib::to_string(result.error()));
    return {result->status, result->body, result->get_header_value("X-Frame-Sequence"),
            result->get_header_value("X-Audio-Format")};
}
}

int main()
{
    Frames video, audio;
    video.publish("first");
    audio.publish("sound", "48000,2");
    bool input_called = false;
    Server server(video, &audio, [&](const char *bytes, std::size_t length) {
        input_called = std::string_view(bytes, length) == "{}";
        return input_called;
    }, "test-token");
    server.listen("127.0.0.1", "127.0.0.1", 0);
    Server denied(video);
    denied.listen("127.0.0.1", "192.0.2.1", 0);
    try {
        require(server.native_url() == server.url(), "HTTP native viewer URL");
        std::uint32_t address = 0;
        require(parse_ipv4("192.168.1.20", address) && address == 0xC0A80114, "IPv4 parsing");
        require(!parse_ipv4("192.168.1", address) && !parse_ipv4("1.2.3.256", address)
            && !parse_ipv4("1.2.3.4 ", address) && !parse_ipv4("1..2.3", address), "IPv4 rejection");

        const auto base = server.url();
        auto page = request(base, "/");
        require(page.code == 200 && page.body.find("CableScreen") != std::string::npos
            && page.body.find("const inputToken='test-token'") != std::string::npos
            && page.body.find("const hasAudio=true") != std::string::npos, "Viewer page");
        require(request(denied.url(), "/").code == 403, "Viewer IP restriction");
        require(request(base, "/missing").code == 404, "Unknown route");
        require(request(base, "/frame?after=-1").code == 400, "Invalid sequence");
        auto first = request(base, "/frame?after=0");
        require(first.code == 200 && first.body == "first" && first.sequence == "1", "Initial frame");
        auto sound = request(base, "/audio?after=0");
        require(sound.code == 200 && sound.body == "sound" && sound.format == "48000,2", "Audio format");
        require(request(base, "/input", "POST", "http://example.test", "test-token").code == 403,
            "Input origin restriction");
        require(request(base, "/input", "POST", base, "wrong").code == 403, "Input token restriction");
        require(request(base, "/input", "POST", base, "test-token").code == 204, "Authorized input");

        std::thread publish([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            video.publish("next");
        });
        Reply next;
        try {
            next = request(base, "/frame?after=1");
        } catch (...) {
            publish.join();
            throw;
        }
        publish.join();
        require(next.code == 200 && next.body == "next" && next.sequence == "2", "Pending frame");
        require(request(base, "/frame?after=2").code == 204, "Pending frame expiration");
        video.fail("capture failed");
        require(request(base, "/frame?after=2").code == 503, "Capture error");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return input_called ? 0 : 1;
}
