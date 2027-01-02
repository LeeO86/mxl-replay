#include "app/engine.hpp"
#include "config/config.hpp"
#include "domain/scan.hpp"
#include "flow/cuda_flow.hpp"
#include "media/mosaic.hpp"
#include "media/timebase.hpp"
#include "mxl/io.hpp"
#include "nmos/node.hpp"
#include "ops/api.hpp"
#include "ops/child.hpp"
#include "ops/httpserver.hpp"
#include "ops/preview.hpp"
#include "ops/publisher.hpp"
#include "tally/tsl.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sys/resource.h>
#include <thread>
#include <vector>

#ifdef REPLAY_HAS_UI
#include "ops/webui_generated.hpp"
#endif

extern char** environ;

namespace
{
std::atomic<bool> gStop{false};
std::atomic<int> gSignal{0};

void onSignal(int signal)
{
    gSignal.store(signal);
    gStop.store(true);
}

// Until the buffer is indexed (minutes for hours of buffer) there is nothing to take down. Without a handler
// the container's first process ignores SIGTERM.
void onStartupSignal(int signal)
{
    std::_Exit(128 + signal);
}

std::map<std::string, std::string> environmentMap()
{
    std::map<std::string, std::string> env;
    for (char** cursor = environ; cursor != nullptr && *cursor != nullptr; ++cursor)
    {
        std::string entry(*cursor);
        auto const eq = entry.find('=');
        if (eq != std::string::npos)
        {
            env.emplace(entry.substr(0, eq), entry.substr(eq + 1));
        }
    }
    return env;
}
} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
        {
            std::cout << "mxl-replay " << REPLAY_VERSION << "\nMXL pin " << REPLAY_MXL_REVISION << "\nUsage: mxl-replay [--config FILE]\n";
            return 0;
        }
    }
    std::signal(SIGTERM, onStartupSignal);
    std::signal(SIGINT, onStartupSignal);
    // Every MXL flow keeps one descriptor per grain (50 for 1 s at 50p): four cameras
    // and four channels (video, audio, ANC each) pass Docker's default soft limit of
    // 1024, and further readers then fail with "Too many open files".
    rlimit files{};
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < files.rlim_max)
    {
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }
    auto env = environmentMap();
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc && env.count("REPLAY_CONFIG_FILE") == 0)
        {
            env["REPLAY_CONFIG_FILE"] = argv[++i];
        }
    }
    replay::setLogFormatJson(true);
    try
    {
        std::map<std::string, std::string> file;
        auto const configPath = env.count("REPLAY_CONFIG_FILE") ? env["REPLAY_CONFIG_FILE"] : std::string{};
        if (!configPath.empty())
        {
            file = replay::readConfigFile(configPath);
        }
        auto const stateDir = replay::stateDirectory(env, file);
        auto loaded = replay::loadStartupConfig(env, file, stateDir + "/config.json");
        replay::setLogLevel(replay::parseLogLevel(loaded.config.logLevel));
        replay::setLogFormatJson(loaded.config.logFormat != "text");
        auto const flat = loaded.flat;
        // Previews (SPECIFICATION.md §8.6): JPEG on request, or one WebRTC mosaic. In own mode the image's
        // MediaMTX runs as a supervised child, started while this process is still small (fork).
        auto const preview = replay::previewPlan(loaded.config);
        replay::ChildProcess mediamtx("mediamtx");
        if (preview.ownMediamtx)
        {
            auto const path = loaded.config.stateDir + "/mediamtx.yml";
            std::filesystem::create_directories(loaded.config.stateDir);
            std::ofstream yml(path, std::ios::binary | std::ios::trunc);
            yml << replay::renderMediamtxConfig(loaded.config);
            if (!yml.flush())
            {
                replay::logError("mediamtx_config_failed", {{"path", path}});
                return 75;
            }
            mediamtx.start({"mediamtx", path});
        }
        replay::Engine engine(std::move(loaded.config), flat, loaded.state);
        // The mosaic and its encoder outlive the reader and playout threads that draw into it.
        std::unique_ptr<replay::PreviewMosaic> mosaic;
        std::unique_ptr<replay::PreviewPublisher> publisher;
        std::unique_ptr<replay::AudioMonitor> monitor;
        if (preview.webrtc)
        {
            auto const& cfg = engine.config();
            mosaic = std::make_unique<replay::PreviewMosaic>(replay::mosaicLayout(cfg), replay::cudaFlowAvailable());
            publisher = std::make_unique<replay::PreviewPublisher>(*mosaic, preview.publishUrl, cfg.format.rateNum, cfg.format.rateDen * replay::mosaicStep(cfg));
            engine.setPreviewMosaic(mosaic.get());
            publisher->start([&engine](double seconds) { engine.metrics().observe("preview_encode_seconds", {}, seconds); });
            std::vector<std::string> urls;
            for (auto const& path : preview.monitorPaths)
            {
                urls.push_back(preview.publishBase + "/" + path);
            }
            monitor = std::make_unique<replay::AudioMonitor>(cfg.audioTracks, urls, preview.monitorPaths);
            engine.setAudioMonitor(monitor.get());
            monitor->start();
            replay::logInfo("preview", {{"mode", "webrtc"}, {"publish", preview.ownMediamtx ? "own" : "shared"}, {"url", preview.publishUrl},
                                           {"canvas", std::to_string(mosaic->layout().width) + "x" + std::to_string(mosaic->layout().height)},
                                           {"composed_on", mosaic->onDevice() ? "gpu" : "cpu"}});
        }
        engine.setPreviewStatus([&publisher, &monitor, &mediamtx] {
            auto status = publisher ? publisher->status() : replay::PreviewStatus{};
            status.monitors = monitor ? monitor->status() : std::vector<replay::MonitorStatus>{};
            status.mediamtxRunning = mediamtx.running();
            status.mediamtxRestarts = mediamtx.restarts();
            return status;
        });
        replay::HttpServer server;
        std::string indexHtml;
#ifdef REPLAY_HAS_UI
        indexHtml = std::string(replay::webui::indexHtml());
#endif
        // HTTP first: /livez answers while the retained segments are indexed (minutes for
        // hours of buffer); /readyz and the API answer 503 until the buffer is open.
        if (engine.config().webEnable)
        {
            // Upload bodies go to a file in the storage directory as they arrive, not into memory (1.8.2).
            replay::HttpBodyFiles uploads;
            uploads.match = [](std::string const& method, std::string const& path) { return method == "POST" && path == "/api/v1/uploads"; };
            uploads.directory = engine.uploadDirectory();
            uploads.maxActive = 1; // one at a time: a second one waits for no 8 GB body
            uploads.admit = [&engine](replay::HttpRequest const&, std::uint64_t length) -> std::optional<replay::HttpResponse> {
                auto const [status, reason] = engine.admitUpload(length);
                if (status == 0)
                {
                    return std::nullopt;
                }
                replay::HttpResponse response;
                response.status = status;
                response.contentType = "application/json";
                response.body = "{\"error\":\"" + replay::jsonEscape(reason) + "\"}";
                return response;
            };
            uploads.started = replay::logUploadStarted;
            uploads.failed = replay::logUploadFailed;
            server.start(
                engine.config().webPort, [&](replay::HttpRequest const& request) { return replay::handleApi(engine, request, indexHtml); }, uploads);
            replay::logInfo("web_listen", {{"port", std::to_string(server.port())}});
        }
        // MXL time is TAI: with a wrong kernel offset every grain index is off. It is reported, and the start goes on.
        auto const taiOffset = replay::taiOffsetSeconds();
        engine.health().timingTrusted = taiOffset == replay::kTaiUtcOffsetS;
        if (!engine.health().timingTrusted)
        {
            replay::logError("timing_untrusted", {{"tai_offset_s", std::to_string(taiOffset)}, {"expected_s", std::to_string(replay::kTaiUtcOffsetS)}});
        }
        engine.openBuffer();
        std::signal(SIGTERM, onSignal);
        std::signal(SIGINT, onSignal);
        // TSL UMD 5.0 tally (SPECIFICATION.md §8.8): a rising red plays a Cued or Paused channel.
        replay::TslListener tsl;
        if (engine.config().tslEnable)
        {
            auto const udp = engine.config().tslUdpPort;
            auto const tcp = engine.config().tslTcpPort;
            if (!tsl.start(udp, tcp, [&engine](replay::TslMessage const& message) { engine.applyTally(message); }))
            {
                throw replay::StartupError(75, "cannot bind the TSL ports " + std::to_string(udp) + "/udp and " + std::to_string(tcp) + "/tcp");
            }
            replay::logInfo("tsl_listening", {{"udp", std::to_string(udp)}, {"tcp", std::to_string(tcp)}});
        }
        replay::NmosNode node(engine.config(), engine);
        node.start();
        replay::MxlBridge bridge(engine);
        bridge.start();
        auto const period = std::chrono::nanoseconds(replay::framePeriodNs(engine.config().format.rateNum, engine.config().format.rateDen));
        // Each channel renders and writes on its own thread. One thread rendering every
        // channel in turn made four channels late while the GPU was far from busy.
        std::vector<std::thread> playout;
        for (int channel = 1; channel <= engine.config().channels; ++channel)
        {
            playout.emplace_back([&engine, &bridge, channel] {
                // The playout's GPU stream is above the flows computed ahead, the recording and the previews.
                replay::gpuPrepareThread(replay::GpuPriority::Playout);
                // One grain per house period on the TAI grid, rendered for the grain's own time.
                // Rendering for the wake-up time put live playout between two source frames
                // (interpolated, or flipping between them) and could write a grain index twice.
                auto const num = engine.config().format.rateNum;
                auto const den = engine.config().format.rateDen;
                replay::Labels const labels{{"channel", std::to_string(channel)}};
                replay::Labels const renderLabels{{"channel", std::to_string(channel)}, {"stage", "render"}};
                replay::Labels const publishLabels{{"channel", std::to_string(channel)}, {"stage", "publish"}};
                engine.metrics().inc("output_resyncs_total", labels, 0);
                replay::PlayoutGrid grid;
                auto const name = "playout " + std::to_string(channel);
                while (!gStop.load())
                {
                    // Start, or more than two grains late: continue at the current grain (a resync).
                    bool resynced = false;
                    auto const index = grid.take(replay::timestampToIndex(num, den, replay::taiNowNs()), resynced);
                    if (resynced)
                    {
                        engine.metrics().inc("output_resyncs_total", labels);
                    }
                    if (auto const count = grid.toLog(replay::taiNowNs()); count != 0)
                    {
                        replay::logWarn("output_resync", {{"channel", std::to_string(channel)}, {"resyncs", std::to_string(count)},
                                                             {"jumped_grains", std::to_string(grid.lastJump)}});
                    }
                    auto const tai = replay::indexToTimestamp(num, den, index);
                    // How long a grain takes to render and to write (1.8.3): over a period on average, the output falls
                    // behind and resyncs.
                    auto const began = std::chrono::steady_clock::now();
                    // The audio goes out as soon as render has it, before the picture (1.8.7).
                    auto rendered = engine.render(channel, tai, [&bridge, channel, tai](std::vector<float> const& audio) {
                        bridge.publishAudio(channel, audio, tai);
                    });
                    auto const renderedAt = std::chrono::steady_clock::now();
                    bridge.publish(channel, rendered, tai);
                    engine.metrics().observe("playout_seconds", renderLabels, std::chrono::duration<double>(renderedAt - began).count());
                    engine.metrics().observe("playout_seconds", publishLabels, std::chrono::duration<double>(std::chrono::steady_clock::now() - renderedAt).count());
                    engine.health().threads.beat(name);
                    auto const wait = static_cast<std::int64_t>(replay::indexToTimestamp(num, den, grid.next)) - static_cast<std::int64_t>(replay::taiNowNs());
                    if (wait > 0)
                    {
                        std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
                    }
                }
            });
        }
        auto next = std::chrono::steady_clock::now();
        // The status goes to the UIs ten times a second; every frame was 50 messages a second
        // per browser for a UI that draws at 10 Hz.
        auto nextPush = next;
        std::uint64_t synthetic = 0;
        while (!gStop.load())
        {
            auto const tai = replay::taiNowNs();
            if (engine.config().synthetic)
            {
                for (auto const& camera : engine.config().cameras)
                {
                    replay::Frame10 frame;
                    frame.allocate(engine.config().format.width, engine.config().format.height);
                    frame.fill(static_cast<std::uint16_t>(64 + (synthetic + static_cast<std::uint64_t>(camera.index) * 40) % 800), 512, 512);
                    engine.ingestVideo(camera.index, 1, tai, std::move(frame));
                }
                ++synthetic;
            }
            if (engine.config().webEnable && std::chrono::steady_clock::now() >= nextPush)
            {
                server.broadcast(engine.statusJson());
                nextPush = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            }
            next += period;
            std::this_thread::sleep_until(next);
        }
        engine.health().threads.stop();
        for (auto& thread : playout)
        {
            thread.join();
        }
        tsl.stop();
        bridge.stop();
        bool const nmosStopped = node.stop();
        if (engine.config().cleanupOnExit)
        {
            std::string error;
            if (!replay::removeOwnDomain(engine.config().outputDomainDir, engine.config().outputDomainId, error))
            {
                replay::logError("mxl_cleanup_refused", {{"dir", engine.config().outputDomainDir}, {"error", error}});
            }
        }
        engine.stopUploads();
        server.stop();
        if (publisher)
        {
            publisher->stop();
            monitor->stop();
        }
        mediamtx.stop();
        if (gSignal.load() == SIGTERM)
        {
            if (!nmosStopped)
            {
                std::_Exit(143);
            }
            return 143;
        }
        return 0;
    }
    catch (replay::ConfigError const& ex)
    {
        replay::logError("config", {{"error", ex.what()}});
        return 78;
    }
    catch (replay::StartupError const& ex)
    {
        replay::logError("startup", {{"error", ex.what()}});
        return ex.code();
    }
    catch (std::exception const& ex)
    {
        replay::logError("fatal", {{"error", ex.what()}});
        return 75;
    }
}
