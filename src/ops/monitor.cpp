#include "ops/monitor.hpp"

#include "util/logging.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}

#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace replay
{
void MonitorQueue::push(std::vector<float> const& stereo)
{
    samples_.insert(samples_.end(), stereo.begin(), stereo.end());
    if (samples_.size() > kMost * 2)
    {
        samples_.erase(samples_.begin(), samples_.end() - static_cast<std::ptrdiff_t>(kStart * 2));
    }
    running_ = running_ || samples_.size() >= kStart * 2;
}

void MonitorQueue::take(std::size_t frames, std::vector<float>& out)
{
    out.assign(frames * 2, 0.F);
    if (!running_)
    {
        return;
    }
    auto const count = std::min(out.size(), samples_.size());
    std::copy_n(samples_.begin(), count, out.begin());
    samples_.erase(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(count));
    running_ = count == out.size();
}

void MonitorQueue::clear()
{
    samples_.clear();
    running_ = false;
}

namespace
{
std::string avError(int code)
{
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof(text));
    return text;
}
constexpr int kOpusFrames = 960; // 20 ms
} // namespace

struct AudioMonitor::Stream
{
    int channel = 0;
    std::string url;
    std::thread thread;
    mutable std::mutex mutex; // the members down to `stopping`
    std::condition_variable wake;
    MonitorQueue queue;
    MonitorStatus status;
    bool stopping = false;

    AVCodecContext* enc = nullptr;
    AVFormatContext* out = nullptr;

    void setState(std::string const& state, std::string const& error)
    {
        std::lock_guard lock{mutex};
        if (state == "error" && status.error != error)
        {
            logWarn("monitor_publish_error", {{"channel", std::to_string(channel)}, {"error", error}});
        }
        status.state = state;
        status.error = error;
    }

    bool open()
    {
        auto const* codec = avcodec_find_encoder_by_name("libopus");
        if (codec == nullptr)
        {
            setState("error", "no Opus encoder in this FFmpeg build");
            return false;
        }
        enc = avcodec_alloc_context3(codec);
        enc->sample_rate = 48000;
        enc->sample_fmt = AV_SAMPLE_FMT_FLT;
        enc->time_base = AVRational{1, 48000};
        enc->bit_rate = 160000;
        av_channel_layout_default(&enc->ch_layout, 2);
        av_opt_set(enc->priv_data, "application", "lowdelay", 0);
        av_opt_set(enc->priv_data, "frame_duration", "20", 0);
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        int rc = avcodec_open2(enc, codec, nullptr);
        if (rc >= 0)
        {
            rc = avformat_alloc_output_context2(&out, nullptr, "rtsp", url.c_str());
        }
        if (rc >= 0)
        {
            AVStream* stream = avformat_new_stream(out, nullptr);
            avcodec_parameters_from_context(stream->codecpar, enc);
            stream->time_base = enc->time_base;
            AVDictionary* options = nullptr;
            av_dict_set(&options, "rtsp_transport", "tcp", 0);
            av_dict_set(&options, "timeout", "2000000", 0); // µs
            rc = avformat_write_header(out, &options);
            av_dict_free(&options);
            if (rc < 0)
            {
                avformat_free_context(out); // not open: no trailer
                out = nullptr;
            }
        }
        if (rc < 0)
        {
            setState("error", avError(rc));
            close();
            return false;
        }
        return true;
    }

    void close()
    {
        if (out != nullptr)
        {
            av_write_trailer(out);
            avformat_free_context(out);
            out = nullptr;
        }
        avcodec_free_context(&enc);
    }

    int send(AVFrame* frame, AVPacket* packet)
    {
        int rc = avcodec_send_frame(enc, frame);
        while (rc >= 0 && (rc = avcodec_receive_packet(enc, packet)) == 0)
        {
            packet->stream_index = 0;
            av_packet_rescale_ts(packet, enc->time_base, out->streams[0]->time_base);
            rc = av_interleaved_write_frame(out, packet);
            av_packet_unref(packet);
        }
        return rc == AVERROR(EAGAIN) ? 0 : rc;
    }

