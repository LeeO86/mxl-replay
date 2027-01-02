// Downloads as MXF and saved setups (SPECIFICATION.md §7.1 and §8.3, 1.12.0).
#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/mxf.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "ops/api.hpp"
#include "ops/httpserver.hpp"
#include "tally/tsl.hpp"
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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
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
    bool topFirst = false;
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
            out.topFirst = (frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0;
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

TEST_CASE("a finished clip has the clip's speed, its whole length, and no sound below 100 %")
{
    Bench bench("finished-clip", {{"CH1_MOTION", "repeat"}});
    bench.record(40);
    auto const id = bench.clip("slow", 10, 14);
    REQUIRE(bench.call("PATCH", "/api/v1/clips/" + id, R"({"speed":0.5})").status == 200);
    REQUIRE(bench.call("POST", "/api/v1/clips/" + id + "/download", R"({"kind":"finished","channel":1})").status == 202);
    CHECK(bench.download().get("kind")->text == "finished");
    CHECK(bench.download().get("channel")->text == "1");
    REQUIRE(bench.finished() == "ready");
    CHECK(bench.download().get("progress")->text == "1");
    auto const file = readMxf(bench.call("GET", "/api/v1/downloads/" + bench.download().get("id")->text).file);
    // IN, a half, 11, … up to OUT: every picture twice, OUT once.
    REQUIRE(file.luma.size() == 9);
    for (std::size_t i = 0; i < 9; ++i)
    {
        CAPTURE(i);
        CHECK(std::abs(file.luma[i].first - (280 + 4 * static_cast<int>(i))) <= 8);
    }
    CHECK(file.timecode == "00:00:20:10");
    REQUIRE(file.audio.size() == 3);
    for (auto const& track : file.audio)
    {
        CHECK(std::all_of(track.begin(), track.end(), [](int sample) { return sample == 0; }));
    }

    // At 100 % it has the sound of its pictures.
    REQUIRE(bench.call("PATCH", "/api/v1/clips/" + id, R"({"speed":1})").status == 200);
    REQUIRE(bench.call("POST", "/api/v1/clips/" + id + "/download", R"({"kind":"finished","channel":1})").status == 202);
    REQUIRE(bench.finished() == "ready");
    auto const full = readMxf(bench.call("GET", "/api/v1/downloads/" + bench.download().get("id")->text).file);
    REQUIRE(full.luma.size() == 5);
    CHECK(std::abs(full.audio[1][3 * 960 + 10] / 8388607.0 - 0.213) < 1e-6);
}

TEST_CASE("a finished playlist is what the channel plays: order, speeds, transitions and the aux track")
{
    Bench bench("finished-list", {{"REPLAY_CHANNELS", "2"}, {"REPLAY_AUDIO_TRACKS", R"([{"key":"a","label":"A","format":"stereo"}])"}});
    for (int i = 0; i < 100; ++i)
    {
        std::vector<float> audio(960 * 2, 0.05F + static_cast<float>(i) * 0.002F);
        auto const tai = kBase + static_cast<std::uint64_t>(i) * kPeriod;
        bench.engine.ingestAudio(1, tai, std::move(audio), 2);
        bench.engine.ingestVideo(1, 1, tai, flat(256, 128, 100 + 8 * i));
    }
    auto const a = bench.clip("a", 10, 30);
    auto const b = bench.clip("b", 60, 80);
    auto const music = bench.clip("music", 40, 55);
    auto const list = idOf(bench.call("POST", "/api/v1/playlists",
        R"({"name":"Show","entries":[{"clip_id":")" + a + R"("},{"clip_id":")" + b + R"(","speed":0.5,"transition":"mix","transition_frames":6},{"clip_id":")" + a +
            R"(","speed":1,"transition":"mix","transition_frames":10}],"aux":{"source":")" + music + R"(","loop":true}})"));

    // What channel 2 plays, until the list ends.
    std::vector<int> luma;
    std::vector<float> sound;
    bench.engine.playPlaylist(2, list, true);
    for (int i = 0; i < 200; ++i)
    {
        auto const grain = bench.engine.render(2, (5000 + static_cast<std::uint64_t>(i)) * kPeriod);
        Frame10 picture;
        picture.allocate(256, 128);
        unpackV210(grain.v210.data(), 0, picture);
        luma.push_back(picture.y[40]);
        sound.push_back(grain.audio[960]);
    }

    REQUIRE(bench.call("POST", "/api/v1/playlists/" + list + "/download", R"({"kind":"finished","channel":1})").status == 202);
    REQUIRE(bench.finished() == "ready");
    auto const file = readMxf(bench.call("GET", "/api/v1/downloads/" + bench.download().get("id")->text).file);
    // 20 + 40 + 20 grains, less what the two transitions overlap, and the last OUT.
    CHECK(file.luma.size() > 60);
    CHECK(file.luma.size() <= 81);
    // The channel's first grain after Play is IN + 1; the file starts at IN.
    CHECK(std::abs(file.luma[0].first - 180) <= 8);
    for (std::size_t i = 1; i < file.luma.size(); ++i)
    {
        CAPTURE(i);
        CHECK(std::abs(file.luma[i].first - luma[i - 1]) <= 6);
    }
    // The aux track is in the sound all along, also in the slow motion.
    for (std::size_t i = 1; i + 1 < file.luma.size(); ++i)
    {
        CAPTURE(i);
        CHECK(file.audio[0][i * 960 + 480] != 0);
        // The aux starts with both, so it is one grain off against the pictures; and the ducking begins at the start.
        CHECK((i < 2 || std::abs(file.audio[0][i * 960 + 480] / 8388607.0 - sound[i - 1]) < 0.015));
    }
}

