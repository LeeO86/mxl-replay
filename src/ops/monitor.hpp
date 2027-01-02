#pragma once

#include "media/tracks.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace replay
{
// What one channel's audio monitor plays (SPECIFICATION.md §8.6, 1.12.0).
struct MonitorSource
{
    int camera = 0; // 0: the channel's own output
    int track = 0;  // index in Config::audioTracks
};
// The state of one monitor stream, for the status.
struct MonitorStatus
{
    MonitorSource source;
    std::string path;
    std::string state = "connecting"; // "connecting", "publishing" or "error"
    std::string error;
};

// Listening in the browser: one Opus stream (48 kHz stereo) per channel, published to the same MediaMTX as the picture
// mosaic. Each has a thread of its own. Recording and playout only put samples into a short queue and never wait.
class AudioMonitor
{
public:
    // `urls[i]` and `paths[i]`: channel i + 1.
    AudioMonitor(std::vector<AudioTrack> tracks, std::vector<std::string> urls, std::vector<std::string> paths);
    ~AudioMonitor();
    AudioMonitor(AudioMonitor const&) = delete;
    AudioMonitor& operator=(AudioMonitor const&) = delete;
    void start();
    void stop();
    void select(int channel, MonitorSource source);
    // The samples of one frame, all tracks interleaved: of a channel's output, or of a camera.
    void channelAudio(int channel, std::vector<float> const& bus);
    void cameraAudio(int camera, std::vector<float> const& bus);
    [[nodiscard]] std::vector<MonitorStatus> status() const;

private:
    struct Stream;
    std::vector<AudioTrack> tracks_;
    std::vector<std::unique_ptr<Stream>> streams_;
};

// The queue between the house's frames and the encoder's own clock: starts after kStart samples, plays silence when it
// runs empty, and drops the oldest samples above kMost, so the delay stays short.
class MonitorQueue
{
public:
    static constexpr std::size_t kStart = 48 * 40;
    static constexpr std::size_t kMost = 48 * 160;
    void push(std::vector<float> const& stereo);
    // `frames` stereo samples.
    void take(std::size_t frames, std::vector<float>& out);
    void clear();

private:
    std::vector<float> samples_;
    bool running_ = false;
};
} // namespace replay
