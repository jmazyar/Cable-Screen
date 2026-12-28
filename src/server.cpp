#include "server.hpp"
#include "resources.hpp"

#include <httplib.h>

#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <string_view>

namespace {
constexpr auto poll_timeout = std::chrono::seconds(3);

void error_response(httplib::Response &response, int status, std::string_view text)
{
    response.status = status;
    response.set_content(std::string(text), "text/plain; charset=utf-8");
}

bool token_matches(const std::string &header, const std::string &expected)
{
    if (header.size() != expected.size())
        return false;
    unsigned difference = 0;
    for (size_t i = 0; i < expected.size(); ++i)
        difference |= static_cast<unsigned char>(header[i]) ^ static_cast<unsigned char>(expected[i]);
    return difference == 0;
}

void replace_marker(std::string &text, std::string_view marker, std::string_view value)
{
    const auto position = text.find(marker);
    if (position == std::string::npos)
        throw std::runtime_error("The embedded viewer page is damaged.");
    text.replace(position, marker.size(), value);
}
}

bool parse_ipv4(const std::string &text, std::uint32_t &address)
{
    std::uint32_t result = 0;
    const char *cursor = text.data();
    const char *end = text.data() + text.size();
    for (int part = 0; part < 4; ++part) {
        if (part && (cursor == end || *cursor++ != '.'))
            return false;
        unsigned value = 0;
        const auto parsed = std::from_chars(cursor, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr == cursor || parsed.ptr - cursor > 3 || value > 255)
            return false;
        cursor = parsed.ptr;
        result = (result << 8) | value;
    }
    if (cursor != end)
        return false;
    address = result;
    return true;
}

void Frames::publish(std::string bytes, std::string format)
{
    {
        std::lock_guard lock(mutex_);
        latest_.data = std::make_shared<const std::string>(std::move(bytes));
        latest_.format = std::move(format);
        ++latest_.sequence;
    }
    changed_.notify_all();
}

void Frames::fail(std::string error)
{
    {
        std::lock_guard lock(mutex_);
        latest_.error = std::move(error);
    }
    changed_.notify_all();
}

Snapshot Frames::read() const
{
    std::lock_guard lock(mutex_);
    return latest_;
}

Snapshot Frames::wait(std::uint64_t after, std::chrono::steady_clock::time_point deadline,
                      const std::atomic<bool> &stop) const
{
    std::unique_lock lock(mutex_);
    changed_.wait_until(lock, deadline, [&] {
        return stop || !latest_.error.empty() || (latest_.sequence > after && latest_.data);
    });
    return latest_;
}

void Frames::wake() const
{
    // Taking the lock orders the wake-up after any state the waiter's predicate reads.
    std::lock_guard lock(mutex_);
    changed_.notify_all();
}

Server::Server(Frames &video, Frames *audio, Input input, std::string token,
               std::string tls_certificate, std::string tls_private_key)
    : video_(video), audio_(audio), input_(std::move(input)), token_(std::move(token)),
      page_(resources::viewer_html), tls_certificate_(std::move(tls_certificate)),
      tls_private_key_(std::move(tls_private_key))
{
    if (tls_certificate_.empty() != tls_private_key_.empty())
        throw std::runtime_error("Specify both the TLS certificate and private key.");
    replace_marker(page_, "__INPUT_TOKEN__", token_);
    replace_marker(page_, "__AUDIO_ENABLED__", audio_ ? "true" : "false");
}

Server::~Server()
{
    stop();
}

void Server::stop()
{
    stopping_ = true;
    video_.wake();
    if (audio_)
        audio_->wake();
    for (auto &server : servers_)
        server->stop();
    for (auto &thread : threads_)
        thread.join();
    threads_.clear();
}

void Server::configure(httplib::Server &server)
{
    server.new_task_queue = [] { return new httplib::ThreadPool(16); };
    // Room for a batch of pen or touch samples.
    server.set_payload_max_length(16 * 1024);
    server.set_keep_alive_timeout(5);
    server.set_default_headers({
        {"Cache-Control", "no-store"},
        {"X-Content-Type-Options", "nosniff"},
        {"Referrer-Policy", "no-referrer"},
        {"Content-Security-Policy",
         "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
         "img-src blob:; connect-src 'self'; frame-ancestors 'none'"},
    });

    server.set_pre_routing_handler([this](const httplib::Request &request, httplib::Response &response) {
        if (!allowed(request)) {
            error_response(response, 403, "This address is not the configured viewer IP.");
            return httplib::Server::HandlerResponse::Handled;
        }
        // Input requests are checked in their handler, after the body is read: answering before
        // that leaves the body unread, and Windows then resets the connection, losing the answer.
        return httplib::Server::HandlerResponse::Unhandled;
    });

    server.Get("/", [this](const httplib::Request &, httplib::Response &response) {
        response.set_content(page_, "text/html; charset=utf-8");
    });
    server.Get("/frame", [this](const httplib::Request &request, httplib::Response &response) {
        stream(video_, request, response);
    });
    if (audio_) {
        server.Get("/audio", [this](const httplib::Request &request, httplib::Response &response) {
            stream(*audio_, request, response);
        });
    }
    if (input_) {
        server.Get("/input-token", [this](const httplib::Request &, httplib::Response &response) {
            response.set_content(token_, "text/plain");
        });
        server.Post("/input", [this](const httplib::Request &request, httplib::Response &response) {
            const auto origin = request.get_header_value("Origin");
            const bool known_origin = origin == origin_ || origin == native_origin_;
            if (!known_origin || !token_matches(request.get_header_value("X-CableScreen-Input"), token_))
                error_response(response, 403, "Input request denied.");
            else if (request.body.empty() || !input_(request.body.data(), request.body.size()))
                error_response(response, 400, "Invalid input event or unavailable desktop.");
            else
                response.status = 204;
        });
    }
    server.set_error_handler([](const httplib::Request &, httplib::Response &response) {
        if (response.body.empty() && response.status == 404)
            error_response(response, 404, "Not found");
    });
}