TEST_CASE("in a finished playlist an entry that holds or waits is followed by a cut, and a loop ends")
{
    Bench bench("finished-hold");
    bench.record(40);
    auto const a = bench.clip("a", 0, 4);
    auto const b = bench.clip("b", 30, 34);
    auto const list = idOf(bench.call("POST", "/api/v1/playlists", R"({"name":"x","loop":true,"entries":[{"clip_id":")" + a + R"(","end":"freeze"},{"clip_id":")" + b +
                                                                      R"(","transition":"mix","transition_frames":4,"auto_advance":false},{"clip_id":")" + a + R"(","end":"loop"}]})"));
    REQUIRE(bench.call("POST", "/api/v1/playlists/" + list + "/download", R"({"kind":"finished","channel":1})").status == 202);
    REQUIRE(bench.finished() == "ready");
    auto const file = readMxf(bench.call("GET", "/api/v1/downloads/" + bench.download().get("id")->text).file);
    // 4 + 4 + 4 steps and the last OUT, less the 2 frames every cut's sound overlaps.
    CHECK(file.luma.size() == 9);
    std::string order;
    for (auto const& line : file.luma)
    {
        char const entry = line.first < 260 ? 'a' : line.first > 420 ? 'b' : '?';
        if (order.empty() || order.back() != entry)
        {
            order += entry;
        }
    }
    CHECK(order == "aba");
    CHECK(std::abs(file.luma.back().first - 232) <= 8);
}

