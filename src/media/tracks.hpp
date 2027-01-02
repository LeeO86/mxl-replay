#pragma once

#include <string>
#include <vector>

namespace replay
{
struct Json;
// The audio tracks of every camera and every channel (REPLAY_AUDIO_TRACKS, SPECIFICATION.md §5.4, 1.12.0). Each track
// is an MXL flow of its own. Inside the replay the channels of all tracks lie next to each other in one interleaved
// block ("bus"): track t has the bus channels [first, first + channels).
struct AudioTrack
{
    std::string key;    // names the track's NMOS ids: unique, never shown
    std::string label;  // "Cam 1 <label>", "LSM A <label>"
    std::string format; // mono, stereo, 5.1, 5.1.4, 7.1.4, or a number of channels
    int channels = 2;
    int first = 0;
};

constexpr int kMaxBusChannels = 16;
// One stereo track "audio" / "Audio": the ids and labels from before 1.12.0.
[[nodiscard]] std::vector<AudioTrack> defaultAudioTracks();
// A JSON list of {"key", "label", "format"}. Empty text: the default. Throws std::invalid_argument with the reason.
[[nodiscard]] std::vector<AudioTrack> parseAudioTracks(std::string const& text);
// What each of the track's channels is: L, R, C, LFE, Ls, Rs, Lss, Rss, Lrs, Rrs, and the height channels Ltf, Rtf,
// Ltr, Rtr; "1", "2" ... for a number of channels, "M" for mono.
[[nodiscard]] std::vector<std::string> channelNames(AudioTrack const& track);
// "audio_tracks" of the status: what the web page needs to draw meters and to choose tracks.
[[nodiscard]] std::string tracksJson(std::vector<AudioTrack> const& tracks);
[[nodiscard]] int busChannels(std::vector<AudioTrack> const& tracks);
// The first bus channel of the pair that stereo sound (an aux audio item) plays on, and whether it is a pair: the first
// track with two channels or more, else the first track (left and right mixed).
struct StereoPlace
{
    int first = 0;
    bool pair = true;
};
[[nodiscard]] StereoPlace stereoPlace(std::vector<AudioTrack> const& tracks);

// Which of a file's channels plays on each bus channel (-1: none). Empty: in the file's order.
using AudioMap = std::vector<int>;
// The map an uploaded file starts with: its channels in order, one channel on both sides of the stereo place.
[[nodiscard]] AudioMap uploadMap(int fileChannels, std::vector<AudioTrack> const& tracks);
// "0,1,-1": how a clip keeps it. parse: false when it is not a list of whole numbers from -1 to 15.
[[nodiscard]] std::string audioMapText(AudioMap const& map);
[[nodiscard]] bool parseAudioMap(std::string const& text, AudioMap& map);
// A JSON list of such numbers.
[[nodiscard]] bool readAudioMap(Json const& list, AudioMap& map);

// Interleaved samples of `from` channels as `to` channels, by `map` (empty: in order; missing ones are silent).
[[nodiscard]] std::vector<float> mapChannels(std::vector<float> samples, int from, int to, AudioMap const& map = {});

// Track number `track` of the bus as stereo, for listening: mono on both sides; surround mixed down (centre and
// surrounds at -3 dB, height at -6 dB, no LFE); a number of channels: odd ones left, even ones right.
[[nodiscard]] std::vector<float> monitorStereo(std::vector<float> const& bus, std::vector<AudioTrack> const& tracks, int track);

// The peak of each bus channel, falling by about 13 dB a second (a meter's return time). `levels` keeps its state.
void meterPeaks(std::vector<float>& levels, std::vector<float> const& samples, int channels, double seconds);
// "[-12.3,-99.0]": dBFS, at least -99.
[[nodiscard]] std::string levelsJson(std::vector<float> const& levels, int channels, bool fresh = true);
} // namespace replay
