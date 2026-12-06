#include "server.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace {
void response(SoupServerMessage *message, guint status, const char *type = nullptr,
              const char *body = nullptr, gsize length = 0)
{
    auto *headers = soup_server_message_get_response_headers(message);
    soup_message_headers_replace(headers, "Cache-Control", "no-store");
    soup_message_headers_replace(headers, "X-Content-Type-Options", "nosniff");
    soup_message_headers_replace(headers, "Referrer-Policy", "no-referrer");
    soup_message_headers_replace(headers, "Content-Security-Policy",
        "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
        "img-src blob:; connect-src 'self'; frame-ancestors 'none'");
    soup_server_message_set_status(message, status, nullptr);
    if (type)
        soup_server_message_set_response(message, type, SOUP_MEMORY_COPY, body, length);
}

void error_response(SoupServerMessage *message, guint status, std::string_view text)
{
    response(message, status, "text/plain; charset=utf-8", text.data(), text.size());
}

bool equals(const char *header, const std::string &expected)
{
    return header && expected == header;
}

bool token_matches(const char *header, const std::string &expected)
{
    if (!header || std::strlen(header) != expected.size())
        return false;
    unsigned difference = 0;
    for (size_t i = 0; i < expected.size(); ++i)
        difference |= static_cast<unsigned char>(header[i]) ^ static_cast<unsigned char>(expected[i]);
    return difference == 0;
}

void replace_marker(std::string &text, std::string_view marker, std::string_view value)
{
    text.replace(text.find(marker), marker.size(), value);
}
}

void Frames::publish(GBytes *bytes, std::string format)
{
    std::lock_guard lock(mutex_);
    latest_.data = {bytes, g_bytes_unref};
    latest_.format = std::move(format);
    ++latest_.sequence;
}

void Frames::fail(std::string error)
{
    std::lock_guard lock(mutex_);
    latest_.error = std::move(error);
}

Snapshot Frames::read() const
{
    std::lock_guard lock(mutex_);
    return latest_;
}

Server::Server(Frames &video, Frames *audio, Input input, std::string token,
               std::string tls_certificate, std::string tls_private_key)
    : video_(video), audio_(audio), input_(std::move(input)), token_(std::move(token)),
      tls_certificate_(std::move(tls_certificate)), tls_private_key_(std::move(tls_private_key)),
      server_(nullptr)
{
    if (tls_certificate_.empty() != tls_private_key_.empty())
        throw std::runtime_error("Specify both the TLS certificate and private key.");
    server_ = soup_server_new(nullptr, nullptr);
    auto *resource = g_resources_lookup_data("/com/cablescreen/viewer.html", G_RESOURCE_LOOKUP_FLAGS_NONE, nullptr);
    gsize length;
    auto *data = static_cast<const char *>(g_bytes_get_data(resource, &length));
    page_.assign(data, length);
    g_bytes_unref(resource);
    replace_marker(page_, "__INPUT_TOKEN__", token_);
    replace_marker(page_, "__AUDIO_ENABLED__", audio_ ? "true" : "false");

    soup_server_add_early_handler(server_, nullptr, early, this, nullptr);
    soup_server_add_handler(server_, nullptr, handle, this, nullptr);
}

Server::~Server()
{
    if (timer_)
        g_source_remove(timer_);
    soup_server_disconnect(server_);
    for (auto &request : requests_)
        g_object_unref(request.message);
    g_object_unref(server_);
    g_clear_object(&viewer_);
}