TEST_CASE("the channel of a finished clip shows the card, takes no command and is as after Stop when it ends")
{
    Bench bench("finished-channel", {{"REPLAY_CHANNELS", "2"}, {"TSL_MAP", "0:1"}});
    bench.record(100);
    auto const clip = bench.clip("long", 0, 99);
    std::string entries;
    for (int i = 0; i < 40; ++i)
    {
        entries += (i > 0 ? "," : "") + (R"({"clip_id":")" + clip + R"(","speed":0.25})");
    }
    auto const list = idOf(bench.call("POST", "/api/v1/playlists", R"({"name":"long","entries":[)" + entries + "]}"));
    auto const idle = idOf(bench.call("POST", "/api/v1/playlists", R"({"name":"idle","entries":[{"clip_id":")" + clip + "\"}]}"));
    auto const path = "/api/v1/playlists/" + list + "/download";
    auto const channel = [&](char const* key) {
        Json status;
        REQUIRE(parseJson(bench.engine.statusJson(), status));
        auto const* value = status.get("channels")->items[0].get(key);
        REQUIRE(value != nullptr);
        return value->kind == Json::Kind::Bool ? std::string(value->boolean ? "true" : "false") : value->text;
    };
    CHECK(bench.call("POST", path, R"({"kind":"finished"})").status == 400);
    CHECK(bench.call("POST", path, R"({"kind":"finished","channel":3})").status == 400);
    CHECK(bench.call("POST", path, R"({"kind":"other"})").status == 400);

    auto const red = [&](int lh) {
        TslMessage message;
        message.displays.resize(1);
        message.displays[0].lh = lh;
        return message;
    };
    bench.engine.applyTally(red(1));
    auto const refused = bench.call("POST", path, R"({"kind":"finished","channel":1})");
    CHECK(refused.status == 409);
    CHECK(refused.body.find("red tally") != std::string::npos);
    CHECK(channel("exporting") == "false");
    CHECK(bench.download().get("state")->text.empty());
    bench.engine.applyTally(red(0));

    bench.engine.playClip(1, clip);
    bench.engine.setSpeed(1, 1);
    (void)bench.engine.render(1, 9000 * kPeriod);
    auto const id = idOf(bench.call("POST", path, R"({"kind":"finished","channel":1})"));
    CHECK(channel("exporting") == "true");
    CHECK(bench.call("POST", "/api/v1/clips/" + clip + "/download").status == 409);
    auto const grain = bench.engine.render(1, 9001 * kPeriod);
    Frame10 picture;
    picture.allocate(256, 128);
    unpackV210(grain.v210.data(), 0, picture);
    CHECK(picture.y[0] == 100);
    CHECK(*std::max_element(picture.y.begin(), picture.y.end()) > 600);
    REQUIRE(grain.audio.size() == 960 * 3);
    CHECK(std::all_of(grain.audio.begin(), grain.audio.end(), [](float sample) { return sample == 0; }));
    CHECK_FALSE(grain.timecode.empty());
    CHECK_FALSE(grain.anc.empty());

    CHECK(bench.call("POST", "/api/v1/channels/1/transport", R"({"command":"play"})").status == 409);
    CHECK(bench.call("POST", "/api/v1/channels/1/transport", R"({"command":"stop"})").status == 409);
    CHECK(bench.call("POST", "/api/v1/shotbox/" + clip, R"({"channel":1})").status == 409);
    CHECK(bench.call("POST", "/api/v1/playlists/" + idle + "/play", R"({"channel":1})").status == 409);
    CHECK(bench.call("POST", "/api/v1/control", R"({"channel":1,"action":"play"})").status == 409);
    CHECK(bench.call("POST", "/api/v1/channels/2/transport", R"({"command":"play"})").status == 200);
    bench.engine.applyTally(red(1));
    CHECK(channel("playing") == "false");
    bench.engine.applyTally(red(0));
    REQUIRE(bench.download().get("state")->text == "running");

    // Cancelled: the channel holds its last picture, and takes commands again.
    auto const free = [&] {
        for (int i = 0; i < 500 && channel("exporting") == "true"; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return channel("exporting") == "false";
    };
    CHECK(bench.call("DELETE", "/api/v1/downloads/" + id).status == 200);
    REQUIRE(free());
    CHECK(channel("playing") == "false");
    CHECK(channel("shot") == "ended");
    auto const after = bench.engine.render(1, 9002 * kPeriod);
    unpackV210(after.v210.data(), 0, picture);
    CHECK(std::abs(picture.y[0] - 208) <= 8);
    CHECK(bench.call("POST", "/api/v1/channels/1/transport", R"({"command":"play"})").status == 200);

    // Ready, with an idle playlist: it plays.
    REQUIRE(bench.call("POST", "/api/v1/channels/1/idle-playlist", R"({"playlist":")" + idle + "\"}").status == 200);
    REQUIRE(bench.call("POST", "/api/v1/clips/" + clip + "/download", R"({"kind":"finished","channel":1})").status == 202);
    REQUIRE(bench.finished() == "ready");
    CHECK(channel("exporting") == "false");
    CHECK(channel("idle") == "true");
    CHECK(channel("playing") == "true");

    // Failed (its folder is gone): free again too.
    auto const folder = bench.engine.downloadDirectory();
    std::filesystem::rename(folder, folder + ".away");
    std::ofstream(folder) << "no folder";
    CHECK(bench.call("POST", "/api/v1/clips/" + clip + "/download", R"({"kind":"finished","channel":1})").status == 202);
    CHECK(bench.finished() == "failed");
    CHECK(channel("exporting") == "false");
    CHECK(channel("playing") == "true");
}

