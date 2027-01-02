#include "media/tracks.hpp"

#include "util/json.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace replay
{
namespace
{
int formatChannels(std::string const& format)
{
    if (format == "mono")
    {
        return 1;
    }
    if (format == "stereo")
    {
        return 2;
    }
    if (format == "5.1")
    {
        return 6;
    }
    if (format == "5.1.4")
    {
        return 10;
    }
    if (format == "7.1.4")
    {
        return 12;
    }
    if (format.empty() || format.size() > 2 || format.find_first_not_of("0123456789") != std::string::npos)
    {
        return 0;
    }
    return std::atoi(format.c_str());
}
} // namespace

std::vector<AudioTrack> defaultAudioTracks()
{
    return {AudioTrack{"audio", "Audio", "stereo", 2, 0}};
}

std::vector<AudioTrack> parseAudioTracks(std::string const& text)
{
    if (text.empty())
    {
        return defaultAudioTracks();
    }
    Json doc;
    if (!parseJson(text, doc) || doc.kind != Json::Kind::Array || doc.items.empty())
    {
        throw std::invalid_argument("must be a JSON list of tracks, for example [{\"key\":\"main\",\"label\":\"Main\",\"format\":\"5.1.4\"}]");
    }
    std::vector<AudioTrack> tracks;
    int next = 0;
    for (auto const& item : doc.items)
    {
        auto const field = [&](char const* name) {
            auto const* member = item.kind == Json::Kind::Object ? item.get(name) : nullptr;
            return member != nullptr ? jsonText(*member).value_or(std::string{}) : std::string{};
        };
        AudioTrack track;
        track.key = field("key");
        track.label = field("label");
        track.format = field("format");
        track.channels = formatChannels(track.format);
        track.first = next;
        auto const where = "track " + std::to_string(tracks.size() + 1) + ": ";
        if (track.key.empty() || track.key.size() > 32 || track.key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos)
        {
            throw std::invalid_argument(where + "key must have 1 to 32 of a-z, 0-9, - and _");
        }
        // The label is a role of the NMOS group hint, next to Video and Data.
        if (track.label.empty() || track.label.size() > 64 || track.label.find(':') != std::string::npos || track.label == "Video" || track.label == "Data")
        {
            throw std::invalid_argument(where + "label must have 1 to 64 characters without a colon, and not be Video or Data");
        }
        if (track.channels < 1 || track.channels > kMaxBusChannels)
        {
            throw std::invalid_argument(where + "format must be mono, stereo, 5.1, 5.1.4, 7.1.4 or a number of channels from 1 to 16");
        }
        for (auto const& other : tracks)
        {
            if (other.key == track.key || other.label == track.label)
            {
                throw std::invalid_argument(where + "key and label must be unique");
            }
        }
        next += track.channels;
        tracks.push_back(std::move(track));
    }
    if (next > kMaxBusChannels)
    {
        throw std::invalid_argument("all tracks together have " + std::to_string(next) + " channels, at most 16 are possible");
    }
    return tracks;
}

std::vector<std::string> channelNames(AudioTrack const& track)
{
    if (track.format == "mono")
    {
        return {"M"};
    }
    if (track.format == "stereo")
    {
        return {"L", "R"};
    }
    if (track.format == "5.1")
    {
        return {"L", "R", "C", "LFE", "Ls", "Rs"};
    }
    if (track.format == "5.1.4")
    {
        return {"L", "R", "C", "LFE", "Ls", "Rs", "Ltf", "Rtf", "Ltr", "Rtr"};
    }
    if (track.format == "7.1.4")
    {
        return {"L", "R", "C", "LFE", "Lss", "Rss", "Lrs", "Rrs", "Ltf", "Rtf", "Ltr", "Rtr"};
    }
    std::vector<std::string> names;
    for (int i = 1; i <= track.channels; ++i)
    {
        names.push_back(std::to_string(i));
    }
    return names;
}

std::string tracksJson(std::vector<AudioTrack> const& tracks)
{
    std::string out = "[";
    for (auto const& track : tracks)
    {
        out += std::string(out.size() > 1 ? "," : "") + "{\"key\":\"" + jsonEscape(track.key) + "\",\"label\":\"" + jsonEscape(track.label) + "\",\"format\":\"" +
               jsonEscape(track.format) + "\",\"first\":" + std::to_string(track.first) + ",\"channels\":[";
        auto const names = channelNames(track);
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            out += (i > 0 ? ",\"" : "\"") + names[i] + "\"";
        }
        out += "]}";
    }
    return out + "]";
}

int busChannels(std::vector<AudioTrack> const& tracks)
{
    return tracks.empty() ? 2 : tracks.back().first + tracks.back().channels;
}

StereoPlace stereoPlace(std::vector<AudioTrack> const& tracks)
{
    for (auto const& track : tracks)
    {
        if (track.channels >= 2)
        {
            return {track.first, true};
        }
    }
    return {0, tracks.empty()};
}

