#include "server.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
void require(bool condition, const char *description)
{
    if (!condition)
        throw std::runtime_error(description);
}

struct Reply {
    unsigned code;
    std::string body;
    std::string sequence;
    std::string format;
};

Reply request(SoupSession *client, const std::string &url, const char *method = "GET",
              const char *origin = nullptr, const char *token = nullptr)
{
    auto *message = soup_message_new(method, url.c_str());
    auto *headers = soup_message_get_request_headers(message);
    if (origin)
        soup_message_headers_replace(headers, "Origin", origin);
    if (token) {
        soup_message_headers_replace(headers, "X-CableScreen-Input", token);
        auto *body = g_bytes_new_static("{}", 2);
        soup_message_set_request_body_from_bytes(message, "application/json", body);
        g_bytes_unref(body);
    }
    GError *error = nullptr;
    auto *bytes = soup_session_send_and_read(client, message, nullptr, &error);
    if (error) {
        auto failure = std::string(error->message);
        g_error_free(error);
        g_object_unref(message);
        throw std::runtime_error(failure);
    }
    gsize length = 0;
    auto *body = static_cast<const char *>(g_bytes_get_data(bytes, &length));
    auto *response_headers = soup_message_get_response_headers(message);
    auto *sequence = soup_message_headers_get_one(response_headers, "X-Frame-Sequence");
    auto *format = soup_message_headers_get_one(response_headers, "X-Audio-Format");
    Reply reply{soup_message_get_status(message), length ? std::string(body, length) : "",
                sequence ? sequence : "", format ? format : ""};
    g_bytes_unref(bytes);
    g_object_unref(message);
    return reply;
}
}

int main()
{
    Frames video, audio;
    video.publish(g_bytes_new_static("first", 5));
    audio.publish(g_bytes_new_static("sound", 5), "48000,2");
    bool input_called = false;
    Server server(video, &audio, [&](const char *bytes, gsize length) {
        input_called = std::string_view(bytes, length) == "{}";
        return input_called;
    }, "test-token");
    server.listen("127.0.0.1", "127.0.0.1", 0);
    require(server.native_url() == server.url(), "HTTP native viewer URL");
    Server denied(video);
    denied.listen("127.0.0.1", "192.0.2.1", 0);
    auto *loop = g_main_loop_new(nullptr, FALSE);
    int status = 0;
    std::thread worker([&] {
        auto *client = soup_session_new_with_options("timeout", 6u, nullptr);
        auto base = server.url();
        try {
            auto page = request(client, base + "/");
            require(page.code == 200 && page.body.find("CableScreen") != std::string::npos
                && page.body.find("const inputToken='test-token'") != std::string::npos
                && page.body.find("const hasAudio=true") != std::string::npos, "Viewer page");
            require(request(client, denied.url() + "/").code == 403, "Viewer IP restriction");
            require(request(client, base + "/frame?after=-1").code == 400, "Invalid sequence");
            auto first = request(client, base + "/frame?after=0");
            require(first.code == 200 && first.body == "first" && first.sequence == "1", "Initial frame");
            auto sound = request(client, base + "/audio?after=0");
            require(sound.code == 200 && sound.body == "sound" && sound.format == "48000,2", "Audio format");
            require(request(client, base + "/input", "POST", "http://example.test", "test-token").code == 403,
                "Input origin restriction");
            require(request(client, base + "/input", "POST", base.c_str(), "wrong").code == 403,
                "Input token restriction");
            require(request(client, base + "/input", "POST", base.c_str(), "test-token").code == 204,
                "Authorized input");
            std::thread publish([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                video.publish(g_bytes_new_static("next", 4));
            });
            Reply next;
            try {
                next = request(client, base + "/frame?after=1");
            } catch (...) {
                publish.join();
                throw;
            }
            publish.join();
            require(next.code == 200 && next.body == "next" && next.sequence == "2", "Pending frame");
            require(request(client, base + "/frame?after=2").code == 204, "Pending frame expiration");
            video.fail("capture failed");
            require(request(client, base + "/frame?after=2").code == 503, "Capture error");
        } catch (const std::exception &error) {
            std::cerr << error.what() << '\n';
            status = 1;
        }
        g_object_unref(client);
        g_idle_add(+[](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop *>(data));
            return G_SOURCE_REMOVE;
        }, loop);
    });
    g_main_loop_run(loop);
    worker.join();
    g_main_loop_unref(loop);
    return status || !input_called;
}