TEST_CASE("channel 1 is not stopped for a finished clip while another channel is locked to it")
{
    Bench bench("finished-lock", {{"REPLAY_CHANNELS", "2"}, {"CH2_LOCK", "true"}});
    bench.record(20);
    auto const clip = bench.clip("a", 0, 9);
    CHECK(bench.call("POST", "/api/v1/clips/" + clip + "/download", R"({"kind":"finished","channel":1})").status == 409);
    CHECK(bench.call("POST", "/api/v1/clips/" + clip + "/download", R"({"kind":"finished","channel":2})").status == 202);
    CHECK(bench.finished() == "ready");
}

namespace
{
// Makes the finished playlist with channel 1 and checks it against what channel 2 plays: every picture (its first two
// lines, one of each field) and the sound of every grain. A file that starts on IN is one grain ahead of Play.
MxfFile checkAgainstChannel(Bench& bench, std::string const& list)
{
    auto const& house = bench.engine.config().format;
    std::ostringstream log;
    auto* const cerr = std::cerr.rdbuf(log.rdbuf());
    auto const status = bench.call("POST", "/api/v1/playlists/" + list + "/download", R"({"kind":"finished","channel":1})").status;
    auto const state = bench.finished();
    std::cerr.rdbuf(cerr);
    REQUIRE(status == 202);
    REQUIRE_MESSAGE(state == "ready", bench.download().get("error")->text);
    CHECK(bench.download().get("progress")->text == "1");
    auto file = readMxf(bench.call("GET", "/api/v1/downloads/" + bench.download().get("id")->text).file);
    // The length it was started with, for the progress and the room on the disk.
    std::string const key = "\"frames\":\"";
    auto const at = log.str().find(key);
    REQUIRE(at != std::string::npos);
    CHECK(std::abs(std::stoi(log.str().substr(at + key.size())) - static_cast<int>(file.luma.size())) <= 1);
    bench.engine.playPlaylist(2, list, true);
    Frame10 picture;
    picture.allocate(house.width, house.height);
    std::size_t sample = static_cast<std::size_t>(audioSamplesForFrame(0, house.rateNum, house.rateDen));
    for (std::size_t i = 1; i < file.luma.size(); ++i)
    {
        CAPTURE(i);
        auto const grain = bench.engine.render(2, indexToTimestamp(house.rateNum, house.rateDen, 90000 + i));
        unpackV210(grain.v210.data(), 0, picture);
        CHECK(std::abs(file.luma[i].first - picture.y[40]) <= 8);
        CHECK(std::abs(file.luma[i].second - picture.y[static_cast<std::size_t>(house.width) + 40]) <= 8);
        auto const channels = file.audio.size();
        auto const samples = grain.audio.size() / channels;
        // The first two grains fade in from silence, one grain apart.
        for (std::size_t channel = 0; i > 3 && i + 1 < file.luma.size() && channel < channels; ++channel)
        {
            CHECK(std::abs(file.audio[channel][sample + samples / 2] / 8388607.0 - grain.audio[samples / 2 * channels + channel]) < 1e-5);
        }
        sample += samples;
    }
    return file;
}
} // namespace

