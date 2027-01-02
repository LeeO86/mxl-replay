#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace replay
{
struct HttpRequest
{
    std::string method;
    std::string path;
    std::string query;
    std::string body;
    std::map<std::string, std::string> headers;
    // A body that went to a file (HttpBodyFiles): `body` is empty, the file is removed after the handler.
    std::string bodyPath;
};

// Whether a write or a WebSocket may come from this Origin: none (not a browser), or the host that
// the browser asked for (Host, or X-Forwarded-Host behind a proxy). Upper and lower case are the
// same, 80 and 443 count as no port, and the scheme is not compared: behind an HTTPS proxy this
// server sees only HTTP. `null` and anything unreadable are refused.
[[nodiscard]] bool originAllowed(std::string const& origin, std::string const& host, std::string const& forwardedHost);

struct HttpResponse
{
    int status = 200;
    std::string contentType = "text/plain; charset=utf-8";
    std::string body;
    // Sent as Cache-Control when not empty.
    std::string cacheControl;
    // More header lines (the widget routes' CSP, CORS).
    std::vector<std::pair<std::string, std::string>> headers;
    bool websocket = false;
    // Sends this file instead of `body` (a download), on a thread of its own.
    std::string file;
};

using HttpHandler = std::function<HttpResponse(HttpRequest const&)>;

// Requests whose body is written to a file in `directory` as it arrives, instead of memory (1.8.2:
// uploads). Their handler runs on a thread of its own, so the other requests are answered meanwhile.
// Such a request needs a Content-Length (else 411). `admit` may refuse it from its headers and length
// (a response, e.g. 413 or 507); more than `maxActive` at a time (0: no limit) get 409. A refused body
// is read and dropped, then answered, unless the client sent `Expect: 100-continue` (answered at once).
// A body that stops arriving for `stallSeconds` (0: never) is dropped with its file.
struct HttpBodyFiles
{
    std::function<bool(std::string const& method, std::string const& path)> match;
    std::string directory;
    std::function<std::optional<HttpResponse>(HttpRequest const& request, std::uint64_t length)> admit;
    std::size_t maxActive = 0;
    int stallSeconds = 30;
    // Called on the server thread when a body is accepted and starts to arrive (`length` bytes), and when one
    // is answered without the handler (`status` 400, 409, 411, the admit's answer, 500 when it cannot be
    // written) or dropped (`status` 0: it stopped arriving).
    std::function<void(HttpRequest const& request, std::uint64_t length)> started;
    std::function<void(HttpRequest const& request, std::uint64_t length, int status, std::string const& reason)> failed;
};

// True when a TCP port can be bound now.
[[nodiscard]] bool portFree(int port);
[[nodiscard]] int httpGetStatus(std::string const& host, int port, std::string const& path, int timeoutMs);

// The web port. Limits: a head of 64 KiB within 10 s (431, or closed); a body that is no upload of 16 MiB within
// 60 s (413, or closed), and 64 MiB of them at once (503); 256 requests, WebSockets and file downloads at once
// (503, but /livez and /readyz are always answered); 512 connections, then the oldest one without a request goes.
// A write or a WebSocket with a foreign Origin gets 403.
class HttpServer
{
public:
    HttpServer();
    ~HttpServer();
    HttpServer(HttpServer const&) = delete;
    HttpServer& operator=(HttpServer const&) = delete;

    void start(int port, HttpHandler handler, HttpBodyFiles bodyFiles = {});
    void stop();
    [[nodiscard]] int port() const;
    void broadcast(std::string const& text);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};
} // namespace replay
