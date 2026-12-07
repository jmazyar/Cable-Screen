#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace httplib {
class Server;
struct Request;
struct Response;
}

using Bytes = std::shared_ptr<const std::string>;

struct Snapshot {
    Bytes data;
    std::uint64_t sequence = 0;
    std::string format;
    std::string error;
};

// Latest encoded frame (video or audio), shared between the capture thread and HTTP clients.
class Frames {
public:
    void publish(std::string bytes, std::string format = {});
    void fail(std::string error);
    Snapshot read() const;
    // Blocks until a frame newer than `after` exists, an error is set, `stop` is raised or the deadline passes.
    Snapshot wait(std::uint64_t after, std::chrono::steady_clock::time_point deadline,
                  const std::atomic<bool> &stop) const;
    void wake() const;

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    Snapshot latest_;
};

class Server {
public:
    using Input = std::function<bool(const char *, std::size_t)>;

    Server(Frames &video, Frames *audio = nullptr, Input input = {}, std::string token = {},
           std::string tls_certificate = {}, std::string tls_private_key = {});
    ~Server();
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    void listen(const std::string &bind, const std::string &viewer, std::uint16_t port);
    // Ends pending long-polls, closes the listeners and waits for request handlers. Idempotent.
    void stop();
    std::uint16_t port() const { return port_; }
    const std::string &url() const { return origin_; }
    const std::string &native_url() const { return native_origin_; }

private:
    void configure(httplib::Server &server);
    bool allowed(const httplib::Request &request) const;
    void stream(Frames &frames, const httplib::Request &request, httplib::Response &response);
    std::uint16_t start(httplib::Server &server, const std::string &bind, std::uint16_t port);

    Frames &video_;
    Frames *audio_;
    Input input_;
    std::string token_;
    std::string page_;
    std::string host_;
    std::string native_host_;
    std::string origin_;
    std::string native_origin_;
    std::string tls_certificate_;
    std::string tls_private_key_;
    std::uint32_t viewer_ = 0;
    std::uint16_t port_ = 0;
    std::atomic<bool> stopping_ = false;
    std::vector<std::unique_ptr<httplib::Server>> servers_;
    std::vector<std::thread> threads_;
};

// Parses a dotted-quad IPv4 address in host byte order.
bool parse_ipv4(const std::string &text, std::uint32_t &address);
