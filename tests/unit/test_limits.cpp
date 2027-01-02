// Limits and checks for what reaches the replay from outside, and what it may delete.
#include "app/engine.hpp"
#include "config/config.hpp"
#include "domain/scan.hpp"
#include "mxl/io.hpp"
#include "ops/httpserver.hpp"

#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace replay;

namespace
{
int connectTo(int port)
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    timeval const timeout{20, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

// The status of the answer, 0 when the connection was closed without one, -1 when nothing came in 20 s.
int statusOf(int fd)
{
    char buf[512];
    auto const n = ::recv(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0)
    {
        return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? -1 : 0;
    }
    buf[n] = 0;
    return std::atoi(buf + 9);
}

int ask(int port, std::string const& head, std::string const& body = {})
{
    int const fd = connectTo(port);
    std::string const text = head + "\r\nHost: replay.example:8150" + (body.empty() ? "" : "\r\nContent-Length: " + std::to_string(body.size())) + "\r\n\r\n" + body;
    for (std::size_t sent = 0; sent < text.size();)
    {
        auto const n = ::send(fd, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
        {
            break;
        }
        sent += static_cast<std::size_t>(n);
    }
    int const status = statusOf(fd);
    ::close(fd);
    return status;
}

struct Served
{
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "mxl-replay-limits";
    std::atomic<int> handled{0};
    HttpServer server;

    Served()
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "file") << "content";
        HttpBodyFiles files;
        files.match = [](std::string const& method, std::string const& path) { return method == "POST" && path == "/upload"; };
        files.directory = dir.string();
        server.start(
            0,
            [this](HttpRequest const& request) {
                ++handled;
                HttpResponse response;
                response.websocket = request.path == "/ws";
                response.file = request.path == "/file" ? (dir / "file").string() : "";
                response.body = "ok";
                return response;
            },
            files);
    }
    ~Served()
    {
        server.stop();
        std::filesystem::remove_all(dir);
    }
};
} // namespace

TEST_CASE("originAllowed: no Origin or the host the browser asked for")
{
    CHECK(originAllowed("", "replay:8150", ""));
    CHECK(originAllowed("http://replay:8150", "replay:8150", ""));
    CHECK(originAllowed("http://REPLAY.example:8150", "replay.Example:8150", ""));
    CHECK(originAllowed("https://replay.example", "replay.example", ""));
    CHECK(originAllowed("https://replay.example", "replay.example:443", ""));
    CHECK(originAllowed("http://replay.example:80", "replay.example", ""));
    CHECK(originAllowed("https://replay.example", "10.0.0.1:8150", "replay.example, proxy"));
    CHECK(originAllowed("http://[::1]:8150", "[::1]:8150", ""));
    CHECK_FALSE(originAllowed("http://other.example", "replay.example", ""));
    CHECK_FALSE(originAllowed("http://replay:8151", "replay:8150", ""));
    CHECK_FALSE(originAllowed("null", "replay:8150", ""));
    CHECK_FALSE(originAllowed("null", "null", "null"));
    CHECK_FALSE(originAllowed("http://", "", ""));
    CHECK_FALSE(originAllowed("http://a http://replay:8150", "replay:8150", ""));
}

TEST_CASE("a write, an upload or a websocket from a foreign origin is refused and changes nothing")
{
    Served served;
    int const port = served.server.port();
    std::string const foreign = "\r\nOrigin: http://other.example";
    std::string const own = "\r\nOrigin: http://replay.example:8150";
    for (std::string const method : {"POST", "PUT", "PATCH", "DELETE"})
    {
        CHECK(ask(port, method + " /x HTTP/1.1" + foreign) == 403);
        CHECK(ask(port, method + " /x HTTP/1.1\r\nContent-Type: text/plain" + foreign, "{}") == 403);
        CHECK(ask(port, method + " /x HTTP/1.1\r\nOrigin: null", "{}") == 403);
    }
    CHECK(ask(port, "POST /upload HTTP/1.1" + foreign, std::string(300000, 'x')) == 403);
    CHECK(served.handled.load() == 0);
    CHECK(ask(port, "GET /ws HTTP/1.1\r\nSec-WebSocket-Key: a" + foreign) == 403);
    // The own page, a client without an Origin, and reading.
    CHECK(ask(port, "POST /x HTTP/1.1" + own, "{}") == 200);
    CHECK(ask(port, "POST /x HTTP/1.1", "{}") == 200);
    CHECK(ask(port, "POST /upload HTTP/1.1" + own, std::string(300000, 'x')) == 200);
    CHECK(ask(port, "GET /ws HTTP/1.1\r\nSec-WebSocket-Key: a" + own) == 101);
    CHECK(ask(port, "GET /x HTTP/1.1" + foreign) == 200);
}

