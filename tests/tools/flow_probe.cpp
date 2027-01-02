// Test reader: prints the luma of the newest grains of a v210 flow, or the peak of the newest 100 ms of an audio flow.
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::cerr << "usage: mxl-replay-flow-probe DIR FLOW [COUNT] [X,Y ...]\n"
                     "video: COUNT lines \"index valid luma ...\", one luma per point; audio: the peak of the first channel, or of every channel when COUNT is \"all\"\n";
        return 2;
    }
    auto* instance = mxlCreateInstance(argv[1], nullptr);
    mxlFlowReader reader = nullptr;
    mxlFlowInfo info{};
    if (instance == nullptr || mxlCreateFlowReader(instance, argv[2], nullptr, &reader) != MXL_STATUS_OK || mxlFlowReaderGetInfo(reader, &info) != MXL_STATUS_OK)
    {
        std::cerr << "cannot read the flow\n";
        return 1;
    }
    if (info.config.common.format == MXL_DATA_FORMAT_AUDIO)
    {
        mxlWrappedMultiBufferSlice slices{};
        if (mxlFlowReaderGetSamplesNonBlocking(reader, info.runtime.headIndex, 4800, &slices) != MXL_STATUS_OK)
        {
            std::cerr << "no samples\n";
            return 1;
        }
        bool const all = argc > 3 && std::string(argv[3]) == "all";
        for (std::size_t channel = 0; channel < (all ? slices.count : 1); ++channel)
        {
            float peak = 0;
            for (auto const& fragment : slices.base.fragments)
            {
                auto const* samples = reinterpret_cast<float const*>(static_cast<std::uint8_t const*>(fragment.pointer) + channel * slices.stride);
                for (std::size_t i = 0; i < fragment.size / sizeof(float); ++i)
                {
                    peak = std::max(peak, std::fabs(samples[i]));
                }
            }
            std::cout << (channel > 0 ? " " : "") << peak;
        }
        std::cout << "\n";
        return 0;
    }
    int const count = argc > 3 ? std::stoi(argv[3]) : 1;
    std::vector<std::pair<int, int>> points;
    for (int i = 4; i < argc; ++i)
    {
        char comma = 0;
        std::pair<int, int> point;
        std::istringstream(argv[i]) >> point.first >> comma >> point.second;
        points.push_back(point);
    }
    std::size_t const rowBytes = info.config.discrete.sliceSizes[0];
    for (auto index = info.runtime.headIndex; index < info.runtime.headIndex + static_cast<std::uint64_t>(count); ++index)
    {
        mxlGrainInfo grain{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowReaderGetGrain(reader, index, 1000000000, &grain, &payload) != MXL_STATUS_OK)
        {
            std::cerr << "no grain " << index << "\n";
            return 1;
        }
        std::cout << index << ' ' << ((grain.flags & MXL_GRAIN_FLAG_INVALID) == 0 && grain.validSlices == grain.totalSlices ? 1 : 0);
        for (auto const& [x, y] : points)
        {
            // Six pixels in four words; the word and shift of each luma sample.
            static constexpr int at[6][2] = {{0, 10}, {1, 0}, {1, 20}, {2, 10}, {3, 0}, {3, 20}};
            std::uint32_t word = 0;
            std::memcpy(&word, payload + static_cast<std::size_t>(y) * rowBytes + static_cast<std::size_t>(x / 6 * 16 + at[x % 6][0] * 4), sizeof(word));
            std::cout << ' ' << (word >> at[x % 6][1] & 0x3ff);
        }
        std::cout << std::endl;
    }
    return 0;
}
