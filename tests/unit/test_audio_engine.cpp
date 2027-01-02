// Audio tracks through the whole engine (SPECIFICATION.md §5.4, 1.12.0): recording, playout, jog, uploads, routes.
#include "app/engine.hpp"
#include "config/config.hpp"
#include "media/jpeg.hpp"
#include "ops/api.hpp"
#include "util/json.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

using namespace replay;

namespace
{
constexpr std::uint64_t kPeriod = 20000000ull;
constexpr std::uint64_t kBase = 1000 * kPeriod;
constexpr char const* kLayout = R"([{"key":"m","label":"Mono","format":"mono"},{"key":"audio","label":"Main","format":"stereo"}])";

struct Bench
{
    std::filesystem::path dir;
    LoadedConfig loaded;
    Engine engine;

    explicit Bench(std::string const& name, std::map<std::string, std::string> extra = {}, bool fresh = true)
        : dir(std::filesystem::temp_directory_path() / ("mxl-replay-" + name))
        , loaded(load(dir, std::move(extra), fresh))
        , engine(loaded.config, loaded.flat)
    {
        engine.openBuffer();
    }
    static LoadedConfig load(std::filesystem::path const& dir, std::map<std::string, std::string> extra, bool fresh)
    {
        if (fresh)
        {
            std::filesystem::remove_all(dir);
        }
        std::map<std::string, std::string> env{{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_INPUTS", "1"}, {"REPLAY_CHANNELS", "1"}, {"REPLAY_BUFFER_HOURS", "0.01"},
            {"REPLAY_STORAGE_DIR", (dir / "media").string()}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_MIN_MBPS", "0"}, {"CH1_MOTION", "repeat"},
            {"NMOS_HOST_ADDRESS", "192.0.2.10"}, {"HOST_ID", "ci"}};
        for (auto const& [key, value] : extra)
        {
            env[key] = value;
        }
        return loadConfig(env, {});
    }
    // Frame i: channel c holds (c + 1) / 10 + i / 1000.
    void record(int frames, int channels, int from = 0)
    {
        for (int i = from; i < from + frames; ++i)
        {
            std::vector<float> audio(960 * static_cast<std::size_t>(channels));
            for (std::size_t s = 0; s < audio.size(); ++s)
            {
                audio[s] = static_cast<float>(s % static_cast<std::size_t>(channels) + 1) * 0.1F + static_cast<float>(i) * 0.001F;
            }
            auto const tai = kBase + static_cast<std::uint64_t>(i) * kPeriod;
            engine.ingestAudio(1, tai, std::move(audio), channels);
            Frame10 frame;
            frame.allocate(64, 32);
            frame.fill(300, 512, 512);
            engine.ingestVideo(1, 1, tai, std::move(frame));
        }
    }
    std::vector<float> render(int frame) { return engine.render(1, kBase + static_cast<std::uint64_t>(frame) * kPeriod).audio; }
};

Json parsed(std::string const& text)
{
    Json doc;
    REQUIRE(parseJson(text, doc));
    return doc;
}
} // namespace

TEST_CASE("audio tracks: every channel of every track is recorded and played, and shown on the meters")
{
    Bench bench("tracks", {{"REPLAY_AUDIO_TRACKS", kLayout}});
    bench.record(10, 3);
    auto const delay = bench.engine.config().liveDelayFrames;
    auto const live = bench.render(6 + delay);
    REQUIRE(live.size() == 960 * 3);
    CHECK(live[0] == doctest::Approx(0.106));
    CHECK(live[1] == doctest::Approx(0.206));
    CHECK(live[2] == doctest::Approx(0.306));
    CHECK(live[960 * 3 - 1] == doctest::Approx(0.306));

    auto const status = parsed(bench.engine.statusJson());
    REQUIRE(status.get("audio_tracks") != nullptr);
    CHECK(status.get("audio_tracks")->items.size() == 2);
    auto const& channel = status.get("channels")->items.at(0);
    REQUIRE(channel.get("levels")->items.size() == 3);
    CHECK(jsonDouble(channel.get("levels")->items[2]).value() == doctest::Approx(-10.3).epsilon(0.01));
    CHECK(status.get("cameras")->items.at(0).get("levels")->items.size() == 3);
    CHECK(status.get("cameras")->items.at(0).get("audio_states")->items.size() == 2);
}

TEST_CASE("audio tracks: a stereo recording plays on after the layout has changed")
{
    {
        Bench before("relayout");
        before.record(10, 2);
    }
    Bench after("relayout", {{"REPLAY_AUDIO_TRACKS", kLayout}}, false);
    after.engine.setPosition(1, kBase + 5 * kPeriod);
    auto const pcm = after.render(20); // the sound of the jog
    REQUIRE(pcm.size() == 960 * 3);
    CHECK(pcm[960 * 3 - 3] == doctest::Approx(0.105));
    CHECK(pcm[960 * 3 - 2] == doctest::Approx(0.205));
    CHECK(pcm[960 * 3 - 1] == doctest::Approx(0.F));
}

TEST_CASE("jog: each step of a standing channel plays the sound there, then it fades out")
{
    Bench bench("jog");
    bench.record(40, 2);
    bench.engine.setPosition(1, kBase + 10 * kPeriod);
    auto const first = bench.render(50);
    CHECK(first.front() < 0.01F); // no click: 5 ms from silence
    CHECK(first[2 * 480] == doctest::Approx(0.110));
    bench.engine.scrubFrames(1, 7);
    auto const second = bench.render(51);
    CHECK(second.front() == doctest::Approx(0.111).epsilon(0.01)); // what followed the first grain
    CHECK(second[2 * 480] == doctest::Approx(0.117));
    // Standing still: two grains of fade, then silence.
    CHECK(bench.render(52).front() == doctest::Approx(0.118).epsilon(0.01));
    CHECK(bench.render(53).back() == doctest::Approx(0.F));
    CHECK(bench.render(54) == std::vector<float>(960 * 2, 0.F));
    // Backwards too.
    bench.engine.scrubFrames(1, -3);
    CHECK(bench.render(55)[2 * 480] == doctest::Approx(0.114));

    std::string error;
    REQUIRE(bench.engine.setJogAudio(false, error));
    (void)bench.render(56);
    (void)bench.render(57);
    (void)bench.render(58);
    bench.engine.scrubFrames(1, 1);
    CHECK(bench.render(59) == std::vector<float>(960 * 2, 0.F));
}

TEST_CASE("jog: the setting is kept over a restart, unless the environment sets it")
{
    {
        Bench bench("jog-setting");
        std::string error;
        REQUIRE(bench.engine.setJogAudio(false, error));
    }
    auto const dir = std::filesystem::temp_directory_path() / "mxl-replay-jog-setting";
    auto loaded = loadStartupConfig({{"REPLAY_FORMAT", "64x32p50"}, {"REPLAY_STATE_DIR", (dir / "state").string()}, {"REPLAY_STORAGE_DIR", (dir / "media").string()},
                                        {"NMOS_HOST_ADDRESS", "192.0.2.10"}, {"HOST_ID", "ci"}},
        {}, (dir / "state" / "config.json").string());
    CHECK_FALSE(loaded.config.jogAudio);
}

TEST_CASE("audio tracks: an upload keeps its channels, and its map says where they play")
{
    Bench bench("upload-map", {{"REPLAY_AUDIO_TRACKS", kLayout}});
    Frame10 still;
    still.allocate(64, 32);
    still.fill(700, 512, 512);
    auto const jpeg = encodeJpeg422(still, 90);
    std::string error;
    auto const id = bench.engine.upload(jpeg.data(), jpeg.size(), "still", error);
    REQUIRE(error.empty());
    auto const path = "/api/v1/clips/" + id;
    auto patch = [&](std::string const& body) {
        HttpRequest request;
        request.method = "PATCH";
        request.path = path;
        request.body = body;
        return handleApi(bench.engine, request, "");
    };
    CHECK(patch(R"({"audio_map":[2,-1,0]})").status == 200);
    CHECK(bench.engine.clip(id).audioMap == AudioMap{2, -1, 0});
    CHECK(patch(R"({"audio_map":[99]})").status == 400);
    CHECK(patch(R"({"audio_map":"x"})").status == 400);
    CHECK(bench.engine.clip(id).audioMap == AudioMap{2, -1, 0});
}

TEST_CASE("audio tracks: the route of each track is saved under its key")
{
    Route const main{true, "11111111-1111-1111-1111-111111111111", "22222222-2222-2222-2222-222222222222", "s", "running"};
    Route const mono{true, "11111111-1111-1111-1111-111111111111", "33333333-3333-3333-3333-333333333333", "s", "running"};
    {
        Bench bench("track-routes");
        bench.engine.setRoute(1, 1, false, main, true); // the one track "audio"
    }
    {
        Bench bench("track-routes", {{"REPLAY_AUDIO_TRACKS", kLayout}}, false);
        CHECK(bench.engine.route(1, 2, false).flowId == main.flowId); // now the second track
        CHECK(bench.engine.route(1, 1, false).flowId.empty());
        bench.engine.setRoute(1, 1, false, mono, true);
    }
    Bench bench("track-routes", {}, false);
    CHECK(bench.engine.route(1, 1, false).flowId == main.flowId);
}