TEST_CASE("the head and the body of a request are limited, an upload is not")
{
    Served served;
    int const port = served.server.port();
    CHECK(ask(port, "GET /x HTTP/1.1\r\nX: " + std::string(60000, 'a')) == 200);
    CHECK(ask(port, "GET /x HTTP/1.1\r\nX: " + std::string(70000, 'a')) == 431);
    // A head without an end is answered too.
    int const endless = connectTo(port);
    std::string const line(200000, 'a');
    (void)!::send(endless, line.data(), line.size(), MSG_NOSIGNAL);
    CHECK(statusOf(endless) == 431);
    ::close(endless);
    std::string const body(16 * 1024 * 1024, 'x');
    CHECK(ask(port, "POST /x HTTP/1.1", body) == 200);
    CHECK(ask(port, "POST /x HTTP/1.1", body + "x") == 413);
    CHECK(ask(port, "POST /upload HTTP/1.1", body + body) == 200);
    // Four bodies of 16 MiB on their way are the most; a small one still fits.
    std::vector<int> open;
    for (int i = 0; i < 4; ++i)
    {
        open.push_back(connectTo(port));
        std::string const head = "POST /x HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        (void)!::send(open.back(), head.data(), head.size(), MSG_NOSIGNAL);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(ask(port, "POST /x HTTP/1.1", std::string(100000, 'x')) == 503);
    CHECK(ask(port, "POST /x HTTP/1.1", std::string(1000, 'x')) == 200);
    for (int const fd : open)
    {
        ::close(fd);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(ask(port, "POST /x HTTP/1.1", std::string(100000, 'x')) == 200);
}

TEST_CASE("at the connection limit the health checks are still answered")
{
    rlimit files{};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &files) == 0);
    files.rlim_cur = files.rlim_max; // both ends of the connections are in this process
    ::setrlimit(RLIMIT_NOFILE, &files);
    Served served;
    int const port = served.server.port();
    std::vector<int> open;
    for (int i = 0; i < 256; ++i)
    {
        open.push_back(connectTo(port));
        std::string const head = "GET /ws HTTP/1.1\r\nSec-WebSocket-Key: a\r\n\r\n";
        REQUIRE(::send(open.back(), head.data(), head.size(), MSG_NOSIGNAL) > 0);
        REQUIRE(statusOf(open.back()) == 101);
    }
    CHECK(ask(port, "GET /x HTTP/1.1") == 503);
    CHECK(ask(port, "GET /livez HTTP/1.1") == 200);
    CHECK(ask(port, "GET /readyz HTTP/1.1") == 200);
    ::close(open.back());
    open.pop_back();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(ask(port, "GET /x HTTP/1.1") == 200);
    // Connections that say nothing take no place from the others: the oldest of them go.
    std::vector<int> silent;
    for (int i = 0; i < 400; ++i)
    {
        silent.push_back(connectTo(port));
    }
    auto const began = std::chrono::steady_clock::now();
    CHECK(ask(port, "GET /livez HTTP/1.1") == 200);
    CHECK(ask(port, "GET /x HTTP/1.1") == 200);
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(1));
    CHECK(statusOf(silent.front()) == 0);
    for (auto const& all : {open, silent})
    {
        for (int const fd : all)
        {
            ::close(fd);
        }
    }
}

TEST_CASE("a connection whose request does not arrive is closed after 10 s")
{
    Served served;
    int const silent = connectTo(served.server.port());
    int const slow = connectTo(served.server.port());
    int const page = connectTo(served.server.port());
    std::string const head = "GET /ws HTTP/1.1\r\nSec-WebSocket-Key: a\r\n\r\n";
    REQUIRE(::send(page, head.data(), head.size(), MSG_NOSIGNAL) > 0);
    REQUIRE(statusOf(page) == 101);
    auto const began = std::chrono::steady_clock::now();
    std::atomic<bool> stop{false};
    std::thread drip([&] {
        while (!stop.load() && ::send(slow, "a", 1, MSG_NOSIGNAL) == 1)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    });
    CHECK(statusOf(silent) == 0);
    CHECK(statusOf(slow) == 0);
    auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    CHECK(seconds > 9);
    CHECK(seconds < 12);
    stop.store(true);
    drip.join();
    // A page that only listens stays.
    served.server.broadcast("still here");
    char buf[32];
    CHECK(::recv(page, buf, sizeof(buf), 0) == 12);
    for (int const fd : {silent, slow, page})
    {
        ::close(fd);
    }
}