TEST_CASE("a finished clip at 1080i25 keeps both fields, top field first")
{
    for (char const* codec : {"avc-intra-100", "xdcam-hd422"})
    {
        CAPTURE(codec);
        Bench bench("finished-interlaced",
            {{"REPLAY_FORMAT", "1080i25"}, {"REPLAY_CHANNELS", "2"}, {"REPLAY_DOWNLOAD_CODEC", codec}, {"CH1_MOTION", "blend"}, {"CH2_MOTION", "blend"}});
        constexpr std::uint64_t kFrame = 40000000ull;
        for (int i = 0; i < 30; ++i)
        {
            // The bottom field (the odd lines) is 300 brighter.
            auto woven = flat(1920, 1080, 200 + 8 * i);
            for (std::size_t line = 1; line < 1080; line += 2)
            {
                std::fill_n(woven.y.begin() + static_cast<std::ptrdiff_t>(line * 1920), 1920, static_cast<std::uint16_t>(500 + 8 * i));
            }
            auto const tai = kBase + static_cast<std::uint64_t>(i) * kFrame;
            bench.engine.ingestAudio(1, tai, std::vector<float>(1920 * 3, 0.1F + static_cast<float>(i) * 0.002F), 3);
            bench.engine.ingestVideo(1, 1, tai, std::move(woven));
        }
        // 2 house frames of the bench's 50p are one frame here.
        auto const a = bench.clip("a", 2 * 2, 2 * 10);
        auto const b = bench.clip("b", 2 * 15, 2 * 21);
        auto const list = idOf(bench.call("POST", "/api/v1/playlists", R"({"name":"x","entries":[{"clip_id":")" + a + R"("},{"clip_id":")" + b +
                                                                          R"(","speed":0.5,"transition":"mix","transition_frames":4}]})"));
        auto const file = checkAgainstChannel(bench, list);
        CHECK(file.interlaced);
        CHECK(file.topFirst);
        CHECK(av_cmp_q(file.rate, AVRational{25, 1}) == 0);
        // 8 steps and 12 at 50 %, less the 4 the mix overlaps, and the last OUT.
        CHECK(file.luma.size() == 17);
        CHECK(std::abs(file.luma.front().first - 216) <= 8);
        CHECK(std::abs(file.luma.front().second - 516) <= 8);
        CHECK(std::abs(file.luma.back().first - 368) <= 8);
        CHECK(std::abs(file.luma.back().second - 668) <= 8);
    }
}

TEST_CASE("a finished clip of a high-frame-rate camera shows its real frames in slow motion")
{
    Bench bench("finished-hfr", {{"REPLAY_CHANNELS", "2"}, {"CAM1_PHASES", "3"}, {"CH1_MOTION", "blend"}, {"CH2_MOTION", "blend"}});
    for (int i = 0; i < 40; ++i)
    {
        auto const tai = kBase + static_cast<std::uint64_t>(i) * kPeriod;
        bench.engine.ingestAudio(1, tai, std::vector<float>(960 * 3, 0.1F + static_cast<float>(i) * 0.002F), 3);
        for (int phase = 0; phase < 3; ++phase)
        {
            bench.engine.ingestVideo(1, phase + 1, tai, flat(256, 128, 100 + 6 * (3 * i + phase)));
        }
    }
    auto const a = bench.clip("a", 4, 14);
    auto const b = bench.clip("b", 20, 30);
    // 33.3 %: every output grain is one frame of the camera.
    auto const third = idOf(bench.call("POST", "/api/v1/playlists", R"({"name":"x","entries":[{"clip_id":")" + a + R"(","speed":0.3333333333}]})"));
    auto const real = checkAgainstChannel(bench, third);
    CHECK(real.luma.size() >= 31);
    CHECK(real.luma.size() <= 32);
    for (std::size_t i = 0; i < 31; ++i)
    {
        CAPTURE(i);
        CHECK(std::abs(real.luma[i].first - static_cast<int>(172 + 6 * i)) <= 5);
    }
    // 100 %, then 50 % and 20 % (between two of its frames), with a mix.
    auto const list = idOf(bench.call("POST", "/api/v1/playlists",
        R"({"name":"y","entries":[{"clip_id":")" + a + R"("},{"clip_id":")" + b + R"(","speed":0.5,"transition":"mix","transition_frames":6},{"clip_id":")" + a +
            R"(","speed":0.2}]})"));
    CHECK(checkAgainstChannel(bench, list).luma.size() > 60);
}

