#pragma once

#include "media/format.hpp"
#include "media/frame.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace replay
{
// The video codec of a downloaded clip or playlist (REPLAY_DOWNLOAD_CODEC, SPECIFICATION.md §7.1, 1.12.0).
enum class DownloadCodec
{
    AvcIntra100, // "avc-intra-100": 10-bit 4:2:2, every frame on its own
    XdcamHd422,  // "xdcam-hd422": MPEG-2 4:2:2, 50 Mbit/s, long GOP; 1080p50 and 1080p59.94 become 1080i
    DnxhrHq      // "dnxhr-hq": 8-bit 4:2:2, every frame on its own, any progressive raster
};
[[nodiscard]] char const* downloadCodecName(DownloadCodec codec);
[[nodiscard]] DownloadCodec parseDownloadCodec(std::string const& text, bool* ok = nullptr);
// Why `codec` cannot hold the house format; empty when it can.
[[nodiscard]] std::string downloadCodecProblem(DownloadCodec codec, VideoFormat const& house);
// About how many bytes a second of the file has, sound included.
[[nodiscard]] double downloadBytesPerSecond(DownloadCodec codec, VideoFormat const& house, int audioChannels);

// An MXF file (OP1a): one video track, and one mono track of 24-bit PCM at 48 kHz for each audio channel. Every
// function throws std::runtime_error when the file cannot be written.
class MxfWriter
{
public:
    // `startNs`: the recording time of the first frame, the file's start timecode.
    MxfWriter(std::string const& path, DownloadCodec codec, VideoFormat const& house, int audioChannels, std::uint64_t startNs);
    ~MxfWriter();
    MxfWriter(MxfWriter const&) = delete;
    MxfWriter& operator=(MxfWriter const&) = delete;

    // The next house frame, in the house raster, and its interleaved samples.
    void add(Frame10 const& picture, std::vector<float> const& audio);
    // Writes what the encoder still holds and the end of the file. Without it the file is not complete.
    void finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace replay
