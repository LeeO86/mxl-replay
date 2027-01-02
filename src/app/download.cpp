// Downloads (SPECIFICATION.md §7.1, 1.12.0): a clip's recording, or the recordings of a playlist's clips one after the
// other, as one MXF file. One at a time, on a thread of its own below the playout's priority.
#include "app/engine.hpp"

#include "media/jpeg.hpp"
#include "media/mxf.hpp"
#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <stdexcept>

namespace replay
{
namespace
{
constexpr auto kKeepDownload = std::chrono::hours(1);
constexpr int kDownloadNice = 10;

std::uint64_t distance(std::uint64_t a, std::uint64_t b)
{
    return a > b ? a - b : b - a;
}
} // namespace

std::string Engine::startDownload(bool playlist, std::string const& id, int& status, std::string& error)
{
    auto const period = static_cast<std::uint64_t>(framePeriodNs(config_.format.rateNum, config_.format.rateDen));
    std::string name;
    std::vector<ClipRef> clips;
    {
        std::lock_guard lock{mutex_};
        auto const add = [&](std::string const& clipId) {
            if (auto const clip = catalog_.clip(clipId); !clip.id.empty() && ringOf(clip.camera) != nullptr)
            {
                clips.push_back(clip);
            }
        };
        if (playlist)
        {
            for (auto const& list : catalog_.playlists())
            {
                if (list.id == id)
                {
                    name = list.name.empty() ? list.id : list.name;
                    for (auto const& entry : list.entries)
                    {
                        add(entry.clipId);
                    }
                }
            }
        }
        else if (auto const clip = catalog_.clip(id); !clip.id.empty())
        {
            name = clip.name.empty() ? clip.id : clip.name;
            add(id);
        }
    }
    if (name.empty())
    {
        status = 404;
        error = playlist ? "unknown playlist" : "unknown clip";
        return {};
    }
    status = 400;
    error = clips.empty() ? "there is no clip to download" : downloadCodecProblem(config_.downloadCodec, config_.format);
    if (!error.empty())
    {
        return {};
    }
    std::uint64_t frames = 0;
    for (auto const& clip : clips)
    {
        frames += (clip.outNs - clip.inNs) / period + 1;
    }
    auto const seconds = static_cast<double>(frames) * static_cast<double>(period) / 1e9;
    error = noRoomFor(static_cast<std::uint64_t>(seconds * downloadBytesPerSecond(config_.downloadCodec, config_.format, busChannels(config_.audioTracks))),
        "download (the file, ");
    if (!error.empty())
    {
        status = 507;
        return {};
    }
    std::string made;
    {
        std::lock_guard lock{downloadMutex_};
        if (download_.state == "running")
        {
            status = 409;
            error = "a download is being made; try again when it is ready";
            return {};
        }
        made = "download-" + std::to_string(++downloadSerial_);
        download_ = Download{};
        download_.id = made;
        download_.name = name;
        download_.state = "running";
    }
    // Kept until the file is made: a deleted clip's frames too.
    for (auto const& clip : clips)
    {
        ringOf(clip.camera)->protect(clip.inNs, clip.outNs);
    }
    // Ends the last one first: its file is removed.
    downloadThread_ = std::jthread([this, made, clips = std::move(clips), frames](std::stop_token const& stop) { runDownload(stop, made, clips, frames); });
    return made;
}

void Engine::runDownload(std::stop_token const& stop, std::string const& id, std::vector<ClipRef> const& clips, std::uint64_t frames)
{
    ::setpriority(PRIO_PROCESS, 0, kDownloadNice); // this thread, and the encoder's threads it starts
    auto const began = std::chrono::steady_clock::now();
    auto const path = downloadPath(id);
    std::string problem;
    std::uint64_t bytes = 0;
    std::error_code ec;
    logInfo("download_started", {{"id", id}, {"clips", std::to_string(clips.size())}, {"frames", std::to_string(frames)},
                                    {"codec", downloadCodecName(config_.downloadCodec)}});
    try
    {
        writeDownload(stop, id, path, clips, frames);
        bytes = std::filesystem::file_size(path);
    }
    catch (std::exception const& ex)
    {
        problem = ex.what();
    }
    for (auto const& clip : clips)
    {
        ringOf(clip.camera)->unprotect(clip.inNs, clip.outNs);
    }
    std::unique_lock lock{downloadMutex_};
    bool const mine = download_.id == id && !stop.stop_requested();
    if (mine)
    {
        download_.state = problem.empty() ? "ready" : "failed";
        download_.error = problem;
        download_.bytes = bytes;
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

void Engine::writeDownload(std::stop_token const& stop, std::string const& id, std::string const& path, std::vector<ClipRef> const& clips, std::uint64_t frames)
{
    auto const& house = config_.format;
    auto const period = static_cast<std::uint64_t>(framePeriodNs(house.rateNum, house.rateDen));
    int const bus = busChannels(config_.audioTracks);
    MxfWriter writer(path, config_.downloadCodec, house, bus, clips.front().inNs);
    std::uint64_t done = 0;
    Frame10 picture;
    Frame10 decoded;
    for (auto const& clip : clips)
    {
        auto const* ring = ringOf(clip.camera);
        if (distance(ring->nearestNs(clip.inNs), clip.inNs) > 1000000000ull)
        {
            throw std::runtime_error("the recording of " + clip.name + " is no longer there");
        }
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
            ++done;
            std::lock_guard lock{downloadMutex_};
            if (download_.id == id)
            {
                download_.progress = static_cast<double>(done) / static_cast<double>(frames);
            }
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
    out << "{\"codec\":\"" << downloadCodecName(config_.downloadCodec) << "\",\"id\":\"" << download_.id << "\",\"name\":\"" << jsonEscape(download_.name)
        << "\",\"state\":\"" << download_.state << "\",\"progress\":" << download_.progress << ",\"bytes\":" << download_.bytes << ",\"error\":\""
        << jsonEscape(download_.error) << "\"}";
    return out.str();
}
} // namespace replay