TEST_CASE("a download that is removed while it is started is not made, and the channel is free")
{
    Bench bench("download-race", {{"REPLAY_FORMAT", "1920x1080p50"}, {"REPLAY_DOWNLOAD_CODEC", "avc-intra-100"}});
    for (int i = 0; i < 2; ++i)
    {
        bench.engine.ingestVideo(1, 1, kBase + static_cast<std::uint64_t>(i * 1500) * kPeriod, flat(1920, 1080, 300));
    }
    auto const clip = bench.clip("30 s", 0, 1500);
    auto const start = [&] {
        int status = 0;
        std::string error;
        return bench.engine.startDownload(false, clip, DownloadKind::Finished, 1, status, error);
    };
    auto running = start();
    for (int round = 0; round < 5; ++round)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(bench.engine.removeDownload(running));
        // The next start waits for the one before to end. Meanwhile a browser reads the new id from the status and
        // removes it, before the answer to the POST is there.
        std::thread remover([&] {
            for (bool removed = false; !removed;)
            {
                Json status;
                (void)parseJson(bench.engine.statusJson(), status);
                removed = bench.engine.removeDownload(status.get("download")->get("id")->text);
            }
        });
        CHECK_FALSE(start().empty());
        remover.join();
        for (int i = 0; i < 100 && bench.engine.exporting(1); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_FALSE(bench.engine.exporting(1));
        running = start();
    }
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
    CHECK(bench.call("PUT", "/api/v1/setups", R"({"kind":"mxl-replay-setup","keys":{"live":"x"}})", "name=Sport%20%C3%A4").status == 200);
    CHECK(bench.call("PUT", "/api/v1/setups", R"({"kind":"mxl-replay-setup","keys":{"live":"y"}})", "name=Sport%20%C3%A4").status == 200);
    CHECK(bench.call("PUT", "/api/v1/setups", R"({"kind":"mxl-replay-setup"})", "name=b").status == 200);
    CHECK(bench.call("GET", "/api/v1/setups").body == "[\"b\",\"Sport ä\"]");
    CHECK(bench.call("GET", "/api/v1/setups", {}, "name=Sport%20%C3%A4").body == R"({"kind":"mxl-replay-setup","keys":{"live":"y"}})");
    CHECK(bench.call("PUT", "/api/v1/setups", "[]", "name=c").status == 400);
    CHECK(bench.call("PUT", "/api/v1/setups", R"({"kind":"mxl-replay-setup"})").status == 400);
    for (std::string const other : {"{}", R"({"kind":"playlist"})", R"({"kind":1})"})
    {
        CHECK(bench.call("PUT", "/api/v1/setups", other, "name=c").status == 400);
    }
    CHECK(bench.call("PUT", "/api/v1/setups", "{\"kind\":\"mxl-replay-setup\",\"a\":\"" + std::string(70000, 'x') + "\"}", "name=c").status == 400);
    CHECK(bench.call("DELETE", "/api/v1/setups", {}, "name=b").status == 200);
    CHECK(bench.call("DELETE", "/api/v1/setups", {}, "name=b").status == 404);
    CHECK(bench.call("GET", "/api/v1/setups", {}, "name=b").status == 404);
}
