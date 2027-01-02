// Downloads as MXF and saved setups (SPECIFICATION.md §7.1 and §8.3, 1.12.0).
#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/mxf.hpp"
#include "media/timebase.hpp"
#include "ops/api.hpp"
#include "ops/httpserver.hpp"
#include "util/json.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <arpa/inet.h>
#include <doctest/doctest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace replay;

namespace
{
struct MxfFile
{
    std::string codec;
    int width = 0;
    int height = 0;
    AVRational rate{0, 1};
    bool interlaced = false;
    std::string timecode;
    // The luma of a pixel in the first and the second line of every frame.
    std::vector<std::pair<int, int>> luma;
    std::vector<std::vector<int>> audio; // per track, 24-bit samples
};

// Reads and decodes the whole file.
MxfFile readMxf(std::string const& path)
{
    MxfFile out;
    AVFormatContext* file = nullptr;
    REQUIRE(avformat_open_input(&file, path.c_str(), nullptr, nullptr) == 0);
    REQUIRE(avformat_find_stream_info(file, nullptr) >= 0);
    CHECK(std::string(file->iformat->name) == "mxf");
    auto const* video = file->streams[0];
    REQUIRE(video->codecpar->codec_type == AVMEDIA_TYPE_VIDEO);
    out.codec = avcodec_get_name(video->codecpar->codec_id);
    out.width = video->codecpar->width;
    out.height = video->codecpar->height;
    out.rate = video->r_frame_rate;
    if (auto const* tag = av_dict_get(file->metadata, "timecode", nullptr, 0); tag != nullptr)
    {
        out.timecode = tag->value;
    }
    out.audio.resize(file->nb_streams - 1);
    auto const* decoder = avcodec_find_decoder(video->codecpar->codec_id);
    auto* context = avcodec_alloc_context3(decoder);
    avcodec_parameters_to_context(context, video->codecpar);
    REQUIRE(avcodec_open2(context, decoder, nullptr) == 0);
    auto* packet = av_packet_alloc();
    auto* frame = av_frame_alloc();
    auto const receive = [&] {
        while (avcodec_receive_frame(context, frame) == 0)
        {
            bool const ten = frame->format == AV_PIX_FMT_YUV422P10LE;
            auto const at = [&](int line) {
                auto const* row = frame->data[0] + static_cast<std::ptrdiff_t>(line) * frame->linesize[0];
                return ten ? reinterpret_cast<std::uint16_t const*>(row)[40] : row[40] * 4;
            };
            out.luma.emplace_back(at(0), at(1));
            out.interlaced = (frame->flags & AV_FRAME_FLAG_INTERLACED) != 0;
        }
    };
    while (av_read_frame(file, packet) == 0)
    {
        if (packet->stream_index == 0)
        {
            CHECK(avcodec_send_packet(context, packet) == 0);
            receive();
        }
        else
        {
            CHECK(file->streams[packet->stream_index]->codecpar->codec_id == AV_CODEC_ID_PCM_S24LE);
            for (int i = 0; i + 2 < packet->size; i += 3)
            {
                out.audio[static_cast<std::size_t>(packet->stream_index - 1)].push_back(
                    static_cast<std::int32_t>(static_cast<std::uint32_t>(packet->data[i]) << 8 | static_cast<std::uint32_t>(packet->data[i + 1]) << 16 |
                                              static_cast<std::uint32_t>(packet->data[i + 2]) << 24) / 256);
            }
        }
        av_packet_unref(packet);
    }
    avcodec_send_packet(context, nullptr);
    receive();
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    avformat_close_input(&file);
    return out;
}

Frame10 flat(int width, int height, int luma)
{
    Frame10 frame;
    frame.allocate(width, height);
    frame.fill(static_cast<std::uint16_t>(luma), 512, 512);
    return frame;
}

constexpr std::uint64_t kPeriod = 20000000ull;
constexpr std::uint64_t kBase = 1000 * kPeriod;

struct Bench
{
    std::filesystem::path dir;
    LoadedConfig loaded;
    Engine engine;

