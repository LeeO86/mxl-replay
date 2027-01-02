// Test source: writes one v210 video flow (and optionally a float32 audio flow, stereo by default) on the TAI grid.
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace
{
std::atomic<bool> gRun{true};
void onSignal(int)
{
    gRun = false;
}

std::string arg(int argc, char** argv, char const* name, std::string const& fallback)
{
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::string(argv[i]) == name)
        {
            return argv[i + 1];
        }
    }
    return fallback;
}

// One line: luma `left` up to the middle, `right` after it, no colour.
std::vector<std::uint8_t> packLine(int width, std::size_t rowBytes, int left, int right)
{
    std::vector<std::uint8_t> line(rowBytes);
    for (int group = 0; group * 6 < width; ++group)
    {
        auto const y = [&](int i) { return static_cast<std::uint32_t>(group * 6 + i < width / 2 ? left : right); };
        std::uint32_t const words[4] = {512u | y(0) << 10 | 512u << 20, y(1) | 512u << 10 | y(2) << 20, 512u | y(3) << 10 | 512u << 20, y(4) | 512u << 10 | y(5) << 20};
        std::memcpy(line.data() + group * 16, words, sizeof(words));
    }
    return line;
}
} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    auto const domain = arg(argc, argv, "--domain", "");
    auto const flow = arg(argc, argv, "--flow", "");
    auto const audio = arg(argc, argv, "--audio-flow", "");
    if (domain.empty() || flow.empty())
    {
        std::cerr << "usage: mxl-replay-flow-writer --domain DIR --flow UUID [--width W --height H --rate N --den D --y Y --y2 Y --interlace tff|bff\n"
                     "       --counter 1 --audio-flow UUID --audio-rate HZ --audio-percent N --audio-channels N --audio-tone HZ --invalid-every N --valid-grains N]\n"
                     "--y left half, --y2 right half. --counter 1: luma follows the frame number k, 200 + 16 * (k % 20), the bottom field 400 more.\n"
                     "--audio-channels N: channel c (from 1) has c times the level; without it two channels have the same level.\n"
                     "--audio-tone HZ: a sine; without it every sample has the level.\n"
                     "--valid-grains N: only invalid grains after the first N.\n";
        return 2;
    }
    auto const number = [&](char const* name, int fallback) { return std::stoi(arg(argc, argv, name, std::to_string(fallback))); };
    int const width = number("--width", 192);
    int const height = number("--height", 108);
    int const rate = number("--rate", 50);
    int const den = number("--den", 1);
    int const y = number("--y", 512);
    int const y2 = number("--y2", y);
    int const audioRate = number("--audio-rate", 48000);
    float const audioLevel = static_cast<float>(number("--audio-percent", 25)) / 100.0F;
    int const audioChannels = number("--audio-channels", 0);
    int const audioTone = number("--audio-tone", 0);
    int const invalidEvery = number("--invalid-every", 0);
    int const validGrains = number("--valid-grains", -1);
    bool const counter = number("--counter", 0) != 0;
    auto const interlace = arg(argc, argv, "--interlace", "");
    bool const fields = !interlace.empty();
    auto* instance = mxlCreateInstance(domain.c_str(), nullptr);
    auto const def = "{\"id\":\"" + flow + "\",\"format\":\"urn:x-nmos:format:video\",\"label\":\"test\",\"description\":\"test\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"Test:Video\"]},"
                     "\"parents\":[],\"media_type\":\"video/v210\",\"grain_rate\":{\"numerator\":" + std::to_string(rate) + ",\"denominator\":" + std::to_string(den) +
                     "},\"frame_width\":" + std::to_string(width) + ",\"frame_height\":" + std::to_string(height) + ",\"interlace_mode\":\"" +
                     (fields ? "interlaced_" + interlace : "progressive") + "\",\"colorspace\":\"BT709\",\"components\":[]}";
    mxlFlowWriter writer = nullptr;
    mxlFlowConfigInfo config{};
    if (instance == nullptr || mxlCreateFlowWriter(instance, def.c_str(), nullptr, &writer, &config, nullptr) != MXL_STATUS_OK)
    {
        std::cerr << "cannot write the video flow\n";
        return 1;
    }
    mxlFlowWriter audioWriter = nullptr;
    if (!audio.empty())
    {
        auto const audioDef = "{\"id\":\"" + audio + "\",\"format\":\"urn:x-nmos:format:audio\",\"label\":\"test\",\"description\":\"test\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"Test:Audio\"]},"
                              "\"parents\":[],\"media_type\":\"audio/float32\",\"sample_rate\":{\"numerator\":" + std::to_string(audioRate) +
                              ",\"denominator\":1},\"channel_count\":" + std::to_string(audioChannels > 0 ? audioChannels : 2) + ",\"bit_depth\":32}";
        if (mxlCreateFlowWriter(instance, audioDef.c_str(), nullptr, &audioWriter, nullptr, nullptr) != MXL_STATUS_OK)
        {
            std::cerr << "cannot write the audio flow\n";
            return 1;
        }
    }
    mxlRational const grainRate{fields ? rate * 2 : rate, den};
    mxlRational const sampleRate{audioRate, 1};
    std::size_t const rowBytes = config.discrete.sliceSizes[0];
    std::uint64_t written = 0;
    std::uint64_t samplesTo = 0;
    for (auto index = mxlGetCurrentIndex(&grainRate); gRun.load(); ++index)
    {
        index = std::max(index, mxlGetCurrentIndex(&grainRate));
        mxlSleepUntil(mxlIndexToTimestamp(&grainRate, index));
        mxlGrainInfo grain{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowWriterOpenGrain(writer, index, &grain, &payload) == MXL_STATUS_OK)
        {
            ++written;
            bool const invalid = (invalidEvery > 0 && written % static_cast<std::uint64_t>(invalidEvery) == 0) ||
                                 (validGrains >= 0 && written > static_cast<std::uint64_t>(validGrains));
            auto const frame = fields ? index / 2 : index;
            bool const bottom = fields && (index % 2 == 0) == (interlace == "bff");
            int const level = 200 + 16 * static_cast<int>(frame % 20) + (bottom ? 400 : 0);
            auto const line = packLine(width, rowBytes, counter ? level : y, counter ? level : y2);
            for (std::size_t at = 0; !invalid && at + rowBytes <= grain.grainSize; at += rowBytes)
            {
                std::memcpy(payload + at, line.data(), rowBytes);
            }
            grain.validSlices = invalid ? 0 : grain.totalSlices;
            grain.flags = invalid ? MXL_GRAIN_FLAG_INVALID : 0;
            mxlFlowWriterCommitGrain(writer, &grain);
        }
        if (audioWriter != nullptr)
        {
            auto const end = mxlTimestampToIndex(&sampleRate, mxlIndexToTimestamp(&grainRate, index + 1));
            auto const first = std::max(samplesTo, mxlTimestampToIndex(&sampleRate, mxlIndexToTimestamp(&grainRate, index)));
            mxlMutableWrappedMultiBufferSlice slice{};
            if (end > first && mxlFlowWriterOpenSamples(audioWriter, end, end - first, &slice) == MXL_STATUS_OK)
            {
                for (std::size_t channel = 0; channel < slice.count; ++channel)
                {
                    float const level = audioChannels > 0 ? audioLevel * static_cast<float>(channel + 1) : audioLevel;
                    auto sample = first;
                    for (auto const& fragment : slice.base.fragments)
                    {
                        auto* out = reinterpret_cast<float*>(static_cast<std::uint8_t*>(fragment.pointer) + channel * slice.stride);
                        for (std::size_t i = 0; i < fragment.size / sizeof(float); ++i, ++sample)
                        {
                            auto const turn = static_cast<double>(sample * static_cast<std::uint64_t>(audioTone) % static_cast<std::uint64_t>(audioRate)) / audioRate;
                            out[i] = audioTone > 0 ? level * static_cast<float>(std::sin(2 * 3.14159265358979 * turn)) : level;
                        }
                    }
                }
                mxlFlowWriterCommitSamples(audioWriter);
                samplesTo = end;
            }
        }
    }
    mxlReleaseFlowWriter(instance, writer);
    if (audioWriter != nullptr)
    {
        mxlReleaseFlowWriter(instance, audioWriter);
    }
    mxlDestroyInstance(instance);
    return 0;
}
