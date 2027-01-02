#include "ops/httpserver.hpp"

#include "config/config.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"
#include "util/sha1.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <memory>
#include <optional>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace replay
{
namespace
{
std::string lower(std::string text)
{
    for (char& c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

bool sendAll(int fd, char const* data, std::size_t size)
{
    std::size_t sent = 0;
    while (sent < size)
    {
        auto const n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0)
        {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

// "address:port" of the client, for the logs.
std::string peerOf(int fd)
{
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    char text[INET_ADDRSTRLEN] = "?";
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0 && addr.sin_family == AF_INET)
    {
        ::inet_ntop(AF_INET, &addr.sin_addr, text, sizeof(text));
        return std::string(text) + ":" + std::to_string(ntohs(addr.sin_port));
    }
    return text;
}

// A web UI that falls this far behind with the status messages is dropped (its UI reconnects).
constexpr std::size_t kMaxQueuedBytes = 1 << 20;
// A client that takes nothing of its answer for this long is dropped.
constexpr auto kSendStall = std::chrono::seconds(30);
constexpr std::size_t kMaxHead = 64 * 1024;
constexpr auto kHeadTime = std::chrono::seconds(10);
constexpr std::size_t kMaxBody = 16 * 1024 * 1024; // in memory: a configuration import is the largest
constexpr std::size_t kMaxBodies = 64 * 1024 * 1024; // all of them; up to kMaxHead each is always taken
constexpr auto kBodyTime = std::chrono::seconds(60);
constexpr std::size_t kMaxServed = 256;      // requests, WebSockets and file downloads at once
constexpr std::size_t kMaxConnections = 512; // with those that have not sent a request yet

std::string statusText(int status)
{
    switch (status)
    {
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 400:
        return "Bad Request";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 409:
        return "Conflict";
    case 411:
        return "Length Required";
    case 413:
        return "Payload Too Large";
    case 431:
        return "Request Header Fields Too Large";
    case 507:
        return "Insufficient Storage";
    case 500:
        return "Internal Server Error";
    case 503:
        return "Service Unavailable";
    default:
        return "Error";
    }
}
// `length`: of a body that is sent after it (a file).
std::string responseText(HttpResponse const& response, std::optional<std::uint64_t> length = {})
{
    std::string extra;
    for (auto const& [name, value] : response.headers)
    {
        extra += "\r\n" + name + ": " + value;
    }
    return "HTTP/1.1 " + std::to_string(response.status) + " " + statusText(response.status) + "\r\nContent-Type: " + response.contentType +
           "\r\nContent-Length: " + std::to_string(length.value_or(response.body.size())) +
           (response.cacheControl.empty() ? std::string{} : "\r\nCache-Control: " + response.cacheControl) + extra + "\r\nConnection: close\r\n\r\n" +
           (length ? std::string{} : response.body);
}

HttpResponse errorResponse(int status, std::string const& message)
{
    HttpResponse response;
    response.status = status;
    response.contentType = "application/json";
    response.body = "{\"error\":\"" + jsonEscape(message) + "\"}";
    return response;
}

// The "error" of a JSON error answer; its body when it has none.
std::string errorText(HttpResponse const& response)
{
    Json json;
    if (parseJson(response.body, json))
    {
        if (auto const* error = json.get("error"); error != nullptr && error->kind == Json::Kind::String)
        {
            return error->text;
        }
    }
    return response.body;
}

// A request body written to a file as it arrives (HttpBodyFiles). Removes the file unless it was handed on.
struct BodyFile
{
    HttpRequest request;
    int fd = -1;
    std::string path;
    std::uint64_t remaining = 0;
    std::uint64_t length = 0; // the Content-Length
    // Refused (HttpBodyFiles::admit, busy): the body is read and dropped, then this is the answer.
    std::optional<HttpResponse> refusal;
    std::string error;

    BodyFile() = default;
    BodyFile(BodyFile const&) = delete;
    BodyFile& operator=(BodyFile const&) = delete;
    ~BodyFile()
    {
        if (fd >= 0)
        {
            ::close(fd);
        }
        if (!path.empty())
        {
            ::unlink(path.c_str());
        }
    }

    // Keeps reading past a write error or the size limit, so the client gets the answer, not a reset.
    void write(char const* data, std::size_t size)
    {
        remaining -= size;
        while (fd >= 0 && size > 0)
        {
            auto const n = ::write(fd, data, size);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n <= 0)
            {
                error = std::string("the upload could not be written: ") + std::strerror(errno);
                ::close(fd);
                fd = -1;
                ::unlink(path.c_str());
                path.clear();
                return;
            }
            data += n;
            size -= static_cast<std::size_t>(n);
        }
    }
};
} // namespace

bool originAllowed(std::string const& origin, std::string const& host, std::string const& forwardedHost)
{
    if (origin.empty())
    {
        return true;
    }
    auto const scheme = origin.find("://");
    if (scheme == std::string::npos || origin.find_first_of(", \t") != std::string::npos)
    {
        return false;
    }
    // Lower case, the first host of a proxy's list, without the default ports.
    auto const normal = [](std::string const& text) {
        auto name = lower(text.substr(0, text.find_first_of(", \t")));
        for (std::string const port : {":80", ":443"})
        {
            if (name.ends_with(port))
            {
                return name.substr(0, name.size() - port.size());
            }
        }
        return name;
    };
    auto const site = normal(origin.substr(scheme + 3));
    return !site.empty() && (site == normal(host) || site == normal(forwardedHost));
}

struct HttpServer::Impl
{
    int listenFd = -1;
    int boundPort = 0;
    std::atomic<bool> run{false};
    std::thread thread;
    HttpHandler handler;
    HttpBodyFiles bodyFiles;
    struct Conn
    {
        int fd = -1;
        bool websocket = false;
        std::string buffer;
        bool closing = false; // shut down by broadcast; the loop closes it
        // Bytes still to send. The loop and broadcast() only send what the socket takes at once
        // (MSG_DONTWAIT), so a client that reads slowly or not at all never holds up the server.
        std::string out;
        bool closeAfter = false; // an HTTP answer: close once `out` is sent
        std::string peer;
        std::chrono::steady_clock::time_point lastSent = std::chrono::steady_clock::now();
        std::shared_ptr<BodyFile> body; // set while a body goes to a file
        std::chrono::steady_clock::time_point lastData = std::chrono::steady_clock::now();
        // The head has arrived: this connection counts as served (kMaxServed).
        bool served = false;
        std::size_t bodyLength = 0; // of a body that arrives in memory
        // When the connection, its body or its answer began (kHeadTime, kBodyTime).
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    };
    std::mutex connMu;
    std::vector<Conn> conns;
    // Handlers of requests with a body file run here, so a long one (an upload) does not hold the loop.
    struct Worker
    {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> handled; // the next upload may start
        std::shared_ptr<std::atomic<bool>> done;    // the thread can be joined
    };
    std::mutex workerMu;
    std::vector<Worker> workers;

    HttpResponse handle(HttpRequest const& request)
    {
        // A handler that throws answers 500; it must not end the process.
        try
        {
            return handler ? handler(request) : HttpResponse{};
        }
        catch (std::exception const& ex)
        {
            return errorResponse(500, ex.what());
        }
    }

    // Runs `work` on a thread of its own, which closes `fd` at the end. False when no thread can be made.
    bool startThread(int fd, std::shared_ptr<std::atomic<bool>> const& handled, std::function<void()> work)
    {
        try
        {
            auto done = std::make_shared<std::atomic<bool>>(false);
            std::lock_guard lock{workerMu};
            workers.reserve(workers.size() + 1);
            workers.push_back(Worker{std::thread([fd, work = std::move(work), handled, done] {
                try
                {
                    work();
                }
                catch (std::exception const& ex)
                {
                    logWarn("http_connection_ended", {{"reason", ex.what()}});
                }
                ::close(fd);
                handled->store(true);
                done->store(true);
            }),
                handled, done});
            return true;
        }
        catch (std::exception const& ex)
        {
            logWarn("http_connection_refused", {{"reason", ex.what()}});
            return false;
        }
    }

    bool startWorker(int fd, HttpRequest const& request)
    {
        auto handled = std::make_shared<std::atomic<bool>>(false);
        bool const started = startThread(fd, handled, [this, fd, request, handled] {
            auto const message = responseText(handle(request));
            ::unlink(request.bodyPath.c_str());
            handled->store(true);
            sendAll(fd, message.data(), message.size());
        });
        if (!started)
        {
            ::unlink(request.bodyPath.c_str());
        }
        return started;
    }

    // Sends response.file. A client that takes nothing for kSendStall, or the server's stop, ends it.
    bool startFile(int fd, HttpResponse const& response)
    {
        return startThread(fd, std::make_shared<std::atomic<bool>>(true), [this, fd, response] {
            int const file = ::open(response.file.c_str(), O_RDONLY | O_CLOEXEC);
            struct stat info{};
            if (file < 0 || ::fstat(file, &info) != 0)
            {
                auto const message = responseText(errorResponse(404, "the file is no longer there"));
                sendAll(fd, message.data(), message.size());
            }
            else if (auto const head = responseText(response, static_cast<std::uint64_t>(info.st_size)); sendAll(fd, head.data(), head.size()))
            {
                ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
                auto last = std::chrono::steady_clock::now();
                for (off_t at = 0; at < info.st_size && run.load() && std::chrono::steady_clock::now() - last < kSendStall;)
                {
                    pollfd ready{fd, POLLOUT, 0};
                    if (::poll(&ready, 1, 200) <= 0)
                    {
                        continue;
                    }
                    auto const n = ::sendfile(fd, file, &at, 4 << 20);
                    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
                    {
                        break;
                    }
                    if (n > 0)
                    {
                        last = std::chrono::steady_clock::now();
                    }
                }
            }
            if (file >= 0)
            {
                ::close(file);
            }
        });
    }

    // Requests with a body file in progress: received or handled.
    std::size_t activeBodies()
    {
        std::size_t count = 0;
        for (auto const& conn : conns)
        {
            count += conn.body && !conn.body->refusal ? 1 : 0;
        }
        std::lock_guard lock{workerMu};
        for (auto const& worker : workers)
        {
            count += worker.handled->load() ? 0 : 1;
        }
        return count;
    }

    // Connections with a request, WebSockets and threads (kMaxServed).
    std::size_t servedCount()
    {
        auto const count = std::count_if(conns.begin(), conns.end(), [](Conn const& conn) { return conn.fd >= 0 && conn.served; });
        std::lock_guard lock{workerMu};
        return static_cast<std::size_t>(count) + workers.size();
    }

    static bool fromHere(HttpRequest const& request)
    {
        auto const header = [&](char const* name) {
            auto const found = request.headers.find(name);
            return found == request.headers.end() ? std::string{} : found->second;
        };
        return originAllowed(header("origin"), header("host"), header("x-forwarded-host"));
    }

    void reapWorkers(bool all)
    {
        std::lock_guard lock{workerMu};
        for (auto it = workers.begin(); it != workers.end();)
        {
            if (all || it->done->load())
            {
                it->thread.join();
                it = workers.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    // Sends as much of conn.out as the socket takes without waiting. False: the connection failed.
    static bool flush(Conn& conn, std::chrono::steady_clock::time_point now)
    {
        while (!conn.out.empty())
        {
            auto const n = ::send(conn.fd, conn.out.data(), conn.out.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                return true;
            }
            if (n <= 0)
            {
                return false;
            }
            conn.out.erase(0, static_cast<std::size_t>(n));
            conn.lastSent = now;
        }
        return true;
    }

    void loop()
    {
        while (run.load())
        {
            // What a round lost by an exception is closed by the time limits.
            try
            {
                round();
            }
            catch (std::exception const& ex)
            {
                logWarn("http_round_failed", {{"reason", ex.what()}});
            }
        }
    }

    void round()
    {
        std::vector<pollfd> fds;
        fds.push_back(pollfd{listenFd, POLLIN, 0});
        {
            std::lock_guard lock{connMu};
            for (auto const& conn : conns)
            {
                fds.push_back(pollfd{conn.fd, static_cast<short>(POLLIN | (conn.out.empty() ? 0 : POLLOUT)), 0});
            }
        }
        if (::poll(fds.data(), static_cast<nfds_t>(fds.size()), 200) < 0)
        {
            return;
        }
        bool full = false; // no room for another connection
        if (!fds.empty() && (fds[0].revents & POLLIN) != 0)
        {
            int const fd = ::accept(listenFd, nullptr, nullptr);
            if (fd >= 0)
            {
                // The loop never waits for a client (MSG_DONTWAIT). An upload's answer is sent
                // by its worker thread; a client that stops reading holds that worker 2 s at most.
                timeval timeout{2, 0};
                ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
                Conn conn;
                conn.fd = fd;
                conn.peer = peerOf(fd);
                std::lock_guard lock{connMu};
                conns.push_back(std::move(conn));
                full = conns.size() > kMaxConnections;
            }
            else if (errno == EMFILE || errno == ENFILE)
            {
                full = true;
            }
        }
        reapWorkers(false);
        struct Job
        {
            int fd = -1;
            HttpRequest request;
            bool fixed = false; // `response` is the answer (no handler)
            HttpResponse response;
        };
        std::vector<Job> jobs;
        std::vector<int> drop;
        auto answer = [&](Conn& conn, Job job) {
            conn.since = std::chrono::steady_clock::now();
            jobs.push_back(std::move(job));
        };
        // A body file is complete: its handler runs on a worker, or a refusal is sent.
        auto finishBody = [&](Conn& conn) {
            auto body = std::move(conn.body);
            if (!body->refusal && !body->error.empty() && bodyFiles.failed)
            {
                bodyFiles.failed(body->request, body->length, 500, body->error);
            }
            if (body->refusal || !body->error.empty())
            {
                answer(conn, Job{conn.fd, {}, true, body->refusal ? *body->refusal : errorResponse(500, body->error)});
                return;
            }
            ::close(body->fd);
            body->fd = -1;
            body->request.bodyPath = body->path;
            body->path.clear(); // the worker removes it
            if (startWorker(conn.fd, body->request))
            {
                conn.fd = -1; // the worker's now
            }
            else
            {
                answer(conn, Job{conn.fd, {}, true, errorResponse(503, "no thread for the request")});
            }
        };
        {
            std::unique_lock lock{connMu};
            auto const now = std::chrono::steady_clock::now();
            for (std::size_t i = 1; i < fds.size() && i - 1 < conns.size(); ++i)
            {
                if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
                {
                    continue;
                }
                auto& conn = conns[i - 1];
                char buf[65536];
                auto const n = ::recv(conn.fd, buf, sizeof(buf), 0);
                if (n <= 0)
                {
                    drop.push_back(conn.fd);
                    continue;
                }
                conn.lastData = now;
                if (conn.closeAfter)
                {
                    continue; // answered; more input is not read as a new request
                }
                if (conn.body)
                {
                    // Only this thread changes `conns`: the disk write does not hold up broadcast().
                    auto const body = conn.body;
                    lock.unlock();
                    body->write(buf, std::min<std::size_t>(static_cast<std::size_t>(n), body->remaining));
                    lock.lock();
                    if (conn.body->remaining == 0)
                    {
                        finishBody(conn);
                    }
                    continue;
                }
                conn.buffer.append(buf, buf + n);
                if (conn.websocket)
                {
                    if (!conn.buffer.empty() && (static_cast<unsigned char>(conn.buffer[0]) & 0x0f) == 0x8)
                    {
                        drop.push_back(conn.fd);
                    }
                    conn.buffer.clear();
                    continue;
                }
                auto const headerEnd = conn.buffer.find("\r\n\r\n");
                if (std::min(headerEnd, conn.buffer.size()) > kMaxHead)
                {
                    conn.served = true;
                    answer(conn, Job{conn.fd, {}, true, errorResponse(431, "the request's head is over 64 KB")});
                    conn.buffer.clear();
                    continue;
                }
                if (headerEnd == std::string::npos)
                {
                    continue;
                }
                std::string const head = conn.buffer.substr(0, headerEnd);
                std::size_t bodyLen = 0;
                bool badLength = false;
                bool lengthSeen = false;
                HttpRequest request;
                std::istringstream lines(head);
                std::string requestLine;
                std::getline(lines, requestLine);
                if (!requestLine.empty() && requestLine.back() == '\r')
                {
                    requestLine.pop_back();
                }
                std::istringstream rl(requestLine);
                std::string target;
                rl >> request.method >> target;
                auto const q = target.find('?');
                if (q == std::string::npos)
                {
                    request.path = target;
                }
                else
                {
                    request.path = target.substr(0, q);
                    request.query = target.substr(q + 1);
                }
                std::string line;
                while (std::getline(lines, line))
                {
                    if (!line.empty() && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    auto const colon = line.find(':');
                    if (colon == std::string::npos)
                    {
                        continue;
                    }
                    auto key = lower(line.substr(0, colon));
                    auto value = line.substr(colon + 1);
                    while (!value.empty() && value.front() == ' ')
                    {
                        value.erase(value.begin());
                    }
                    request.headers[key] = value;
                    if (key == "content-length")
                    {
                        // Digits only, and the same value when repeated (RFC 9110 §8.6).
                        while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
                        {
                            value.pop_back();
                        }
                        bool const digits = !value.empty() && value.size() <= 15 &&
                                            std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
                        auto const parsed = digits ? static_cast<std::size_t>(std::stoull(value)) : 0;
                        badLength = badLength || !digits || (lengthSeen && parsed != bodyLen);
                        bodyLen = parsed;
                        lengthSeen = true;
                    }
                }
                bool const bodyFile = bodyFiles.match && bodyFiles.match(request.method, request.path);
                // A body-file request answered here: the answer, and the `failed` hook.
                auto const refuse = [&](HttpResponse const& response, std::string const& reason) {
                    if (bodyFile && bodyFiles.failed)
                    {
                        bodyFiles.failed(request, bodyLen, response.status, reason);
                    }
                    answer(conn, Job{conn.fd, {}, true, response});
                    conn.buffer.clear();
                };
                if (badLength)
                {
                    refuse(errorResponse(400, "invalid Content-Length"), "invalid Content-Length");
                    continue;
                }
                if (bodyFile && request.headers.count("transfer-encoding") != 0)
                {
                    static char const kChunked[] = "the upload needs a Content-Length (no chunked transfer)";
                    refuse(errorResponse(411, kChunked), kChunked);
                    continue;
                }
                std::optional<HttpResponse> refusal;
                if (!conn.served) // the head has just arrived
                {
                    conn.served = true;
                    conn.since = now;
                    bool const probe = bodyLen == 0 && (request.path == "/livez" || request.path == "/readyz");
                    if (!probe && servedCount() > kMaxServed)
                    {
                        refuse(errorResponse(503, "too many connections"), "too many connections");
                        continue;
                    }
                    if (request.method != "GET" && request.method != "HEAD" && request.method != "OPTIONS" && !fromHere(request))
                    {
                        refusal = errorResponse(403, "origin not allowed");
                    }
                    else if (!bodyFile && bodyLen > kMaxBody)
                    {
                        refusal = errorResponse(413, "the body is over 16 MB");
                    }
                    else if (!bodyFile && bodyLen > kMaxHead)
                    {
                        std::size_t all = bodyLen;
                        for (auto const& other : conns)
                        {
                            all += other.bodyLength;
                        }
                        if (all > kMaxBodies)
                        {
                            refusal = errorResponse(503, "too many large requests");
                        }
                        else
                        {
                            conn.bodyLength = bodyLen;
                        }
                    }
                    if (refusal && bodyLen == 0)
                    {
                        refuse(*refusal, errorText(*refusal));
                        continue;
                    }
                }
                if (bodyLen > 0 && (bodyFile || refusal))
                {
                    // To a file in bodyFiles.directory as it arrives, not into memory (1.8.2).
                    auto body = std::make_shared<BodyFile>();
                    body->remaining = bodyLen;
                    if (refusal)
                    {
                        body->refusal = refusal;
                    }
                    else if (bodyFiles.maxActive > 0 && activeBodies() >= bodyFiles.maxActive)
                    {
                        body->refusal = errorResponse(409, "an upload is already running; try again when it is stored");
                    }
                    else if (bodyFiles.admit)
                    {
                        body->refusal = bodyFiles.admit(request, bodyLen);
                    }
                    auto const expect = request.headers.find("expect");
                    bool const continues = expect != request.headers.end() && lower(expect->second) == "100-continue";
                    if (body->refusal && bodyFile && bodyFiles.failed)
                    {
                        bodyFiles.failed(request, bodyLen, body->refusal->status, errorText(*body->refusal));
                    }
                    if (continues && body->refusal)
                    {
                        // The client waits for 100 Continue: answer now, it does not send the body.
                        answer(conn, Job{conn.fd, {}, true, *body->refusal});
                        conn.buffer.clear();
                        continue;
                    }
                    if (continues)
                    {
                        static char const kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
                        conn.out += kContinue; // sent at the end of this round, without waiting
                    }
                    if (!body->refusal)
                    {
                        std::string pattern = bodyFiles.directory + "/body-XXXXXX";
                        body->fd = ::mkstemp(pattern.data());
                        if (body->fd < 0)
                        {
                            body->error = std::string("the upload could not be written: ") + std::strerror(errno);
                        }
                        else
                        {
                            body->path = pattern;
                            if (bodyFiles.started)
                            {
                                bodyFiles.started(request, bodyLen);
                            }
                        }
                    }
                    body->length = bodyLen;
                    body->request = std::move(request);
                    auto const have = std::min<std::size_t>(conn.buffer.size() - (headerEnd + 4), bodyLen);
                    body->write(conn.buffer.data() + headerEnd + 4, have);
                    conn.buffer.clear();
                    conn.body = std::move(body);
                    if (conn.body->remaining == 0)
                    {
                        finishBody(conn);
                    }
                    continue;
                }
                if (conn.buffer.size() < headerEnd + 4 + bodyLen)
                {
                    continue;
                }
                request.body = conn.buffer.substr(headerEnd + 4, bodyLen);
                conn.buffer = {};
                conn.bodyLength = 0;
                answer(conn, Job{conn.fd, std::move(request)});
            }
            for (auto const& conn : conns)
            {
                if (conn.fd < 0 || std::find(drop.begin(), drop.end(), conn.fd) != drop.end())
                {
                    continue;
                }
                // A head or a body in memory that takes too long; without room, the oldest connection without a head.
                if (!conn.body && !conn.websocket && !conn.closeAfter &&
                    ((full && !conn.served) || now - conn.since > (conn.served ? kBodyTime : kHeadTime)))
                {
                    full = full && conn.served;
                    drop.push_back(conn.fd);
                    continue;
                }
                // A body that stopped arriving: the connection is closed and its file removed.
                if (conn.body && bodyFiles.stallSeconds > 0 && now - conn.lastData > std::chrono::seconds(bodyFiles.stallSeconds))
                {
                    logWarn("upload_stalled", {{"path", conn.body->request.path}, {"remaining_bytes", std::to_string(conn.body->remaining)}});
                    if (!conn.body->refusal && bodyFiles.failed)
                    {
                        bodyFiles.failed(conn.body->request, conn.body->length, 0, "the body stopped arriving");
                    }
                    drop.push_back(conn.fd);
                }
            }
        }
        if (full) // no file handle, and nothing to close
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::vector<int> upgraded;
        std::vector<std::pair<int, std::string>> replies; // queued on the connection below
        for (auto const& job : jobs)
        {
            HttpResponse response = job.fixed ? job.response : handle(job.request);
            if (response.websocket && !fromHere(job.request))
            {
                response = errorResponse(403, "origin not allowed");
            }
            if (response.websocket)
            {
                auto const keyIt = job.request.headers.find("sec-websocket-key");
                auto const key = keyIt == job.request.headers.end() ? std::string{} : keyIt->second;
                auto const digest = sha1(std::string(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
                auto const accept = base64Encode(digest.data(), digest.size());
                std::string upgrade = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept +
                                      "\r\n\r\n";
                replies.emplace_back(job.fd, std::move(upgrade));
                upgraded.push_back(job.fd);
                continue;
            }
            if (!response.file.empty())
            {
                if (startFile(job.fd, response))
                {
                    std::lock_guard lock{connMu};
                    std::find_if(conns.begin(), conns.end(), [&](Conn const& conn) { return conn.fd == job.fd; })->fd = -1; // the thread's now
                    continue;
                }
                response = errorResponse(503, "no thread for the request");
            }
            replies.emplace_back(job.fd, responseText(response));
        }
        std::lock_guard lock{connMu};
        auto const now = std::chrono::steady_clock::now();
        for (auto& conn : conns)
        {
            for (auto& [fd, text] : replies)
            {
                if (fd == conn.fd)
                {
                    conn.out += text;
                    conn.lastSent = now;
                    if (std::find(upgraded.begin(), upgraded.end(), conn.fd) != upgraded.end())
                    {
                        conn.websocket = true;
                    }
                    else
                    {
                        conn.closeAfter = true;
                    }
                }
            }
            if (conn.fd < 0 || std::find(drop.begin(), drop.end(), conn.fd) != drop.end())
            {
                continue;
            }
            // Send what the socket takes now; the rest waits for POLLOUT.
            if (!flush(conn, now))
            {
                drop.push_back(conn.fd);
            }
            else if (conn.out.empty() && conn.closeAfter)
            {
                drop.push_back(conn.fd);
            }
            else if (!conn.out.empty() && now - conn.lastSent > kSendStall)
            {
                logWarn("http_client_dropped", {{"peer", conn.peer}, {"reason", "took nothing for 30 s"}, {"queued_bytes", std::to_string(conn.out.size())}});
                drop.push_back(conn.fd);
            }
        }
        // A dropped body's file goes first, so a client that sees the connection close finds
        // no file left behind.
        for (auto& conn : conns)
        {
            if (std::find(drop.begin(), drop.end(), conn.fd) != drop.end())
            {
                conn.body.reset();
            }
        }
        for (int fd : drop)
        {
            ::close(fd);
        }
        conns.erase(std::remove_if(conns.begin(), conns.end(),
                        [&](Conn const& conn) {
                            return conn.fd < 0 || std::find(drop.begin(), drop.end(), conn.fd) != drop.end();
                        }),
            conns.end());
    }
};

HttpServer::HttpServer()
    : impl_(new Impl)
{
}

HttpServer::~HttpServer()
{
    stop();
    delete impl_;
}

void HttpServer::start(int port, HttpHandler handler, HttpBodyFiles bodyFiles)
{
    stop();
    impl_->handler = std::move(handler);
    impl_->bodyFiles = std::move(bodyFiles);
    impl_->listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (impl_->listenFd < 0)
    {
        throw std::runtime_error("socket failed");
    }
    int const one = 1;
    ::setsockopt(impl_->listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::bind(impl_->listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        ::close(impl_->listenFd);
        impl_->listenFd = -1;
        throw StartupError(75, "cannot bind WEB_PORT " + std::to_string(port));
    }
    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    ::getsockname(impl_->listenFd, reinterpret_cast<sockaddr*>(&bound), &len);
    impl_->boundPort = ntohs(bound.sin_port);
    if (::listen(impl_->listenFd, SOMAXCONN) != 0)
    {
        throw std::runtime_error("listen failed");
    }
    impl_->run.store(true);
    impl_->thread = std::thread([this] { impl_->loop(); });
}

void HttpServer::stop()
{
    if (impl_ == nullptr || !impl_->run.load())
    {
        if (impl_ != nullptr && impl_->listenFd >= 0)
        {
            ::close(impl_->listenFd);
            impl_->listenFd = -1;
        }
        return;
    }
    impl_->run.store(false);
    if (impl_->listenFd >= 0)
    {
        ::shutdown(impl_->listenFd, SHUT_RDWR);
        ::close(impl_->listenFd);
        impl_->listenFd = -1;
    }
    if (impl_->thread.joinable())
    {
        impl_->thread.join();
    }
    impl_->reapWorkers(true);
    std::lock_guard lock{impl_->connMu};
    for (auto& conn : impl_->conns)
    {
        ::close(conn.fd);
    }
    impl_->conns.clear();
}

int HttpServer::port() const
{
    return impl_->boundPort;
}

bool portFree(int port)
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    int const one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    bool const free = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    ::close(fd);
    return free;
}

int httpGetStatus(std::string const& host, int port, std::string const& path, int timeoutMs)
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
    {
        ::close(fd);
        return 0;
    }
    timeval timeout{};
    timeout.tv_sec = timeoutMs / 1000;
    timeout.tv_usec = (timeoutMs % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        return 0;
    }
    auto const request = "GET " + path + " HTTP/1.0\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
    if (!sendAll(fd, request.data(), request.size()))
    {
        ::close(fd);
        return 0;
    }
    std::string response;
    char buf[1024];
    while (response.size() < 64)
    {
        auto const n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        response.append(buf, buf + n);
        if (response.find("\r\n") != std::string::npos)
        {
            break;
        }
    }
    ::close(fd);
    if (response.rfind("HTTP/", 0) != 0)
    {
        return 0;
    }
    auto const space = response.find(' ');
    if (space == std::string::npos)
    {
        return 0;
    }
    return std::atoi(response.c_str() + space + 1);
}

void HttpServer::broadcast(std::string const& text)
{
    std::vector<std::uint8_t> frame;
    frame.push_back(0x81);
    if (text.size() < 126)
    {
        frame.push_back(static_cast<std::uint8_t>(text.size()));
    }
    else if (text.size() < 65536)
    {
        frame.push_back(126);
        frame.push_back(static_cast<std::uint8_t>((text.size() >> 8) & 0xff));
        frame.push_back(static_cast<std::uint8_t>(text.size() & 0xff));
    }
    else
    {
        frame.push_back(127);
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            frame.push_back(static_cast<std::uint8_t>((static_cast<std::uint64_t>(text.size()) >> shift) & 0xff));
        }
    }
    frame.insert(frame.end(), text.begin(), text.end());
    auto const now = std::chrono::steady_clock::now();
    std::lock_guard lock{impl_->connMu};
    for (auto& conn : impl_->conns)
    {
        if (!conn.websocket || conn.closing)
        {
            continue;
        }
        // Never wait for a client: the message is queued and sent as the socket takes it. A UI
        // that falls more than kMaxQueuedBytes behind (asleep, on a slow link) is shut down, the
        // loop closes it, and the UI reconnects.
        if (conn.out.size() + frame.size() > kMaxQueuedBytes)
        {
            logWarn("websocket_client_dropped", {{"peer", conn.peer}, {"queued_bytes", std::to_string(conn.out.size())}});
            conn.closing = true;
            ::shutdown(conn.fd, SHUT_RDWR);
            continue;
        }
        conn.out.append(reinterpret_cast<char const*>(frame.data()), frame.size());
        if (!Impl::flush(conn, now))
        {
            conn.closing = true;
            ::shutdown(conn.fd, SHUT_RDWR);
        }
    }
}
} // namespace replay