    explicit Bench(std::string const& name, std::map<std::string, std::string> const& extra = {})
        : dir(std::filesystem::temp_directory_path() / ("mxl-replay-" + name))
        , loaded(load(dir, extra))
        , engine(loaded.config, loaded.flat)
    {
        engine.openBuffer();
    }
    static LoadedConfig load(std::filesystem::path const& dir, std::map<std::string, std::string> const& extra)
    {
        std::filesystem::remove_all(dir);
        std::map<std::string, std::string> env{{"REPLAY_FORMAT", "256x128p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"},
            {"REPLAY_DOWNLOAD_CODEC", "dnxhr-hq"}, {"REPLAY_AUDIO_TRACKS", R"([{"key":"a","label":"A","format":"stereo"},{"key":"b","label":"B","format":"mono"}])"},
            {"NMOS_HOST_ADDRESS", "192.0.2.10"}, {"HOST_ID", "ci"}};
        for (auto const& [key, value] : extra)
        {
            env[key] = value;
        }
        return loadConfig(env, {});
    }
    // Frame i has the luma 200 + 8 i, and on channel c the sound (c + 1) / 10 + i / 1000.
    void record(int frames)
    {
        for (int i = 0; i < frames; ++i)
        {
            std::vector<float> audio(960 * 3);
            for (std::size_t s = 0; s < audio.size(); ++s)
            {
                audio[s] = static_cast<float>(s % 3 + 1) * 0.1F + static_cast<float>(i) * 0.001F;
            }
            auto const tai = kBase + static_cast<std::uint64_t>(i) * kPeriod;
            engine.ingestAudio(1, tai, std::move(audio), 3);
            engine.ingestVideo(1, 1, tai, flat(256, 128, 200 + 8 * i));
        }
    }
    // A clip of the frames `in` to `out`, both included.
    std::string clip(std::string const& name, int in, int out)
    {
        engine.setPosition(1, kBase + static_cast<std::uint64_t>(in) * kPeriod);
        engine.markIn(1);
        engine.setPosition(1, kBase + static_cast<std::uint64_t>(out) * kPeriod);
        engine.markOut(1);
        std::string error;
        auto const id = engine.createClip(1, name, false, true, error);
        REQUIRE_MESSAGE(!id.empty(), error);
        return id;
    }
    HttpResponse call(std::string const& method, std::string const& path, std::string const& body = {}, std::string const& query = {})
    {
        HttpRequest request;
        request.method = method;
        request.path = path;
        request.body = body;
        request.query = query;
        return handleApi(engine, request, {});
    }
    Json download()
    {
        Json status;
        REQUIRE(parseJson(engine.statusJson(), status));
        return *status.get("download");
    }
    std::string finished()
    {
        for (int i = 0; i < 1000 && download().get("state")->text == "running"; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return download().get("state")->text;
    }
};

std::string idOf(HttpResponse const& response)
{
    Json body;
    REQUIRE(parseJson(response.body, body));
    REQUIRE_MESSAGE(body.get("id") != nullptr, response.body);
    return body.get("id")->text;
}
} // namespace

TEST_CASE("each codec writes an MXF file with the pictures in order and every audio channel as a track")
{
    struct Case
    {
        DownloadCodec codec;
        char const* format;
        char const* name;
        AVRational rate;
        bool interlaced;
        std::size_t frames; // of 9 house frames
    };
    for (auto const& test : {Case{DownloadCodec::AvcIntra100, "1080p50", "h264", {50, 1}, false, 9}, Case{DownloadCodec::AvcIntra100, "1080i25", "h264", {25, 1}, true, 9},
             Case{DownloadCodec::AvcIntra100, "1080p5994", "h264", {60000, 1001}, false, 9}, Case{DownloadCodec::AvcIntra100, "1280x720p50", "h264", {50, 1}, false, 9},
             Case{DownloadCodec::XdcamHd422, "1080p50", "mpeg2video", {25, 1}, true, 5}, Case{DownloadCodec::XdcamHd422, "1080p5994", "mpeg2video", {30000, 1001}, true, 5},
             Case{DownloadCodec::XdcamHd422, "1080i25", "mpeg2video", {25, 1}, true, 9}, Case{DownloadCodec::XdcamHd422, "1080p25", "mpeg2video", {25, 1}, false, 9},
             Case{DownloadCodec::XdcamHd422, "1280x720p50", "mpeg2video", {50, 1}, false, 9}, Case{DownloadCodec::DnxhrHq, "1080p50", "dnxhd", {50, 1}, false, 9},
             Case{DownloadCodec::DnxhrHq, "640x360p25", "dnxhd", {25, 1}, false, 9}})
    {
        CAPTURE(downloadCodecName(test.codec));
        CAPTURE(test.format);
        auto const house = parseVideoFormat(test.format);
        REQUIRE(downloadCodecProblem(test.codec, house).empty());
        auto const path = (std::filesystem::temp_directory_path() / "mxl-replay-codec.mxf").string();
        std::size_t samples = 0;
        {
            // 01:00:10 and 6 frames after the epoch.
            auto const start = 3610000000000ull + 6 * static_cast<std::uint64_t>(1000000000ull * house.rateDen / house.rateNum) + 1000;
            MxfWriter writer(path, test.codec, house, 3, start);
            for (int i = 0; i < 9; ++i)
            {
                auto const count = static_cast<std::size_t>(audioSamplesForFrame(static_cast<std::uint64_t>(i), house.rateNum, house.rateDen));
                std::vector<float> audio(count * 3);
                for (std::size_t s = 0; s < audio.size(); ++s)
                {
                    audio[s] = static_cast<float>(s % 3 + 1) * 0.1F + static_cast<float>(i) * 0.001F;
                }
                samples += count;
                writer.add(flat(house.width, house.height, 200 + 64 * i), audio);
            }
            writer.finish();
        }
        auto const file = readMxf(path);
        CHECK(file.codec == test.name);
        CHECK(file.width == house.width);
        CHECK(file.height == house.height);
        CHECK(av_cmp_q(file.rate, test.rate) == 0);
        CHECK(file.interlaced == test.interlaced);
        CHECK(file.timecode == (test.frames == 9 ? "01:00:10:06" : "01:00:10:03"));
        REQUIRE(file.luma.size() == test.frames);
        for (std::size_t i = 0; i < test.frames; ++i)
        {
            bool const woven = test.frames == 5;
            CHECK(std::abs(file.luma[i].first - static_cast<int>(200 + 64 * (woven ? 2 * i : i))) <= 8);
            CHECK(std::abs(file.luma[i].second - static_cast<int>(200 + 64 * (woven ? std::min<std::size_t>(2 * i + 1, 8) : i))) <= 8);
        }
        REQUIRE(file.audio.size() == 3);
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            REQUIRE(file.audio[channel].size() >= samples);
            CHECK(std::abs(file.audio[channel].front() / 8388607.0 - 0.1 * static_cast<double>(channel + 1)) < 1e-6);
            CHECK(std::abs(file.audio[channel][samples - 1] / 8388607.0 - 0.1 * static_cast<double>(channel + 1) - 0.008) < 1e-6);
        }
        std::filesystem::remove(path);
    }
}