void Server::listen(const std::string &bind, const std::string &viewer, guint16 port)
{
    auto *address = g_inet_address_new_from_string(bind.c_str());
    viewer_ = g_inet_address_new_from_string(viewer.c_str());
    auto valid = [](GInetAddress *ip) {
        return ip && g_inet_address_get_family(ip) == G_SOCKET_FAMILY_IPV4
            && !g_inet_address_get_is_any(ip) && !g_inet_address_get_is_multicast(ip);
    };
    if (!valid(address) || !valid(viewer_)) {
        g_clear_object(&address);
        throw std::runtime_error("Enter a single IPv4 address for the host and viewer.");
    }
    auto listen_on = [&](guint16 listen_port, SoupServerListenOptions flags) {
        auto *socket_address = g_inet_socket_address_new(address, listen_port);
        GError *error = nullptr;
        const bool listening = soup_server_listen(server_, socket_address, flags, &error);
        g_object_unref(socket_address);
        if (!listening) {
            std::string reason = error ? error->message : "unknown listener error";
            g_clear_error(&error);
            throw std::runtime_error("Cannot listen on " + bind + ": " + reason);
        }
    };

    try {
        if (!tls_certificate_.empty()) {
            if (port == 65535)
                throw std::runtime_error("HTTPS needs the next port for native viewers; choose a port below 65535.");
            GError *error = nullptr;
            auto *certificate = g_tls_certificate_new_from_files(
                tls_certificate_.c_str(), tls_private_key_.c_str(), &error);
            if (!certificate) {
                std::string reason = error ? error->message : "invalid TLS certificate or private key";
                g_clear_error(&error);
                throw std::runtime_error("Cannot load the TLS certificate: " + reason);
            }
            soup_server_set_tls_certificate(server_, certificate);
            g_object_unref(certificate);
            listen_on(port, SOUP_SERVER_LISTEN_HTTPS);
            listen_on(port == 0 ? 0 : static_cast<guint16>(port + 1), SoupServerListenOptions(0));
        } else {
            listen_on(port, SoupServerListenOptions(0));
        }
    } catch (...) {
        g_object_unref(address);
        throw;
    }
    g_object_unref(address);

    auto *uris = soup_server_get_uris(server_);
    guint16 http_port = 0;
    guint16 https_port = 0;
    for (auto *entry = uris; entry; entry = entry->next) {
        auto *uri = static_cast<GUri *>(entry->data);
        const auto scheme = std::string_view(g_uri_get_scheme(uri));
        const auto uri_port = g_uri_get_port(uri);
        const auto actual_port = static_cast<guint16>(uri_port < 0
            ? (scheme == "https" ? 443 : 80) : uri_port);
        if (scheme == "https")
            https_port = actual_port;
        else if (scheme == "http")
            http_port = actual_port;
    }
    g_slist_free_full(uris, reinterpret_cast<GDestroyNotify>(g_uri_unref));

    auto format_host = [&](guint16 actual_port, guint16 default_port) {
        return bind + (actual_port == default_port ? "" : ":" + std::to_string(actual_port));
    };
    if (https_port) {
        port_ = https_port;
        host_ = format_host(https_port, 443);
        native_host_ = format_host(http_port, 80);
        origin_ = "https://" + host_;
        native_origin_ = "http://" + native_host_;
        origins_ = {origin_, native_origin_};
    } else {
        port_ = http_port;
        host_ = format_host(http_port, 80);
        native_host_ = host_;
        origin_ = "http://" + host_;
        native_origin_ = origin_;
        origins_ = {origin_};
    }
}

bool Server::allowed(SoupServerMessage *message) const
{
    auto *remote = soup_server_message_get_remote_address(message);
    auto *headers = soup_server_message_get_request_headers(message);
    return G_IS_INET_SOCKET_ADDRESS(remote)
        && g_inet_address_equal(g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(remote)), viewer_)
        && (equals(soup_message_headers_get_one(headers, "Host"), host_)
            || equals(soup_message_headers_get_one(headers, "Host"), native_host_));
}

