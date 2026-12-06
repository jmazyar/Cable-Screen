#pragma once

#include <libsoup/soup.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct Snapshot {
    std::shared_ptr<GBytes> data;
    guint64 sequence = 0;
    std::string format;
    std::string error;
};

class Frames {
public:
    void publish(GBytes *bytes, std::string format = {});
    void fail(std::string error);
    Snapshot read() const;

private:
    mutable std::mutex mutex_;
    Snapshot latest_;
};

class Server {
public:
    using Input = std::function<bool(const char *, gsize)>;

    Server(Frames &video, Frames *audio = nullptr, Input input = {}, std::string token = {},
           std::string tls_certificate = {}, std::string tls_private_key = {});
    ~Server();
    void listen(const std::string &bind, const std::string &viewer, guint16 port);
    guint16 port() const { return port_; }
    const std::string &url() const { return origin_; }
    const std::string &native_url() const { return native_origin_; }

private:
    struct Request {
        SoupServerMessage *message;
        Frames *frames;
        guint64 after;
        gint64 deadline;
    };

    static void handle(SoupServer *, SoupServerMessage *, const char *, GHashTable *, gpointer);
    static void early(SoupServer *, SoupServerMessage *, const char *, GHashTable *, gpointer);
    static gboolean tick(gpointer);
    bool allowed(SoupServerMessage *) const;
    bool send_frame(const Request &request, gint64 now);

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
    std::vector<std::string> origins_;
    guint16 port_ = 0;
    GInetAddress *viewer_ = nullptr;
    SoupServer *server_;
    guint timer_ = 0;
    std::vector<Request> requests_;
};