    void loop()
    {
        pthread_setname_np(pthread_self(), "rp-monitor");
        using Clock = std::chrono::steady_clock;
        auto const period = std::chrono::milliseconds(20);
        auto next = Clock::now();
        Clock::time_point retry{};
        std::int64_t pts = 0;
        std::vector<float> samples;
        AVFrame* frame = av_frame_alloc();
        frame->format = AV_SAMPLE_FMT_FLT;
        frame->sample_rate = 48000;
        frame->nb_samples = kOpusFrames;
        av_channel_layout_default(&frame->ch_layout, 2);
        av_frame_get_buffer(frame, 0);
        AVPacket* packet = av_packet_alloc();
        for (;;)
        {
            next += period;
            auto const now = Clock::now();
            if (next + 10 * period < now)
            {
                // Held up (a slow connection): the timestamps jump with the clock.
                auto const skipped = (now - next) / period;
                next += skipped * period;
                pts += skipped * kOpusFrames;
            }
            {
                std::unique_lock lock{mutex};
                if (wake.wait_until(lock, next, [this] { return stopping; }))
                {
                    break;
                }
                queue.take(static_cast<std::size_t>(kOpusFrames), samples);
            }
            pts += kOpusFrames;
            if (out == nullptr)
            {
                if (Clock::now() < retry)
                {
                    continue;
                }
                if (!open())
                {
                    retry = Clock::now() + std::chrono::seconds(2);
                    continue;
                }
            }
            if (av_frame_make_writable(frame) < 0)
            {
                continue;
            }
            std::copy(samples.begin(), samples.end(), reinterpret_cast<float*>(frame->data[0]));
            frame->pts = pts;
            if (int const rc = send(frame, packet); rc < 0)
            {
                setState("error", avError(rc));
                close();
                retry = Clock::now() + std::chrono::seconds(1);
                continue;
            }
            setState("publishing", "");
        }
        close();
        av_packet_free(&packet);
        av_frame_free(&frame);
    }
};

AudioMonitor::AudioMonitor(std::vector<AudioTrack> tracks, std::vector<std::string> urls, std::vector<std::string> paths)
    : tracks_(std::move(tracks))
{
    for (std::size_t i = 0; i < urls.size(); ++i)
    {
        auto stream = std::make_unique<Stream>();
        stream->channel = static_cast<int>(i) + 1;
        stream->url = urls[i];
        stream->status.path = paths.at(i);
        streams_.push_back(std::move(stream));
    }
}

AudioMonitor::~AudioMonitor()
{
    stop();
}

void AudioMonitor::start()
{
    for (auto& stream : streams_)
    {
        stream->thread = std::thread([&stream = *stream] { stream.loop(); });
    }
}

void AudioMonitor::stop()
{
    for (auto& stream : streams_)
    {
        {
            std::lock_guard lock{stream->mutex};
            stream->stopping = true;
        }
        stream->wake.notify_all();
    }
    for (auto& stream : streams_)
    {
        if (stream->thread.joinable())
        {
            stream->thread.join();
        }
    }
}

void AudioMonitor::select(int channel, MonitorSource source)
{
    auto& stream = *streams_.at(static_cast<std::size_t>(channel - 1));
    std::lock_guard lock{stream.mutex};
    stream.status.source = source;
    stream.queue.clear();
}

void AudioMonitor::channelAudio(int channel, std::vector<float> const& bus)
{
    auto& stream = *streams_.at(static_cast<std::size_t>(channel - 1));
    std::lock_guard lock{stream.mutex};
    if (stream.status.source.camera == 0)
    {
        stream.queue.push(monitorStereo(bus, tracks_, stream.status.source.track));
    }
}

void AudioMonitor::cameraAudio(int camera, std::vector<float> const& bus)
{
    for (auto& stream : streams_)
    {
        std::lock_guard lock{stream->mutex};
        if (stream->status.source.camera == camera)
        {
            stream->queue.push(monitorStereo(bus, tracks_, stream->status.source.track));
        }
    }
}

std::vector<MonitorStatus> AudioMonitor::status() const
{
    std::vector<MonitorStatus> all;
    for (auto const& stream : streams_)
    {
        std::lock_guard lock{stream->mutex};
        all.push_back(stream->status);
    }
    return all;
}
} // namespace replay
