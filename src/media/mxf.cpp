#include "media/mxf.hpp"

#include "media/timebase.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace replay
{
namespace
{
constexpr int kAudioRate = 48000;
// The encoder's threads: a download must leave the processors to the playout.
constexpr int kEncoderThreads = 4;
constexpr double kXdcamBits = 50e6;

// XDCAM HD422 has no 1080p50: two frames of the house become the two fields of one.
bool weaves(DownloadCodec codec, VideoFormat const& house)
{
    return codec == DownloadCodec::XdcamHd422 && !house.interlaced && house.height == 1080 && house.rateNum > 30 * house.rateDen;
}

[[noreturn]] void fail(std::string const& what, int code = 0)
{
    char text[AV_ERROR_MAX_STRING_SIZE] = "";
    if (code < 0)
    {
        av_strerror(code, text, sizeof(text));
    }
    throw std::runtime_error(what + (code < 0 ? std::string(": ") + text : std::string{}));
}
} // namespace

char const* downloadCodecName(DownloadCodec codec)
{
    switch (codec)
    {
    case DownloadCodec::XdcamHd422:
        return "xdcam-hd422";
    case DownloadCodec::DnxhrHq:
        return "dnxhr-hq";
    default:
        return "avc-intra-100";
    }
}

DownloadCodec parseDownloadCodec(std::string const& text, bool* ok)
{
    for (auto const codec : {DownloadCodec::AvcIntra100, DownloadCodec::XdcamHd422, DownloadCodec::DnxhrHq})
    {
        if (text == downloadCodecName(codec))
        {
            if (ok != nullptr)
            {
                *ok = true;
            }
            return codec;
        }
    }
    if (ok != nullptr)
    {
        *ok = false;
    }
    return DownloadCodec::AvcIntra100;
}

std::string downloadCodecProblem(DownloadCodec codec, VideoFormat const& house)
{
    auto const refused = [&](char const* only, char const* other) {
        return std::string(downloadCodecName(codec)) + " takes " + only + ", not " + house.token() + ": set REPLAY_DOWNLOAD_CODEC to " + other;
    };
    bool const hd = (house.width == 1920 && house.height == 1080) || (house.width == 1280 && house.height == 720);
    if (codec != DownloadCodec::DnxhrHq && !hd)
    {
        return refused("1920x1080 and 1280x720", "dnxhr-hq");
    }
    if (codec == DownloadCodec::DnxhrHq && house.interlaced)
    {
        return refused("progressive pictures", "avc-intra-100 or xdcam-hd422");
    }
    return {};
}

double downloadBytesPerSecond(DownloadCodec codec, VideoFormat const& house, int audioChannels)
{
    double const pixels = static_cast<double>(house.width) * house.height * house.rateNum / house.rateDen;
    // Bits for each pixel, measured at 1080p50 (226 and 373 Mbit/s).
    double const video = codec == DownloadCodec::XdcamHd422 ? kXdcamBits : pixels * (codec == DownloadCodec::AvcIntra100 ? 2.2 : 3.6);
    return (video + audioChannels * kAudioRate * 24.0) / 8;
}

struct MxfWriter::Impl
{
    AVFormatContext* file = nullptr;
    AVCodecContext* encoder = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    int channels = 0;
    bool weave = false;
    bool secondField = false; // `frame` has its first field, the next picture is the second
    std::int64_t pictures = 0;
    std::int64_t samples = 0;
    std::vector<std::uint8_t> pcm;

    ~Impl()
    {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&encoder);
        if (file != nullptr)
        {
            avio_closep(&file->pb);
            avformat_free_context(file);
        }
    }

    // `field` -1: every line; 0 and 1: only the even or the odd ones.
    void copy(Frame10 const& picture, int field)
    {
        bool const tenBit = encoder->pix_fmt == AV_PIX_FMT_YUV422P10LE;
        std::vector<std::uint16_t> const* const planes[3] = {&picture.y, &picture.cb, &picture.cr};
        for (int plane = 0; plane < 3; ++plane)
        {
            auto const width = static_cast<std::size_t>(plane == 0 ? picture.width : picture.width / 2);
            for (int line = std::max(0, field); line < picture.height; line += field < 0 ? 1 : 2)
            {
                auto const* in = planes[plane]->data() + static_cast<std::size_t>(line) * width;
                auto* out = frame->data[plane] + static_cast<std::ptrdiff_t>(line) * frame->linesize[plane];
                if (tenBit)
                {
                    std::memcpy(out, in, width * 2);
                }
                else
                {
                    std::transform(in, in + width, out, [](std::uint16_t v) { return static_cast<std::uint8_t>(v >> 2); });
                }
            }
        }
    }

    // Null: the encoder gives what it still holds.
    void encode(AVFrame* picture)
    {
        if (int const code = avcodec_send_frame(encoder, picture); code < 0)
        {
            fail("the picture could not be encoded", code);
        }
        for (;;)
        {
            int const code = avcodec_receive_packet(encoder, packet);
            if (code == AVERROR(EAGAIN) || code == AVERROR_EOF)
            {
                return;
            }
            if (code < 0)
            {
                fail("the picture could not be encoded", code);
            }
            packet->stream_index = 0;
            packet->duration = 1;
            av_packet_rescale_ts(packet, encoder->time_base, file->streams[0]->time_base);
            write();
        }
    }

    void encodeFrame()
    {
        frame->pts = pictures++;
        encode(frame);
    }

    void write()
    {
        if (int const code = av_interleaved_write_frame(file, packet); code < 0)
        {
            fail("the file could not be written", code);
        }
    }
};