AudioMap uploadMap(int fileChannels, std::vector<AudioTrack> const& tracks)
{
    AudioMap map(static_cast<std::size_t>(busChannels(tracks)), -1);
    if (fileChannels == 1)
    {
        auto const place = stereoPlace(tracks);
        map[static_cast<std::size_t>(place.first)] = 0;
        if (place.pair)
        {
            map[static_cast<std::size_t>(place.first + 1)] = 0;
        }
        return map;
    }
    for (int i = 0; i < static_cast<int>(map.size()) && i < fileChannels; ++i)
    {
        map[static_cast<std::size_t>(i)] = i;
    }
    return map;
}

std::string audioMapText(AudioMap const& map)
{
    std::string text;
    for (auto const channel : map)
    {
        text += (text.empty() ? "" : ",") + std::to_string(channel);
    }
    return text;
}

bool parseAudioMap(std::string const& text, AudioMap& map)
{
    map.clear();
    std::size_t at = 0;
    while (at < text.size())
    {
        auto const end = std::min(text.find(',', at), text.size());
        auto const part = text.substr(at, end - at);
        if (part != "-1" && (part.empty() || part.size() > 2 || part.find_first_not_of("0123456789") != std::string::npos || std::atoi(part.c_str()) >= kMaxBusChannels))
        {
            map.clear();
            return false;
        }
        map.push_back(std::atoi(part.c_str()));
        at = end + 1;
    }
    return map.size() <= static_cast<std::size_t>(kMaxBusChannels);
}

bool readAudioMap(Json const& list, AudioMap& map)
{
    map.clear();
    for (auto const& item : list.items)
    {
        auto const number = jsonInt(item);
        if (!number || *number < -1 || *number >= kMaxBusChannels)
        {
            map.clear();
            return false;
        }
        map.push_back(static_cast<int>(*number));
    }
    return list.kind == Json::Kind::Array && map.size() <= static_cast<std::size_t>(kMaxBusChannels);
}

std::vector<float> mapChannels(std::vector<float> samples, int from, int to, AudioMap const& map)
{
    if (samples.empty() || from < 1 || to < 1 || (from == to && map.empty()))
    {
        return samples;
    }
    auto const frames = samples.size() / static_cast<std::size_t>(from);
    std::vector<float> out(frames * static_cast<std::size_t>(to), 0.F);
    for (int channel = 0; channel < to; ++channel)
    {
        int const source = map.empty() ? channel : channel < static_cast<int>(map.size()) ? map[static_cast<std::size_t>(channel)] : -1;
        if (source < 0 || source >= from)
        {
            continue;
        }
        for (std::size_t i = 0; i < frames; ++i)
        {
            out[i * static_cast<std::size_t>(to) + static_cast<std::size_t>(channel)] = samples[i * static_cast<std::size_t>(from) + static_cast<std::size_t>(source)];
        }
    }
    return out;
}

std::vector<float> monitorStereo(std::vector<float> const& bus, std::vector<AudioTrack> const& tracks, int track)
{
    auto const channels = static_cast<std::size_t>(busChannels(tracks));
    auto const frames = bus.size() / channels;
    std::vector<float> out(frames * 2, 0.F);
    auto const& chosen = tracks.at(static_cast<std::size_t>(track));
    auto const names = channelNames(chosen);
    for (std::size_t item = 0; item < names.size(); ++item)
    {
        auto const& name = names[item];
        bool const numbered = name.front() >= '0' && name.front() <= '9';
        float const gain = name == "LFE"                                          ? 0.F
                           : name == "M" || name == "L" || name == "R" || numbered ? 1.F
                           : name.find('t') != std::string::npos                   ? 0.5F
                                                                                   : 0.7071F;
        bool const both = name == "M" || name == "C" || names.size() == 1;
        bool const left = both || (numbered ? item % 2 == 0 : name.front() == 'L');
        bool const right = both || !left;
        for (std::size_t i = 0; i < frames; ++i)
        {
            float const sample = bus[i * channels + static_cast<std::size_t>(chosen.first) + item] * gain;
            out[2 * i] += left ? sample : 0.F;
            out[2 * i + 1] += right ? sample : 0.F;
        }
    }
    for (auto& sample : out)
    {
        sample = std::clamp(sample, -1.F, 1.F);
    }
    return out;
}

void meterPeaks(std::vector<float>& levels, std::vector<float> const& samples, int channels, double seconds)
{
    levels.resize(static_cast<std::size_t>(channels), 0.F);
    auto const fall = static_cast<float>(std::pow(10.0, -13.0 * seconds / 20.0));
    for (auto& level : levels)
    {
        level *= fall;
    }
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        auto& level = levels[i % static_cast<std::size_t>(channels)];
        level = std::max(level, std::fabs(samples[i]));
    }
}

std::string levelsJson(std::vector<float> const& levels, int channels, bool fresh)
{
    std::string out = "[";
    for (int i = 0; i < channels; ++i)
    {
        double const level = fresh && i < static_cast<int>(levels.size()) ? static_cast<double>(levels[static_cast<std::size_t>(i)]) : 0.0;
        char text[16];
        std::snprintf(text, sizeof text, "%s%.1f", i > 0 ? "," : "", level > 1.2e-5 ? 20.0 * std::log10(level) : -99.0);
        out += text;
    }
    return out + "]";
}
} // namespace replay
