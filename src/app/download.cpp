// Downloads (SPECIFICATION.md §7.1, 1.12.0): a clip's recording, or the recordings of a playlist's clips one after the
// other, as one MXF file; or the finished clip, as a channel would play it. One at a time, on a thread of its own below the
// playout's priority.
#include "app/engine.hpp"

#include "flow/cuda_flow.hpp"
#include "media/jpeg.hpp"
#include "media/mxf.hpp"
#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <sstream>
#include <stdexcept>

namespace replay
{
namespace
{
constexpr auto kKeepDownload = std::chrono::hours(1);
constexpr int kDownloadNice = 10;

char const* downloadKindName(DownloadKind kind)
{
    return kind == DownloadKind::Finished ? "finished" : "original";
}

std::uint64_t distance(std::uint64_t a, std::uint64_t b)
{
    return a > b ? a - b : b - a;
}
} // namespace

std::string Engine::startDownload(bool playlist, std::string const& id, DownloadKind kind, int channel, int& status, std::string& error)
{
    std::lock_guard start{downloadStartMutex_};
    auto const period = framePeriodNs(config_.format.rateNum, config_.format.rateDen);
    bool const finished = kind == DownloadKind::Finished;
    DownloadJob job;
    job.kind = kind;
    job.channel = finished ? channel : 0;
    double frames = 0;
    std::vector<std::int64_t> lengths; // of the finished entries, at their speed
    {
        std::lock_guard lock{mutex_};
        Catalog::Playlist list;
        if (playlist)
        {
            for (auto const& known : catalog_.playlists())
            {
                if (known.id == id)
                {
                    list = known;
                    job.name = list.name.empty() ? list.id : list.name;
                }
            }
        }
        else if (auto const clip = catalog_.clip(id); !clip.id.empty())
        {
            job.name = clip.name.empty() ? clip.id : clip.name;
            list.id = clip.id;
            PlaylistEntry entry;
            entry.clipId = clip.id;
            entry.speed = clip.speed;
            list.entries.push_back(entry);
        }
        // Every entry once and without a stop: an entry that would hold, loop or wait for Play is followed by a cut.
        auto entries = std::move(list.entries);
        list.entries.clear();
        list.loop = false;
        bool runsOn = true;
        for (auto& entry : entries)
        {
            auto const clip = catalog_.clip(entry.clipId);
            if (clip.id.empty() || ringOf(clip.camera) == nullptr)
            {
                continue;
            }
            if (!runsOn)
            {
                entry.transition = Transition::Cut;
                entry.audioFrames = -1;
            }
            runsOn = entry.end == EndAction::Next && entry.autoAdvance;
            entry.end = EndAction::Next;
            entry.autoAdvance = true;
            auto const length = static_cast<double>(clip.outNs - clip.inNs) / static_cast<double>(period);
            frames += std::floor(length) + 1;
            lengths.push_back(static_cast<std::int64_t>(std::ceil(length / std::max(kMinClipSpeed, entry.speed))) * static_cast<std::int64_t>(period));
            job.clips.push_back(clip);
            list.entries.push_back(entry);
        }
        if (finished && !job.clips.empty())
        {
            list.entries.back().end = EndAction::Freeze;
            // Transitions overlap the entries; and the last OUT.
            frames = static_cast<double>(playlistRemainingNs(list.entries, lengths, 0, lengths.front(), static_cast<std::int64_t>(period)) / static_cast<std::int64_t>(period) + 1);
            if (auto const aux = catalog_.clip(list.aux.source); !aux.id.empty() && ringOf(aux.camera) != nullptr)
            {
                job.clips.push_back(aux);
            }
        }
        job.list = std::move(list);
    }
    job.frames = static_cast<std::uint64_t>(frames);
    if (job.name.empty())
    {
        status = 404;
        error = playlist ? "unknown playlist" : "unknown clip";
        return {};
    }
    status = 400;
    error = job.clips.empty() ? "there is no clip to download" : downloadCodecProblem(config_.downloadCodec, config_.format);
    if (finished && (channel < 1 || channel > config_.channels))
    {
        error = "a finished clip needs the channel that stops while it is made";
    }
    if (!error.empty())
    {
        return {};
    }
    auto const seconds = frames * static_cast<double>(period) / 1e9;
    error = noRoomFor(static_cast<std::uint64_t>(seconds * downloadBytesPerSecond(config_.downloadCodec, config_.format, busChannels(config_.audioTracks))),
        "download (the file, ");
    if (!error.empty())
    {
        status = 507;
        return {};
    }
    {
        std::lock_guard lock{downloadMutex_};
        status = 409;
        error = download_.state == "running" ? "a download is being made; try again when it is ready" : std::string{};
        if (!error.empty())
        {
            return {};
        }
        // Taken before the channel stops: two requests never stop one each.
        job.id = "download-" + std::to_string(++downloadSerial_);
        download_ = Download{};
        download_.id = job.id;
        download_.name = job.name;
        download_.state = "running";
        download_.kind = kind;
        download_.channel = job.channel;
    }
    // Ends the last one first: its file is removed, and its channel is free.
    downloadThread_ = std::jthread{};
    if (finished)
    {
        error = beginExport(channel);
        if (!error.empty())
        {
            std::lock_guard lock{downloadMutex_};
            download_ = Download{};
            return {};
        }
    }
    // Kept until the file is made: a deleted clip's frames too.
    for (auto const& clip : job.clips)
    {
        ringOf(clip.camera)->protect(clip.inNs, clip.outNs);
    }
    auto const made = job.id;
    downloadThread_ = std::jthread([this, job = std::move(job)](std::stop_token const& stop) { runDownload(stop, job); });
    return made;
}

bool Engine::exporting(int channel) const
{
    std::lock_guard lock{mutex_};
    return channel >= 1 && channel <= static_cast<int>(channels_.size()) && channels_[static_cast<std::size_t>(channel - 1)].exporting;
}

std::string Engine::beginExport(int channel)
{
    std::lock_guard lock{mutex_};
    auto& runtime = runtimeOf(channel);
    auto const& label = channelConfig(channel).label;
    if (runtime.tslLh == 1 || runtime.tslText == 1)
    {
        return label + " is on air (red tally)";
    }
    for (auto const& other : config_.channelList)
    {
        if (channel == 1 && other.index > 1 && other.lockToFirst)
        {
            return other.label + " is locked to " + label + " and would stop too";
        }
    }
    runtime.exporting = true;
    runtime.scheduler.playing = false;
    runtime.mix.active = false;
    runtime.fadeFramesLeft = 2; // silent: nothing to fade out when it comes back
    // Its workers leave the GPU to the export.
    runtime.ahead->plan({});
    runtime.decodeAhead->plan(nullptr, 0);
    logInfo("export_channel_stopped", {{"channel", std::to_string(channel)}, {"label", label}});
    return {};
}

void Engine::endExport(int channel)
{
    std::lock_guard lock{mutex_};
    runtimeOf(channel).exporting = false;
    stop(channel);
    logInfo("export_channel_free", {{"channel", std::to_string(channel)}, {"label", channelConfig(channel).label}});
}

void Engine::runDownload(std::stop_token const& stop, DownloadJob const& job)
{
    ::setpriority(PRIO_PROCESS, 0, kDownloadNice); // this thread, and the threads it starts
    auto const began = std::chrono::steady_clock::now();
    auto const& id = job.id;
    auto const path = downloadPath(id);
    bool const finished = job.kind == DownloadKind::Finished;
    std::string problem;
    std::uint64_t bytes = 0;
    std::error_code ec;
    logInfo("download_started", {{"id", id}, {"kind", downloadKindName(job.kind)}, {"clips", std::to_string(job.list.entries.size())},
                                    {"frames", std::to_string(job.frames)}, {"codec", downloadCodecName(config_.downloadCodec)}});
    try
    {
        finished ? writeFinished(stop, job) : writeOriginal(stop, job);
        bytes = std::filesystem::file_size(path);
    }
    catch (std::exception const& ex)
    {
        problem = ex.what();
    }
    for (auto const& clip : job.clips)
    {
        ringOf(clip.camera)->unprotect(clip.inNs, clip.outNs);
    }
    if (finished)
    {
        endExport(job.channel);
    }
    std::unique_lock lock{downloadMutex_};
    bool const mine = download_.id == id && !stop.stop_requested();
    if (mine)
    {
        download_.state = problem.empty() ? "ready" : "failed";
        download_.error = problem;
        download_.bytes = bytes;
        download_.progress = problem.empty() ? 1.0 : download_.progress;
    }
    if (mine && problem.empty())
    {
        auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
        logInfo("download_ready", {{"id", id}, {"bytes", std::to_string(bytes)}, {"ms", std::to_string(ms)}});
        // For an hour, or until it is removed or the next one starts.
        downloadWake_.wait_for(lock, stop, kKeepDownload, [] { return false; });
        if (download_.id == id)
        {
            download_ = Download{};
        }
    }
    else if (mine)
    {
        logWarn("download_failed", {{"id", id}, {"error", problem}});
    }
    lock.unlock();
    std::filesystem::remove(path, ec);
}

void Engine::downloadProgress(std::string const& id, double progress)
{
    std::lock_guard lock{downloadMutex_};
    if (download_.id == id)
    {
        download_.progress = progress;
    }
}

// Throws when the recording of a clip is gone from the buffer.
void Engine::checkRecorded(ClipRef const& clip) const
{
    if (distance(ringOf(clip.camera)->nearestNs(clip.inNs), clip.inNs) > 1000000000ull)
    {
        throw std::runtime_error("the recording of " + clip.name + " is no longer there");
    }
}

// What the channel would play, from the first frame of the first entry to the last one's OUT: the same render, on
// a clock of its own that waits for nothing.
void Engine::writeFinished(std::stop_token const& stop, DownloadJob const& job)
{
    gpuPrepareThread(GpuPriority::Flow);
    auto const& house = config_.format;
    for (std::size_t i = 0; i < job.list.entries.size(); ++i)
    {
        checkRecorded(job.clips[i]);
    }
    auto made = std::make_unique<Export>();
    made->runtime = makeRuntime(kExportChannel);
    made->list = job.list;
    for (auto const& clip : job.clips)
    {
        made->clips[clip.id] = clip;
    }
    auto const& first = job.clips.front();
    {
        std::lock_guard lock{mutex_};
        made->config = channelConfig(job.channel);
        made->config.index = kExportChannel;
        made->config.lockToFirst = false;
        made->config.idlePlaylist.clear();
        export_ = std::move(made);
        auto& runtime = export_->runtime;
        runtime.playlistId = job.list.id;
        runtime.playlistIndex = 0;
        cueClip(kExportChannel, first, &job.list.entries.front());
        // The first grain's step lands on IN.
        runtime.scheduler.positionNs -= static_cast<std::int64_t>(std::llround(runtime.scheduler.speed * static_cast<double>(runtime.scheduler.framePeriodNs)));
        runtime.fadeFramesLeft = 2; // from silence: its sound fades in, and a slow start has none to fade out
        runtime.auxRestart = true;
        runtime.scheduler.playing = true;
        runtime.shot.state = ShotState::Playing;
    }
    // Ended whatever happens; its workers stop without the engine lock.
    struct End
    {
        Engine& engine;
        ~End()
        {
            std::unique_ptr<Export> last;
            std::lock_guard lock{engine.mutex_};
            last.swap(engine.export_);
        }
    } const end{*this};
    MxfWriter writer(downloadPath(job.id), config_.downloadCodec, house, busChannels(config_.audioTracks), first.inNs);
    Frame10 picture;
    picture.allocate(house.width, house.height);
    auto const start = timestampToIndex(house.rateNum, house.rateDen, first.inNs);
    bool playing = true;
    for (std::uint64_t done = 0; playing; ++done)
    {
        if (stop.stop_requested())
        {
            throw std::runtime_error("stopped");
        }
        auto const grain = render(kExportChannel, indexToTimestamp(house.rateNum, house.rateDen, start + done));
        unpackV210(grain.v210.data(), 0, picture);
        writer.add(picture, grain.audio);
        {
            std::lock_guard lock{mutex_};
            playing = export_->runtime.scheduler.playing; // it stops on the last OUT
        }
        downloadProgress(job.id, std::min(1.0, static_cast<double>(done + 1) / static_cast<double>(job.frames)));
    }
    writer.finish();
}

void Engine::writeOriginal(std::stop_token const& stop, DownloadJob const& job)
{
    auto const& house = config_.format;
    auto const period = static_cast<std::uint64_t>(framePeriodNs(house.rateNum, house.rateDen));
    int const bus = busChannels(config_.audioTracks);
    MxfWriter writer(downloadPath(job.id), config_.downloadCodec, house, bus, job.clips.front().inNs);
    std::uint64_t done = 0;
    Frame10 picture;
    Frame10 decoded;
    for (auto const& clip : job.clips)
    {
        auto const* ring = ringOf(clip.camera);
        checkRecorded(clip);
        for (auto tai = clip.inNs; tai <= clip.outNs; tai += period)
        {
            if (stop.stop_requested())
            {
                throw std::runtime_error("stopped");
            }
            // As the playout at 100 %: the nearest picture (the last one again when it cannot be read), and the sound
            // stored at the house time; none where nothing was recorded.
            if (auto const stored = ring->findNearest(tai); stored && decodeJpeg422(stored->jpeg.data(), stored->jpeg.size(), decoded))
            {
                if (decoded.width == house.width && decoded.height == house.height)
                {
                    std::swap(picture, decoded);
                }
                else
                {
                    picture.allocate(house.width, house.height);
                    scaleFrame(decoded, picture, ScaleFilter::Bicubic);
                }
            }
            if (picture.empty())
            {
                throw std::runtime_error("the first picture of " + clip.name + " could not be read");
            }
            auto const at = (tai + period / 2) / period * period;
            auto const samples = audioSamplesForFrame(timestampToIndex(house.rateNum, house.rateDen, at), house.rateNum, house.rateDen);
            std::vector<float> audio;
            if (distance(ring->nearestNs(at), at) <= 3 * period)
            {
                int channels = bus;
                audio = ring->findNearestAudio(at, &channels);
                audio = mapChannels(std::move(audio), channels, bus, clip.camera == kLibraryCamera ? clip.audioMap : AudioMap{});
            }
            audio.resize(static_cast<std::size_t>(samples) * static_cast<std::size_t>(bus), 0.f);
            writer.add(picture, audio);
            downloadProgress(job.id, static_cast<double>(++done) / static_cast<double>(job.frames));
        }
    }
    writer.finish();
}

std::string Engine::downloadPath(std::string const& id) const
{
    return downloadDirectory() + "/" + id + ".mxf";
}

std::string Engine::readyDownload(std::string const& id, std::string& name) const
{
    std::lock_guard lock{downloadMutex_};
    if (id.empty() || download_.id != id || download_.state != "ready")
    {
        return {};
    }
    name = download_.name;
    return downloadPath(id);
}

bool Engine::removeDownload(std::string const& id)
{
    std::lock_guard start{downloadStartMutex_};
    std::lock_guard lock{downloadMutex_};
    if (id.empty() || download_.id != id)
    {
        return false;
    }
    download_ = Download{};
    downloadThread_.request_stop(); // it removes the file
    return true;
}

std::string Engine::downloadJson() const
{
    std::lock_guard lock{downloadMutex_};
    std::ostringstream out;
    out << "{\"codec\":\"" << downloadCodecName(config_.downloadCodec) << "\",\"kind\":\"" << downloadKindName(download_.kind) << "\",\"channel\":" << download_.channel << ",\"id\":\"" << download_.id << "\",\"name\":\"" << jsonEscape(download_.name)
        << "\",\"state\":\"" << download_.state << "\",\"progress\":" << download_.progress << ",\"bytes\":" << download_.bytes << ",\"error\":\""
        << jsonEscape(download_.error) << "\"}";
    return out.str();
}
} // namespace replay