MxfWriter::MxfWriter(std::string const& path, DownloadCodec codec, VideoFormat const& house, int audioChannels, std::uint64_t startNs)
    : impl_(std::make_unique<Impl>())
{
    if (auto const problem = downloadCodecProblem(codec, house); !problem.empty())
    {
        fail(problem);
    }
    auto& w = *impl_;
    w.channels = audioChannels;
    w.weave = weaves(codec, house);
    bool const interlaced = house.interlaced || w.weave;
    AVRational const rate{house.rateNum, house.rateDen * (w.weave ? 2 : 1)};
    if (int const code = avformat_alloc_output_context2(&w.file, nullptr, "mxf", path.c_str()); code < 0)
    {
        fail("no MXF writer", code);
    }
    auto const* encoder = codec == DownloadCodec::AvcIntra100 ? avcodec_find_encoder_by_name("libx264")
                                                              : avcodec_find_encoder(codec == DownloadCodec::XdcamHd422 ? AV_CODEC_ID_MPEG2VIDEO : AV_CODEC_ID_DNXHD);
    if (encoder == nullptr)
    {
        fail(std::string("no encoder for ") + downloadCodecName(codec));
    }
    auto* c = w.encoder = avcodec_alloc_context3(encoder);
    c->width = house.width;
    c->height = house.height;
    c->time_base = av_inv_q(rate);
    c->framerate = rate;
    c->pix_fmt = codec == DownloadCodec::AvcIntra100 ? AV_PIX_FMT_YUV422P10LE : AV_PIX_FMT_YUV422P;
    c->sample_aspect_ratio = {1, 1};
    c->color_range = AVCOL_RANGE_MPEG;
    c->color_primaries = AVCOL_PRI_BT709;
    c->color_trc = AVCOL_TRC_BT709;
    c->colorspace = AVCOL_SPC_BT709;
    c->field_order = interlaced ? AV_FIELD_TT : AV_FIELD_PROGRESSIVE;
    c->flags |= interlaced ? AV_CODEC_FLAG_INTERLACED_DCT | AV_CODEC_FLAG_INTERLACED_ME : 0;
    c->thread_count = kEncoderThreads;
    c->log_level_offset = AV_LOG_VERBOSE - AV_LOG_INFO; // its summary of every file is not for our log
    switch (codec)
    {
    case DownloadCodec::AvcIntra100:
        av_opt_set(c->priv_data, "x264-params", interlaced ? "avcintra-class=100:tff=1" : "avcintra-class=100", 0);
        av_opt_set(c->priv_data, "preset", "veryfast", 0); // 4 times as fast as the default, the same size and no worse picture
        break;
    case DownloadCodec::XdcamHd422:
        // Constant 50 Mbit/s with the decoder buffer of the format.
        c->profile = FF_PROFILE_MPEG2_422;
        c->level = 2;
        c->bit_rate = c->rc_min_rate = c->rc_max_rate = static_cast<std::int64_t>(kXdcamBits);
        c->rc_buffer_size = c->rc_initial_buffer_occupancy = 17825792;
        c->gop_size = rate.num > 25 * rate.den ? 15 : 12;
        c->max_b_frames = 2;
        c->intra_dc_precision = 2;
        c->qmin = 1;
        c->qmax = 28; // the most the encoder takes with non_linear_quant
        av_opt_set_int(c->priv_data, "non_linear_quant", 1, 0);
        av_opt_set_int(c->priv_data, "intra_vlc", 1, 0);
        break;
    case DownloadCodec::DnxhrHq:
        av_opt_set(c, "profile", "dnxhr_hq", AV_OPT_SEARCH_CHILDREN);
        break;
    }
    if (int const code = avcodec_open2(c, encoder, nullptr); code < 0)
    {
        fail(std::string(downloadCodecName(codec)) + " does not take " + house.token(), code);
    }
    auto* video = avformat_new_stream(w.file, nullptr);
    avcodec_parameters_from_context(video->codecpar, c);
    video->time_base = c->time_base;
    video->avg_frame_rate = video->r_frame_rate = rate;
    for (int i = 0; i < audioChannels; ++i)
    {
        auto* audio = avformat_new_stream(w.file, nullptr);
        audio->time_base = {1, kAudioRate};
        auto* p = audio->codecpar;
        p->codec_type = AVMEDIA_TYPE_AUDIO;
        p->codec_id = AV_CODEC_ID_PCM_S24LE;
        p->sample_rate = kAudioRate;
        p->bits_per_coded_sample = p->bits_per_raw_sample = 24;
        p->block_align = 3;
        p->bit_rate = kAudioRate * 24;
        av_channel_layout_default(&p->ch_layout, 1);
    }
    av_dict_set(&w.file->metadata, "timecode", formatTimecode(startNs, rate.num, rate.den).c_str(), 0);
    w.packet = av_packet_alloc();
    w.frame = av_frame_alloc();
    w.frame->format = c->pix_fmt;
    w.frame->width = c->width;
    w.frame->height = c->height;
    w.frame->flags |= interlaced ? AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST : 0;
    if (int const code = av_frame_get_buffer(w.frame, 0); code < 0)
    {
        fail("no memory for the picture", code);
    }
    if (int const code = avio_open(&w.file->pb, path.c_str(), AVIO_FLAG_WRITE); code < 0)
    {
        fail("the file could not be created", code);
    }
    if (int const code = avformat_write_header(w.file, nullptr); code < 0)
    {
        fail("the file could not be written", code);
    }
}