bool Server::allowed(const httplib::Request &request) const
{
    std::uint32_t remote = 0;
    if (!parse_ipv4(request.remote_addr, remote) || remote != viewer_)
        return false;
    const auto host = request.get_header_value("Host");
    return host == host_ || host == native_host_;
}

void Server::stream(Frames &frames, const httplib::Request &request, httplib::Response &response)
{
    std::uint64_t after = 0;
    if (request.has_param("after")) {
        const auto value = request.get_param_value("after");
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), after);
        if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
            error_response(response, 400, "Invalid sequence");
            return;
        }
    }
    const auto frame = frames.wait(after, std::chrono::steady_clock::now() + poll_timeout, stopping_);
    if (!frame.error.empty()) {
        error_response(response, 503, frame.error);
    } else if (frame.sequence > after && frame.data) {
        response.status = 200;
        response.set_header("X-Frame-Sequence", std::to_string(frame.sequence));
        if (!frame.format.empty())
            response.set_header("X-Audio-Format", frame.format);
        auto data = frame.data;
        response.set_content_provider(data->size(),
            frame.format.empty() ? "image/jpeg" : "application/octet-stream",
            [data](size_t offset, size_t length, httplib::DataSink &sink) {
                return sink.write(data->data() + offset, length);
            });
    } else {
        response.status = 204;
    }
}

std::uint16_t Server::start(httplib::Server &server, const std::string &bind, std::uint16_t port)
{
    int actual = port;
    if (port == 0)
        actual = server.bind_to_any_port(bind);
    else if (!server.bind_to_port(bind, port))
        actual = -1;
    if (actual <= 0)
        throw std::runtime_error("Cannot listen on " + bind + ":" + std::to_string(port)
            + ". The port may already be in use.");
    threads_.emplace_back([&server] { server.listen_after_bind(); });
    server.wait_until_ready();
    return static_cast<std::uint16_t>(actual);
}

void Server::listen(const std::string &bind, const std::string &viewer, std::uint16_t port)
{
    auto valid = [](std::uint32_t ip) { return ip != 0 && (ip >> 28) != 14; };
    std::uint32_t host = 0;
    if (!parse_ipv4(bind, host) || !parse_ipv4(viewer, viewer_) || !valid(host) || !valid(viewer_))
        throw std::runtime_error("Enter a single IPv4 address for the host and viewer.");

    auto format_host = [&](std::uint16_t actual, std::uint16_t standard) {
        return bind + (actual == standard ? "" : ":" + std::to_string(actual));
    };
    if (!tls_certificate_.empty()) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        if (port == 65535)
            throw std::runtime_error("HTTPS needs the next port for native viewers; choose a port below 65535.");
        auto secure = std::make_unique<httplib::SSLServer>(tls_certificate_.c_str(), tls_private_key_.c_str());
        if (!secure->is_valid())
            throw std::runtime_error("Cannot load the TLS certificate or private key.");
        servers_.push_back(std::move(secure));
        servers_.push_back(std::make_unique<httplib::Server>());
        for (auto &server : servers_)
            configure(*server);
        const auto https_port = start(*servers_[0], bind, port);
        const auto http_port = start(*servers_[1], bind, port == 0 ? 0 : static_cast<std::uint16_t>(port + 1));
        port_ = https_port;
        host_ = format_host(https_port, 443);
        native_host_ = format_host(http_port, 80);
        origin_ = "https://" + host_;
        native_origin_ = "http://" + native_host_;
        return;
#else
        throw std::runtime_error("This build of CableScreen does not include HTTPS support.");
#endif
    }
    servers_.push_back(std::make_unique<httplib::Server>());
    configure(*servers_[0]);
    port_ = start(*servers_[0], bind, port);
    host_ = format_host(port_, 80);
    native_host_ = host_;
    origin_ = "http://" + host_;
    native_origin_ = origin_;
}
