#include "media/tracks.hpp"
#include "ops/monitor.hpp"
#include "util/json.hpp"

#include <doctest/doctest.h>

#include <cmath>
#include <stdexcept>

using namespace replay;

TEST_CASE("audio tracks: the default is one stereo track, as before 1.12.0")
{
    auto const tracks = parseAudioTracks("");
    REQUIRE(tracks.size() == 1);
    CHECK(tracks[0].key == "audio");
    CHECK(tracks[0].label == "Audio");
    CHECK(tracks[0].channels == 2);
    CHECK(busChannels(tracks) == 2);
}

TEST_CASE("audio tracks: 5.1.4, stereo and two mono lie next to each other")
{
    auto const tracks = parseAudioTracks(R"([{"key":"main","label":"Main","format":"5.1.4"},{"key":"st","label":"Stereo","format":"stereo"},
        {"key":"m1","label":"Mono 1","format":"mono"},{"key":"m2","label":"Mono 2","format":"1"}])");
    REQUIRE(tracks.size() == 4);
    CHECK(tracks[0].channels == 10);
    CHECK(tracks[1].first == 10);
    CHECK(tracks[2].first == 12);
    CHECK(tracks[3].first == 13);
    CHECK(busChannels(tracks) == 14);
    for (auto const& track : tracks)
    {
        CHECK(static_cast<int>(channelNames(track).size()) == track.channels);
    }
    CHECK(stereoPlace(tracks).first == 0);
    CHECK(stereoPlace(tracks).pair);
}

TEST_CASE("audio tracks: wrong layouts are refused")
{
    for (auto const* text : {"x", "{}", "[]", "[1]", R"([{"key":"a","label":"A"}])", R"([{"key":"A","label":"A","format":"mono"}])",
             R"([{"key":"a","label":"Video","format":"mono"}])", R"([{"key":"a","label":"A:B","format":"mono"}])", R"([{"key":"a","label":"A","format":"17"}])",
             R"([{"key":"a","label":"A","format":"0"}])", R"([{"key":"a","label":"A","format":"mono"},{"key":"a","label":"B","format":"mono"}])",
             R"([{"key":"a","label":"A","format":"mono"},{"key":"b","label":"A","format":"mono"}])",
             R"([{"key":"a","label":"A","format":"5.1.4"},{"key":"b","label":"B","format":"7.1.4"}])"})
    {
        CAPTURE(text);
        CHECK_THROWS_AS((void)parseAudioTracks(text), std::invalid_argument);
    }
}

TEST_CASE("audio tracks: a file's channels are placed by its map")
{
    auto const tracks = parseAudioTracks(R"([{"key":"m","label":"M","format":"mono"},{"key":"s","label":"S","format":"stereo"}])");
    CHECK(uploadMap(1, tracks) == AudioMap{-1, 0, 0}); // one channel: both sides of the stereo track
    CHECK(uploadMap(2, tracks) == AudioMap{0, 1, -1});
    CHECK(uploadMap(6, tracks) == AudioMap{0, 1, 2});

    std::vector<float> const file{1, 2, 3, 4}; // two frames of two channels
    CHECK(mapChannels(file, 2, 3, {-1, 1, 0}) == std::vector<float>{0, 2, 1, 0, 4, 3});
    CHECK(mapChannels(file, 2, 3) == std::vector<float>{1, 2, 0, 3, 4, 0});
    CHECK(mapChannels(file, 2, 1) == std::vector<float>{1, 3});
    CHECK(mapChannels(file, 2, 3, {7, 1}) == std::vector<float>{0, 2, 0, 0, 4, 0}); // not in the file, and not in the map
    CHECK(mapChannels(file, 2, 2) == file);
}

TEST_CASE("audio tracks: a map survives its text and JSON forms")
{
    AudioMap map;
    CHECK(parseAudioMap(audioMapText({0, 15, -1}), map));
    CHECK(map == AudioMap{0, 15, -1});
    CHECK(parseAudioMap("", map));
    CHECK(map.empty());
    for (auto const* text : {"x", "16", "-2", "1,,2", "1,a"})
    {
        CAPTURE(text);
        CHECK_FALSE(parseAudioMap(text, map));
    }
    Json list;
    REQUIRE(parseJson("[1,-1,0]", list));
    CHECK(readAudioMap(list, map));
    CHECK(map == AudioMap{1, -1, 0});
    REQUIRE(parseJson("[16]", list));
    CHECK_FALSE(readAudioMap(list, map));
    REQUIRE(parseJson("3", list));
    CHECK_FALSE(readAudioMap(list, map));
}

TEST_CASE("audio tracks: meters show each channel's peak and fall back")
{
    std::vector<float> levels;
    meterPeaks(levels, {0.5F, 0.F, -1.F, 0.F}, 2, 0.02);
    CHECK(levelsJson(levels, 2) == "[0.0,-99.0]");
    CHECK(levelsJson(levels, 2, false) == "[-99.0,-99.0]");
    for (int i = 0; i < 50; ++i)
    {
        meterPeaks(levels, {}, 2, 0.02);
    }
    CHECK(20 * std::log10(levels[0]) == doctest::Approx(-13).epsilon(0.02));
}

TEST_CASE("audio tracks: a track is mixed to stereo for listening")
{
    auto const tracks = parseAudioTracks(R"([{"key":"m","label":"M","format":"mono"},{"key":"s","label":"S","format":"stereo"},{"key":"n","label":"N","format":"3"},
        {"key":"x","label":"X","format":"5.1"}])");
    std::vector<float> bus{0.1F, 0.2F, 0.3F, 0.1F, 0.2F, 0.4F, 0.1F, 0.2F, 0.1F, 0.9F, 0.F, 0.1F};
    CHECK(monitorStereo(bus, tracks, 0) == std::vector<float>{0.1F, 0.1F});
    CHECK(monitorStereo(bus, tracks, 1) == std::vector<float>{0.2F, 0.3F});
    auto const numbered = monitorStereo(bus, tracks, 2);
    CHECK(numbered[0] == doctest::Approx(0.5));
    CHECK(numbered[1] == doctest::Approx(0.2));
    auto const surround = monitorStereo(bus, tracks, 3); // without the LFE
    CHECK(surround[0] == doctest::Approx(0.1 + 0.07071));
    CHECK(surround[1] == doctest::Approx(0.2 + 0.07071 + 0.07071));
}

TEST_CASE("audio monitor: the queue fills first, plays silence when empty, and never grows long")
{
    MonitorQueue queue;
    std::vector<float> out;
    std::vector<float> const frame(960 * 2, 0.5F); // 20 ms
    queue.push(frame);
    queue.take(960, out);
    CHECK(out.front() == 0.F); // still filling
    queue.push(frame);
    queue.take(960, out);
    CHECK(out.front() == 0.5F);
    queue.take(960, out);
    CHECK(out.back() == 0.5F);
    queue.take(960, out);
    CHECK(out.size() == 1920);
    CHECK(out.front() == 0.F);
    for (int i = 0; i < 100; ++i)
    {
        queue.push(frame);
    }
    int heard = 0;
    for (int i = 0; i < 20; ++i)
    {
        queue.take(960, out);
        heard += out.front() > 0.F ? 1 : 0;
    }
    CHECK(heard <= static_cast<int>(MonitorQueue::kMost / 960));
    CHECK(heard >= 2);
}