MxfWriter::~MxfWriter() = default;

void MxfWriter::add(Frame10 const& picture, std::vector<float> const& audio)
{
    auto& w = *impl_;
    if (picture.width != w.encoder->width || picture.height != w.encoder->height)
    {
        fail("a picture is not in the house format");
    }
    if (!w.secondField)
    {
        // The encoder may still read the last one.
        if (int const code = av_frame_make_writable(w.frame); code < 0)
        {
            fail("no memory for the picture", code);
        }
    }
    w.copy(picture, !w.weave ? -1 : w.secondField ? 1 : 0);
    w.secondField = w.weave && !w.secondField;
    if (!w.secondField)
    {
        w.encodeFrame();
    }
    auto const count = audio.size() / static_cast<std::size_t>(std::max(1, w.channels));
    for (int channel = 0; channel < w.channels && count > 0; ++channel)
    {
        if (int const code = av_new_packet(w.packet, static_cast<int>(count * 3)); code < 0)
        {
            fail("no memory for the sound", code);
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            auto const value = std::lround(std::clamp(audio[i * static_cast<std::size_t>(w.channels) + static_cast<std::size_t>(channel)], -1.f, 1.f) * 8388607.f);
            w.packet->data[i * 3] = static_cast<std::uint8_t>(value);
            w.packet->data[i * 3 + 1] = static_cast<std::uint8_t>(value >> 8);
            w.packet->data[i * 3 + 2] = static_cast<std::uint8_t>(value >> 16);
        }
        w.packet->stream_index = channel + 1;
        w.packet->pts = w.packet->dts = w.samples;
        w.packet->duration = static_cast<std::int64_t>(count);
        w.packet->flags |= AV_PKT_FLAG_KEY;
        av_packet_rescale_ts(w.packet, {1, kAudioRate}, w.file->streams[channel + 1]->time_base);
        w.write();
    }
    w.samples += static_cast<std::int64_t>(count);
}

void MxfWriter::finish()
{
    auto& w = *impl_;
    if (w.secondField)
    {
        // An odd number of frames: the last one is both fields.
        for (int plane = 0; plane < 3; ++plane)
        {
            for (int line = 1; line < w.frame->height; line += 2)
            {
                auto* out = w.frame->data[plane] + static_cast<std::ptrdiff_t>(line) * w.frame->linesize[plane];
                std::memcpy(out, out - w.frame->linesize[plane], static_cast<std::size_t>(w.frame->linesize[plane]));
            }
        }
        w.secondField = false;
        w.encodeFrame();
    }
    w.encode(nullptr);
    if (int const code = av_write_trailer(w.file); code < 0)
    {
        fail("the file could not be written", code);
    }
    if (int const code = avio_closep(&w.file->pb); code < 0)
    {
        fail("the file could not be written", code);
    }
}
} // namespace replay