TEST_CASE("without a thread for an upload or a download the answer is 503")
{
    Served served;
    int const port = served.server.port();
    CHECK(ask(port, "GET /file HTTP/1.1") == 200);
    rlimit before{};
    REQUIRE(::getrlimit(RLIMIT_NPROC, &before) == 0);
    rlimit const none{1, before.rlim_max};
    REQUIRE(::setrlimit(RLIMIT_NPROC, &none) == 0);
    bool limited = false;
    try
    {
        std::thread([] {}).join();
    }
    catch (std::system_error const&)
    {
        limited = true;
    }
    if (limited) // not as root
    {
        CHECK(ask(port, "GET /file HTTP/1.1") == 503);
        CHECK(ask(port, "POST /upload HTTP/1.1", "abc") == 503);
        CHECK(ask(port, "GET /livez HTTP/1.1") == 200);
    }
    ::setrlimit(RLIMIT_NPROC, &before);
    CHECK(ask(port, "GET /file HTTP/1.1") == 200);
    CHECK(std::distance(std::filesystem::directory_iterator(served.dir), std::filesystem::directory_iterator{}) == 1); // only "file"
}

TEST_CASE("the start removes only files the replay made in its storage")
{
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-foreign";
    std::filesystem::remove_all(dir);
    auto const media = dir / "media";
    for (std::string const folder : {"incoming", "downloads", ".mxl-replay-downloads"})
    {
        std::filesystem::create_directories(media / folder / "holiday");
        for (std::string const file : {"body-aB3xY9", "download-12.mxf", "body-text.txt", "download-final.mxf", "holiday/film.mov"})
        {
            std::ofstream(media / folder / file) << "x";
        }
    }
    std::filesystem::create_symlink(dir, media / "incoming" / "body-link01");
    Engine const engine(loadConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
                                       {"REPLAY_STORAGE_DIR", media.string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
                                       {"NMOS_HOST_ADDRESS", "192.0.2.10"}, {"HOST_ID", "ci"}},
        {})
                            .config);
    for (std::string const folder : {"incoming", "downloads", ".mxl-replay-downloads"})
    {
        for (std::string const file : {"body-text.txt", "download-final.mxf", "holiday/film.mov"})
        {
            CHECK_MESSAGE(std::filesystem::exists(media / folder / file), folder, "/", file);
        }
    }
    CHECK(std::filesystem::exists(media / "incoming" / "download-12.mxf"));
    CHECK(std::filesystem::exists(media / "downloads" / "download-12.mxf")); // not the replay's folder
    CHECK(std::filesystem::is_symlink(media / "incoming" / "body-link01"));
    // The leftovers of a crash, also of an older version.
    CHECK_FALSE(std::filesystem::exists(media / "incoming" / "body-aB3xY9"));
    CHECK_FALSE(std::filesystem::exists(media / ".mxl-replay-downloads" / "download-12.mxf"));
    std::filesystem::remove_all(dir);
}

TEST_CASE("the cleanup at exit removes only what MXL made, and no link's target")
{
    auto const root = std::filesystem::temp_directory_path() / "mxl-replay-clean";
    std::filesystem::remove_all(root);
    std::string const id = "11111111-1111-1111-1111-111111111111";
    auto const dir = root / "out";
    REQUIRE(ensureOutputDomain(dir.string(), id, 1).status == DomainStatus::Ready);
    std::filesystem::create_directories(dir / "a.mxl-flow" / "grains");
    std::filesystem::create_directories(dir / ".mxl-tmp-1");
    std::filesystem::create_directories(root / "elsewhere");
    std::ofstream(root / "elsewhere" / "data") << "x";
    std::filesystem::create_directory_symlink(root / "elsewhere", dir / "b.mxl-flow");
    std::filesystem::create_directories(dir / "notes");
    std::ofstream(dir / "notes" / "film.mov") << "x";
    std::string error;
    CHECK(removeOwnDomain(dir.string(), id, error));
    CHECK(std::filesystem::exists(dir / "notes" / "film.mov"));
    CHECK(std::filesystem::exists(root / "elsewhere" / "data"));
    for (std::string const gone : {"a.mxl-flow", "b.mxl-flow", ".mxl-tmp-1", "options.json", "domain_def.json"})
    {
        CHECK_MESSAGE(!std::filesystem::exists(std::filesystem::symlink_status(dir / gone)), gone);
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("how far behind a flow is read depends on its history")
{
    CHECK(readBehind(1, false) == -1);
    CHECK(readBehind(2, false) == 0);
    CHECK(readBehind(3, false) == 1);
    CHECK(readBehind(4, false) == 2);
    CHECK(readBehind(100, false) == 2);
    // Interlaced: a frame is two grains, and both must still be there.
    CHECK(readBehind(2, true) == -1);
    CHECK(readBehind(3, true) == 0);
    CHECK(readBehind(5, true) == 1);
    CHECK(readBehind(6, true) == 1);
    CHECK(readBehind(7, true) == 2);
    CHECK(readBehind(10, true) == 2);
}
