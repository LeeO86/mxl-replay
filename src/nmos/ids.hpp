#pragma once

#include "media/tracks.hpp"

#include <compare>
#include <string>
#include <vector>

namespace replay
{
// The senders of a channel. Data is the ANC flow.
enum class SenderKind
{
    Video,
    Audio,
    Data
};
// One sender of a channel: an audio sender has the number of its track (Config::audioTracks).
struct SenderKey
{
    SenderKind kind = SenderKind::Video;
    int track = 0;
    SenderKey() = default;
    SenderKey(SenderKind senderKind, int senderTrack = 0)
        : kind(senderKind)
        , track(senderTrack)
    {
    }
    auto operator<=>(SenderKey const&) const = default;
};
// Video, the audio tracks, data.
[[nodiscard]] std::vector<SenderKey> senderKeys(std::vector<AudioTrack> const& tracks);
// "video", "audio" (the track with the key "audio"), "audio-<key>", "data"
[[nodiscard]] std::string senderName(SenderKey sender, std::vector<AudioTrack> const& tracks);

struct NmosIds
{
    std::string seed;
    std::string node;
    std::string device;
    std::string domain;
    [[nodiscard]] std::string videoReceiver(int camera, int phase) const;
    [[nodiscard]] std::string audioReceiver(int camera, AudioTrack const& track) const;
    [[nodiscard]] std::string videoSource(int channel) const;
    [[nodiscard]] std::string videoSender(int channel) const;
    [[nodiscard]] std::string videoFlow(int channel, std::string const& formatToken) const;
    [[nodiscard]] std::string sender(int channel, SenderKey sender, std::vector<AudioTrack> const& tracks) const;
    [[nodiscard]] std::string audioSource(int channel, AudioTrack const& track) const;
    [[nodiscard]] std::string audioSender(int channel, AudioTrack const& track) const;
    [[nodiscard]] std::string audioFlow(int channel, AudioTrack const& track) const;
    [[nodiscard]] std::string dataSource(int channel) const;
    [[nodiscard]] std::string dataSender(int channel) const;
    [[nodiscard]] std::string dataFlow(int channel, std::string const& formatToken) const;
};

[[nodiscard]] NmosIds makeNmosIds(std::string const& seed);
} // namespace replay