TEST_CASE("XDCAM keeps its 50 Mbit/s on a picture that is hard to code")
{
    auto const house = parseVideoFormat("1080i25");
    auto const path = (std::filesystem::temp_directory_path() / "mxl-replay-noise.mxf").string();
    {
        MxfWriter writer(path, DownloadCodec::XdcamHd422, house, 2, 0);
        std::uint32_t seed = 1;
        for (int i = 0; i < 50; ++i)
        {
            auto frame = flat(1920, 1080, 500);
            for (auto& sample : frame.y)
            {
                seed = seed * 1664525u + 1013904223u;
                sample = static_cast<std::uint16_t>(300 + (seed >> 23));
            }
            writer.add(frame, std::vector<float>(3840));
        }
        writer.finish();
    }
    auto const bits = static_cast<double>(std::filesystem::file_size(path)) * 8 / 2;
    CHECK(bits < 1.15 * 8 * downloadBytesPerSecond(DownloadCodec::XdcamHd422, house, 2));
    CHECK(readMxf(path).luma.size() == 50);
    std::filesystem::remove(path);
}

TEST_CASE("the download codec is a setting, and one that cannot hold the house format says which can")
{
    std::map<std::string, std::string> const base{{"NMOS_HOST_ADDRESS", "192.0.2.1"}};
    CHECK(loadConfig(base, {}).config.downloadCodec == DownloadCodec::AvcIntra100);
    CHECK_THROWS_AS((void)loadConfig({{"NMOS_HOST_ADDRESS", "192.0.2.1"}, {"REPLAY_DOWNLOAD_CODEC", "prores"}}, {}), ConfigError);
    CHECK(downloadCodecProblem(DownloadCodec::AvcIntra100, parseVideoFormat("2160p50")).find("dnxhr-hq") != std::string::npos);
    CHECK(downloadCodecProblem(DownloadCodec::DnxhrHq, parseVideoFormat("1080i25")).find("avc-intra-100") != std::string::npos);

    Bench bench("download-codec", {{"REPLAY_DOWNLOAD_CODEC", "xdcam-hd422"}});
    bench.record(5);
    auto const refused = bench.call("POST", "/api/v1/clips/" + bench.clip("a", 0, 3) + "/download");
    CHECK(refused.status == 400);
    CHECK(refused.body.find("REPLAY_DOWNLOAD_CODEC") != std::string::npos);
}