void Server::early(SoupServer *, SoupServerMessage *message, const char *, GHashTable *, gpointer data)
{
    auto &self = *static_cast<Server *>(data);
    auto *headers = soup_server_message_get_request_headers(message);
    if (!self.allowed(message)) {
        error_response(message, 403, "This address is not the configured viewer IP.");
        return;
    }
    auto encoding = soup_message_headers_get_encoding(headers);
    if (encoding == SOUP_ENCODING_CHUNKED || soup_message_headers_get_content_length(headers) > 2048) {
        error_response(message, 413, "Request body is too large.");
        return;
    }
    if (g_str_equal(soup_server_message_get_method(message), "POST") && self.input_) {
        const auto origin = soup_message_headers_get_one(headers, "Origin");
        if (std::find(self.origins_.begin(), self.origins_.end(), origin ? origin : "") == self.origins_.end()
            || !token_matches(soup_message_headers_get_one(headers, "X-CableScreen-Input"), self.token_))
            error_response(message, 403, "Input request denied.");
    }
}

void Server::handle(SoupServer *, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
    auto &self = *static_cast<Server *>(data);
    std::string_view method = soup_server_message_get_method(message);
    std::string_view route = path;
    if (method == "POST" && route == "/input" && self.input_) {
        auto *body = soup_server_message_get_request_body(message);
        if (body->length <= 0 || !self.input_(body->data, body->length))
            error_response(message, 400, "Invalid input event or unavailable desktop.");
        else
            response(message, 204);
        return;
    }
    if (method == "GET" && route == "/") {
        response(message, 200, "text/html; charset=utf-8", self.page_.data(), self.page_.size());
        return;
    }
    if (method == "GET" && route == "/input-token" && self.input_) {
        response(message, 200, "text/plain", self.token_.data(), self.token_.size());
        return;
    }

    Frames *frames = route == "/frame" ? &self.video_ : route == "/audio" ? self.audio_ : nullptr;
    if (method != "GET" || !frames) {
        error_response(message, 404, "Not found");
        return;
    }
    guint64 after = 0;
    if (auto *param = query ? static_cast<const char *>(g_hash_table_lookup(query, "after")) : nullptr) {
        auto end = param + std::strlen(param);
        auto parsed = std::from_chars(param, end, after);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            error_response(message, 400, "Invalid sequence");
            return;
        }
    }

    auto now = g_get_monotonic_time();
    Request request{message, frames, after, now + 3 * G_TIME_SPAN_SECOND};
    if (self.send_frame(request, now))
        return;
    if (self.requests_.size() >= 32) {
        error_response(message, 503, "Too many pending requests.");
        return;
    }
    soup_server_message_pause(message);
    g_object_ref(message);
    self.requests_.push_back(request);
    if (!self.timer_)
        self.timer_ = g_timeout_add(8, tick, &self);
}

bool Server::send_frame(const Request &request, gint64 now)
{
    auto frame = request.frames->read();
    if (!frame.error.empty()) {
        error_response(request.message, 503, frame.error);
    } else if (frame.sequence > request.after && frame.data) {
        response(request.message, 200);
        auto *headers = soup_server_message_get_response_headers(request.message);
        auto sequence = std::to_string(frame.sequence);
        soup_message_headers_replace(headers, "X-Frame-Sequence", sequence.c_str());
        soup_message_headers_replace(headers, "Content-Type",
            frame.format.empty() ? "image/jpeg" : "application/octet-stream");
        if (!frame.format.empty())
            soup_message_headers_replace(headers, "X-Audio-Format", frame.format.c_str());
        soup_message_body_append_bytes(soup_server_message_get_response_body(request.message), frame.data.get());
    } else if (now >= request.deadline) {
        response(request.message, 204);
    } else {
        return false;
    }
    return true;
}

gboolean Server::tick(gpointer data)
{
    auto &self = *static_cast<Server *>(data);
    auto now = g_get_monotonic_time();
    std::erase_if(self.requests_, [&](const Request &request) {
        auto *socket = soup_server_message_get_socket(request.message);
        if (socket && !g_socket_is_closed(socket)) {
            if (!self.send_frame(request, now))
                return false;
            soup_server_message_unpause(request.message);
        }
        g_object_unref(request.message);
        return true;
    });
    if (!self.requests_.empty())
        return G_SOURCE_CONTINUE;
    self.timer_ = 0;
    return G_SOURCE_REMOVE;
}
