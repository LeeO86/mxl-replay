#include "nmos/ids.hpp"

#include "util/uuid.hpp"

namespace replay
{
namespace
{
std::string nameFor(std::string const& seed, std::string const& tail)
{
    return uuidV5(kUuidNamespaceUrl, "mxl-replay/" + seed + "/" + tail);
}
// The track with the key "audio" has the ids from before 1.12.0.
std::string trackPath(AudioTrack const& track)
{
    return track.key == "audio" ? "/audio" : "/audio/" + track.key;
}
} // namespace

std::string NmosIds::videoReceiver(int camera, int phase) const
{
    return nameFor(seed, "in/" + std::to_string(camera) + "/video/" + std::to_string(phase));
}

std::string NmosIds::audioReceiver(int camera, AudioTrack const& track) const
{
    return nameFor(seed, "in/" + std::to_string(camera) + trackPath(track));
}

std::string NmosIds::videoSource(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/video/source");
}

std::string NmosIds::videoSender(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/video/sender");
}

std::string NmosIds::videoFlow(int channel, std::string const& formatToken) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/video/flow/" + formatToken);
}

std::string NmosIds::audioSource(int channel, AudioTrack const& track) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + trackPath(track) + "/source");
}

std::string NmosIds::audioSender(int channel, AudioTrack const& track) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + trackPath(track) + "/sender");
}

std::string NmosIds::audioFlow(int channel, AudioTrack const& track) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + trackPath(track) + "/flow");
}

std::string NmosIds::dataSource(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/data/source");
}

std::string NmosIds::dataSender(int channel) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/data/sender");
}

std::string NmosIds::dataFlow(int channel, std::string const& formatToken) const
{
    return nameFor(seed, "out/" + std::to_string(channel) + "/data/flow/" + formatToken);
}

NmosIds makeNmosIds(std::string const& seed)
{
    NmosIds ids;
    ids.seed = seed;
    ids.node = nameFor(seed, "node");
    ids.device = nameFor(seed, "device");
    ids.domain = nameFor(seed, "domain");
    return ids;
}

std::vector<SenderKey> senderKeys(std::vector<AudioTrack> const& tracks)
{
    std::vector<SenderKey> keys{SenderKind::Video};
    for (std::size_t i = 0; i < tracks.size(); ++i)
    {
        keys.emplace_back(SenderKind::Audio, static_cast<int>(i));
    }
    keys.emplace_back(SenderKind::Data);
    return keys;
}

std::string senderName(SenderKey sender, std::vector<AudioTrack> const& tracks)
{
    if (sender.kind != SenderKind::Audio)
    {
        return sender.kind == SenderKind::Video ? "video" : "data";
    }
    auto const& key = tracks.at(static_cast<std::size_t>(sender.track)).key;
    return key == "audio" ? key : "audio-" + key;
}

std::string NmosIds::sender(int channel, SenderKey sender, std::vector<AudioTrack> const& tracks) const
{
    return sender.kind == SenderKind::Video   ? videoSender(channel)
           : sender.kind == SenderKind::Audio ? audioSender(channel, tracks.at(static_cast<std::size_t>(sender.track)))
                                              : dataSender(channel);
}
} // namespace replay