TEST_CASE("a clip and a playlist are downloaded with the recorded pictures and all audio channels")
{
    Bench bench("download");
    bench.record(40);
    auto const first = bench.clip("Goal 1/2 \"ä\"", 10, 19);
    auto const second = bench.clip("b", 30, 34);

    auto const made = bench.call("POST", "/api/v1/clips/" + first + "/download");
    CHECK(made.status == 202);
    auto const id = idOf(made);
    // The clip may go while its file is made.
    CHECK(bench.call("DELETE", "/api/v1/clips/" + first).status == 200);
    REQUIRE(bench.finished() == "ready");
    CHECK(bench.download().get("id")->text == id);
    CHECK(bench.download().get("progress")->text == "1");
    auto const answer = bench.call("GET", "/api/v1/downloads/" + id);
    CHECK(answer.status == 200);
    REQUIRE_FALSE(answer.headers.empty());
    CHECK(answer.headers.front().second == "attachment; filename=\"Goal 1_2 ____.mxf\"; filename*=UTF-8''Goal%201%2F2%20%22%C3%A4%22.mxf");
    auto file = readMxf(answer.file);
    REQUIRE(file.luma.size() == 10);
    CHECK(std::abs(file.luma.front().first - 280) <= 8);
    CHECK(std::abs(file.luma.back().first - 352) <= 8);
    REQUIRE(file.audio.size() == 3);
    CHECK(std::abs(file.audio[2].front() / 8388607.0 - 0.310) < 1e-6);
    CHECK(std::abs(file.audio[2][9599] / 8388607.0 - 0.319) < 1e-6);

    // A playlist: its clips one after the other, at 100 %, a deleted one is left out. It replaces the file before.
    auto const list = idOf(bench.call("POST", "/api/v1/playlists", R"({"name":"Show","entries":[{"clip_id":")" + second + R"(","speed":0.5},{"clip_id":")" + second + "\"}]}"));
    auto const next = idOf(bench.call("POST", "/api/v1/playlists/" + list + "/download"));
    REQUIRE(bench.finished() == "ready");
    CHECK_FALSE(std::filesystem::exists(answer.file));
    CHECK(bench.call("GET", "/api/v1/downloads/" + id).status == 404);
    auto const path = bench.call("GET", "/api/v1/downloads/" + next).file;
    file = readMxf(path);
    REQUIRE(file.luma.size() == 10);
    CHECK(std::abs(file.luma[4].first - 472) <= 8);
    CHECK(std::abs(file.luma[5].first - 440) <= 8);

    CHECK(bench.call("DELETE", "/api/v1/downloads/" + next).status == 200);
    CHECK(bench.download().get("state")->text.empty());
    for (int i = 0; i < 200 && std::filesystem::exists(path); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK(bench.call("DELETE", "/api/v1/downloads/" + next).status == 404);
    CHECK(bench.call("POST", "/api/v1/clips/nothing/download").status == 404);
    CHECK(bench.call("POST", "/api/v1/playlists/nothing/download").status == 404);
}

TEST_CASE("one download at a time; one that is stopped makes room for the next")
{
    Bench bench("download-busy", {{"REPLAY_FORMAT", "1920x1080p50"}, {"REPLAY_DOWNLOAD_CODEC", "avc-intra-100"}});
    for (int i = 0; i < 2; ++i)
    {
        bench.engine.ingestVideo(1, 1, kBase + static_cast<std::uint64_t>(i * 400) * kPeriod, flat(1920, 1080, 300));
    }
    auto const clip = bench.clip("long", 0, 400);
    auto const id = idOf(bench.call("POST", "/api/v1/clips/" + clip + "/download"));
    CHECK(bench.call("POST", "/api/v1/clips/" + clip + "/download").status == 409);
    CHECK(bench.call("GET", "/api/v1/downloads/" + id).status == 404);
    CHECK(bench.call("DELETE", "/api/v1/downloads/" + id).status == 200);
    auto const again = bench.call("POST", "/api/v1/clips/" + clip + "/download");
    CHECK(again.status == 202);
    CHECK(bench.download().get("state")->text == "running");
    CHECK_FALSE(std::filesystem::exists(bench.engine.downloadDirectory() + "/" + id + ".mxf"));
    // The engine ends with a download running: it stops it and leaves no file.
}

TEST_CASE("the http server sends a file with its length while it answers others")
{
    auto const path = std::filesystem::temp_directory_path() / "mxl-replay-send.bin";
    std::string content(40 * 1024 * 1024 + 3, '\0');
    for (std::size_t i = 0; i < content.size(); ++i)
    {
        content[i] = static_cast<char>(i * 7 + i / 251);
    }
    std::ofstream(path, std::ios::binary) << content;
    HttpServer server;
    server.start(0, [&](HttpRequest const& request) {
        HttpResponse response;
        response.body = "small";
        if (request.path == "/file" || request.path == "/gone")
        {
            response.file = request.path == "/file" ? path.string() : path.string() + ".gone";
        }
        return response;
    });
    auto const open = [&](std::string const& target) {
        int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(static_cast<std::uint16_t>(server.port()));
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0);
        auto const request = "GET " + target + " HTTP/1.1\r\nHost: x\r\n\r\n";
        REQUIRE(::send(fd, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size()));
        return fd;
    };
    auto const readAll = [](int fd) {
        std::string all;
        std::vector<char> part(1 << 20);
        for (ssize_t n = 0; (n = ::recv(fd, part.data(), part.size(), 0)) > 0;)
        {
            all.append(part.data(), static_cast<std::size_t>(n));
        }
        ::close(fd);
        return all;
    };
    int const slow = open("/file"); // takes nothing yet
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(readAll(open("/other")).find("small") != std::string::npos);
    CHECK(readAll(open("/gone")).rfind("HTTP/1.1 404", 0) == 0);
    auto const answer = readAll(slow);
    auto const body = answer.find("\r\n\r\n");
    REQUIRE(body != std::string::npos);
    CHECK(answer.find("Content-Length: " + std::to_string(content.size()) + "\r\n") < body);
    CHECK(answer.compare(body + 4, std::string::npos, content) == 0);
    // A client that never reads does not hold up the stop.
    int const stuck = open("/file");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto const began = std::chrono::steady_clock::now();
    server.stop();
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(2));
    ::close(stuck);
    std::filesystem::remove(path);
}

TEST_CASE("setups are kept by name")
{
    Bench bench("setups");
    CHECK(bench.call("GET", "/api/v1/setups").body == "[]");
    CHECK(bench.call("PUT", "/api/v1/setups", R"({"keys":{"live":"x"}})", "name=Sport%20%C3%A4").status == 200);
    CHECK(bench.call("PUT", "/api/v1/setups", R"({"keys":{"live":"y"}})", "name=Sport%20%C3%A4").status == 200);
    CHECK(bench.call("PUT", "/api/v1/setups", "{}", "name=b").status == 200);
    CHECK(bench.call("GET", "/api/v1/setups").body == "[\"b\",\"Sport ä\"]");
    CHECK(bench.call("GET", "/api/v1/setups", {}, "name=Sport%20%C3%A4").body == R"({"keys":{"live":"y"}})");
    CHECK(bench.call("PUT", "/api/v1/setups", "[]", "name=c").status == 400);
    CHECK(bench.call("PUT", "/api/v1/setups", "{}").status == 400);
    CHECK(bench.call("PUT", "/api/v1/setups", "{\"a\":\"" + std::string(70000, 'x') + "\"}", "name=c").status == 400);
    CHECK(bench.call("DELETE", "/api/v1/setups", {}, "name=b").status == 200);
    CHECK(bench.call("DELETE", "/api/v1/setups", {}, "name=b").status == 404);
    CHECK(bench.call("GET", "/api/v1/setups", {}, "name=b").status == 404);
}
