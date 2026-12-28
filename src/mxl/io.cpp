#include "mxl/io.hpp"

#include "domain/scan.hpp"
#include "flow/cuda_flow.hpp"
#include "media/timebase.hpp"
#include "media/v210.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <thread>
#include <vector>

#if defined(REPLAY_WITH_MXL)
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>
#endif

namespace replay
{
VideoInputMode videoInputMode(std::string const& flowDef, VideoFormat const& house)
{
    Json def;
    if (!parseJson(flowDef, def))
    {
        return {};
    }
    auto const* mode = def.get("interlace_mode");
    auto const text = mode != nullptr ? jsonText(*mode) : std::nullopt;
    bool const progressive = !text || *text == "progressive";
    if (!progressive && (!house.interlaced || (*text != "interlaced_tff" && *text != "interlaced_bff")))
    {
        return {false, "interlaced"};
    }
    if (!progressive && *text == "interlaced_bff")
    {
        return {false, "interlaced_bff"};
    }
    // The flow's frame rate and raster must be the house's: grains are addressed by the house's frame
    // number and read as pictures of the house's size.
    auto const number = [&def](char const* object, char const* key) -> std::optional<std::int64_t> {
        auto const* parent = object != nullptr ? def.get(object) : &def;
        auto const* value = parent != nullptr ? parent->get(key) : nullptr;
        return value != nullptr ? jsonInt(*value) : std::nullopt;
    };
    auto const n = number("grain_rate", "numerator");
    auto const d = number("grain_rate", "denominator").value_or(1);
    if (n && *n * house.rateDen != d * house.rateNum)
    {
        return {false, progressive ? "rate" : "interlaced_rate"};
    }
    if (!n && !progressive)
    {
        return {false, "interlaced_rate"};
    }
    auto const w = number(nullptr, "frame_width");
    auto const h = number(nullptr, "frame_height");
    if ((w && *w != house.width) || (h && *h != house.height))
    {
        return {false, "raster"};
    }
    return {!progressive, {}};
}

#if defined(REPLAY_WITH_MXL)
namespace
{
// The flow's definition (flow_def.json), empty when it cannot be read.
std::string readFlowDef(mxlInstance instance, std::string const& flowId)
{
    std::size_t size = 0;
    auto const first = mxlGetFlowDef(instance, flowId.c_str(), nullptr, &size);
    if (first != MXL_ERR_INVALID_ARG && first != MXL_STATUS_OK)
    {
        return {};
    }
    std::string buffer(size == 0 ? 8192 : size, '\0');
    size = buffer.size();
    if (mxlGetFlowDef(instance, flowId.c_str(), buffer.data(), &size) != MXL_STATUS_OK)
    {
        return {};
    }
    buffer.resize(std::strlen(buffer.c_str()));
    return buffer;
}

// The file a flow reader opens; 0 when there is none.
ino_t flowInode(std::string const& domainPath, std::string const& flowId)
{
    struct stat info{};
    return ::stat((std::filesystem::path(domainPath) / (flowId + ".mxl-flow") / "data").c_str(), &info) == 0 ? info.st_ino : 0;
}

// The files of a dead flow stay on disk: "the directory exists" does not say that the flow is alive. When a
// source moves between hosts, a mirror and its origin with one domain id can both be here. Returns another
// domain with this id and flow whose newest grain or sample is less than 500 ms old.
std::optional<DomainInfo> findLiveCopy(std::string const& root, std::string const& id, std::string const& flowId, std::string const& current)
{
    for (auto const& domain : scanDomains(root))
    {
        std::error_code ec;
        if (domain.id != id || domain.path == current || !std::filesystem::is_directory(std::filesystem::path(domain.path) / (flowId + ".mxl-flow"), ec))
        {
            continue;
        }
        auto* instance = mxlCreateInstance(domain.path.c_str(), nullptr);
        if (instance == nullptr)
        {
            continue;
        }
        bool live = false;
        mxlFlowReader reader = nullptr;
        if (mxlCreateFlowReader(instance, flowId.c_str(), nullptr, &reader) == MXL_STATUS_OK)
        {
            mxlFlowInfo info{};
            live = mxlFlowReaderGetInfo(reader, &info) == MXL_STATUS_OK && info.runtime.headIndex != MXL_UNDEFINED_INDEX &&
                mxlIndexToTimestamp(&info.config.common.grainRate, info.runtime.headIndex) + 500000000ull > mxlGetTime();
            mxlReleaseFlowReader(instance, reader);
        }
        mxlDestroyInstance(instance);
        if (live)
        {
            return domain;
        }
    }
    return std::nullopt;
}
} // namespace
#endif

struct MxlBridge::Impl
{
#if defined(REPLAY_WITH_MXL)
    mxlInstance instance = nullptr;
    // The flow of one sender. The playout holds `mutex` while it writes a grain, the sender thread only to hand the
    // writer over: making and removing a flow (hundreds of MB) never holds up the channel's other flows.
    struct Output
    {
        int channel = 0;
        SenderKind kind = SenderKind::Video;
        std::string flowId;
        std::string definition;
        std::string options;
        std::mutex mutex;
        mxlFlowWriter writer = nullptr;
        bool failed = false; // the last try to open it (the sender thread, and start())
    };
    std::vector<std::unique_ptr<Output>> outputs; // kSenderKinds per channel, in that order

    [[nodiscard]] Output& output(int channel, SenderKind kind)
    {
        return *outputs[static_cast<std::size_t>(channel - 1) * kSenderKinds.size() + static_cast<std::size_t>(kind)];
    }
    void open(Output& output)
    {
        mxlFlowWriter writer = nullptr;
        bool created = false;
        bool const ok = mxlCreateFlowWriter(instance, output.definition.c_str(), output.options.c_str(), &writer, nullptr, &created) == MXL_STATUS_OK && writer != nullptr;
        if (!ok && !output.failed)
        {
            logError("mxl_output_flow_failed", {{"channel", std::to_string(output.channel)}, {"sender", senderKindName(output.kind)}, {"flow", output.flowId}});
        }
        output.failed = !ok;
        std::lock_guard lock{output.mutex};
        output.writer = ok ? writer : nullptr;
    }
    // The last writer of a flow removes its files.
    void close(Output& output)
    {
        mxlFlowWriter writer = nullptr;
        {
            std::lock_guard lock{output.mutex};
            std::swap(writer, output.writer);
        }
        if (writer != nullptr)
        {
            mxlReleaseFlowWriter(instance, writer);
        }
        output.failed = false;
    }
    struct Reader
    {
        mxlFlowReader handle = nullptr;
        int camera = 0;
        int phase = 0;
        bool video = true;
        std::string flowId;
    };
    std::vector<Reader> readers;
#endif
};

MxlBridge::MxlBridge(Engine& engine)
    : engine_(engine)
    , impl_(new Impl)
{
}

MxlBridge::~MxlBridge()
{
    stop();
    delete impl_;
}

void MxlBridge::start()
{
#if !defined(REPLAY_WITH_MXL)
    logInfo("mxl_disabled", {{"reason", "built without libmxl"}});
    engine_.health().outputFlows = true;
#else
    auto const& cfg = engine_.config();
    auto const domain = ensureOutputDomain(cfg.outputDomainDir, cfg.outputDomainId, cfg.historyDurationNs);
    if (domain.status != DomainStatus::Ready)
    {
        logError("mxl_domain_rejected", {{"dir", cfg.outputDomainDir}, {"error", domain.message}});
        int const code = domain.status == DomainStatus::Failed ? 75 : 78;
        throw StartupError(code, domain.message.empty() ? "output domain was rejected" : domain.message);
    }
    impl_->instance = mxlCreateInstance(cfg.outputDomainDir.c_str(), nullptr);
    if (impl_->instance == nullptr)
    {
        logError("mxl_instance_failed", {{"dir", cfg.outputDomainDir}});
        return;
    }
    auto const& ids = engine_.ids();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    (void)rate;
    for (auto const& channel : cfg.channelList)
    {
        auto add = [&](SenderKind kind, std::string const& flowId, std::string definition, std::string options) {
            auto output = std::make_unique<Impl::Output>();
            output->channel = channel.index;
            output->kind = kind;
            output->flowId = flowId;
            output->definition = std::move(definition);
            output->options = std::move(options);
            // A flow that a killed instance left behind is opened too when its sender is off: closing it removes it.
            std::error_code ec;
            if (engine_.senderEnabled(channel.index, kind) || std::filesystem::exists(std::filesystem::path(cfg.outputDomainDir) / (flowId + ".mxl-flow"), ec))
            {
                impl_->open(*output);
            }
            impl_->outputs.push_back(std::move(output));
        };
        auto videoDef = std::string("{\"id\":\"") + ids.videoFlow(channel.index, cfg.format.token()) +
                        "\",\"format\":\"urn:x-nmos:format:video\",\"label\":\"" + channel.label +
                        "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + channel.label + ":Video\"]},\"media_type\":\"video/v210\",\"grain_rate\":{\"numerator\":" +
                        std::to_string(cfg.format.rateNum) + ",\"denominator\":" + std::to_string(cfg.format.rateDen) + "},\"frame_width\":" +
                        std::to_string(cfg.format.width) + ",\"frame_height\":" + std::to_string(cfg.format.height) +
                        ",\"interlace_mode\":\"" + (cfg.format.interlaced ? "interlaced_tff" : "progressive") + "\",\"colorspace\":\"BT709\",\"components\":[{\"name\":\"Y\",\"width\":" +
                        std::to_string(cfg.format.width) + ",\"height\":" + std::to_string(cfg.format.height) +
                        ",\"bit_depth\":10},{\"name\":\"Cb\",\"width\":" + std::to_string(cfg.format.width / 2) + ",\"height\":" +
                        std::to_string(cfg.format.height) + ",\"bit_depth\":10},{\"name\":\"Cr\",\"width\":" + std::to_string(cfg.format.width / 2) +
                        ",\"height\":" + std::to_string(cfg.format.height) + ",\"bit_depth\":10}]}";
        add(SenderKind::Video, ids.videoFlow(channel.index, cfg.format.token()), std::move(videoDef), "{}");
        auto audioDef = std::string("{\"id\":\"") + ids.audioFlow(channel.index) + "\",\"format\":\"urn:x-nmos:format:audio\",\"label\":\"" + channel.label +
                        "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + channel.label +
                        ":Audio\"]},\"media_type\":\"audio/float32\",\"sample_rate\":{\"numerator\":48000,\"denominator\":1},\"channel_count\":2,\"bit_depth\":32}";
        // One commit per frame: the hint is the smallest one (1601 of 1601 and 1602 samples at 29.97), so no reader waits longer.
        auto const commit = 48000LL * cfg.format.rateDen / cfg.format.rateNum;
        add(SenderKind::Audio, ids.audioFlow(channel.index), std::move(audioDef), "{\"maxCommitBatchSizeHint\":" + std::to_string(commit) + "}");
        // An interlaced video's ANC runs at the field rate (MXL does not double a data flow).
        auto ancDef = std::string("{\"id\":\"") + ids.dataFlow(channel.index, cfg.format.token()) + "\",\"format\":\"urn:x-nmos:format:data\",\"label\":\"" +
                      channel.label + "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + channel.label +
                      ":Data\"]},\"media_type\":\"video/smpte291\",\"grain_rate\":{\"numerator\":" +
                      std::to_string(cfg.format.rateNum * (cfg.format.interlaced ? 2 : 1)) + ",\"denominator\":" + std::to_string(cfg.format.rateDen) + "}}";
        add(SenderKind::Data, ids.dataFlow(channel.index, cfg.format.token()), std::move(ancDef), "{}");
    }
    active_ = true;
    run_ = true;
    applySenders();
    threads_.emplace_back([this] { watchSenders(); });
    for (auto const& camera : cfg.cameras)
    {
        for (int phase = 1; phase <= camera.phases; ++phase)
        {
            threads_.emplace_back([this, index = camera.index, phase] { readInput(index, phase); });
        }
    }
    logInfo("mxl_started", {{"domain", cfg.outputDomainId}});
#endif
}

// Opens the flows of the senders that are on and closes the others. False when one could not be opened.
bool MxlBridge::applySenders()
{
#if defined(REPLAY_WITH_MXL)
    bool ok = true;
    for (auto& output : impl_->outputs)
    {
        bool const enabled = engine_.senderEnabled(output->channel, output->kind);
        if (enabled && output->writer == nullptr)
        {
            impl_->open(*output);
        }
        else if (!enabled)
        {
            impl_->close(*output);
        }
        ok = ok && !output->failed;
    }
    engine_.health().outputFlows = ok;
    return ok;
#else
    return true;
#endif
}

// The sender thread: IS-05 switched a sender, or a flow could not be opened and is tried again every second.
void MxlBridge::watchSenders()
{
    std::uint64_t seen = 0;
    auto nextSave = std::chrono::steady_clock::now();
    while (run_.load())
    {
        bool const open = applySenders();
        if (auto const now = std::chrono::steady_clock::now(); now >= nextSave)
        {
            engine_.saveSenders();
            nextSave = now + std::chrono::seconds(1);
        }
        seen = engine_.waitForSenders(seen, std::chrono::milliseconds(open ? 200 : 1000));
    }
}

void MxlBridge::stop()
{
    run_ = false;
    for (auto& thread : threads_)
    {
        if (thread.joinable())
        {
            thread.join();
        }
    }
    threads_.clear();
#if defined(REPLAY_WITH_MXL)
    if (impl_ != nullptr && impl_->instance != nullptr)
    {
        for (auto& output : impl_->outputs)
        {
            impl_->close(*output);
        }
        impl_->outputs.clear();
        for (auto& reader : impl_->readers)
        {
            if (reader.handle != nullptr)
            {
                mxlReleaseFlowReader(impl_->instance, reader.handle);
            }
        }
        impl_->readers.clear();
        mxlDestroyInstance(impl_->instance);
        impl_->instance = nullptr;
    }
#endif
    active_ = false;
}

void MxlBridge::publish(int channel, RenderedFrame const& frame, std::uint64_t taiNs)
{
#if !defined(REPLAY_WITH_MXL)
    (void)channel;
    (void)frame;
    (void)taiNs;
#else
    if (!active_ || channel < 1 || channel > static_cast<int>(impl_->outputs.size() / kSenderKinds.size()))
    {
        return;
    }
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    auto const index = mxlTimestampToIndex(&rate, taiNs);
    // The two flows are locked one after the other, each only for its own grain.
    auto write = [&](SenderKind kind, auto&& grains) {
        auto& output = impl_->output(channel, kind);
        std::lock_guard lock{output.mutex};
        if (output.writer != nullptr)
        {
            grains(output.writer);
        }
    };
    // Opens grain `grain`, lets `fill(payload, grainSize)` write it, and commits it whole.
    auto writeGrain = [](mxlFlowWriter handle, std::uint64_t grain, auto&& fill) {
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowWriterOpenGrain(handle, grain, &info, &payload) == MXL_STATUS_OK && payload != nullptr)
        {
            fill(payload, static_cast<std::size_t>(info.grainSize));
            info.flags = 0;
            info.validSlices = info.totalSlices;
            mxlFlowWriterCommitGrain(handle, &info);
        }
    };
    auto copy = [](std::vector<std::uint8_t> const& bytes) {
        return [&bytes](std::uint8_t* payload, std::size_t size) { std::memcpy(payload, bytes.data(), std::min(bytes.size(), size)); };
    };
    if (!cfg.format.interlaced)
    {
        if (!frame.v210.empty())
        {
            write(SenderKind::Video, [&](mxlFlowWriter writer) { writeGrain(writer, index, copy(frame.v210)); });
        }
        if (!frame.anc.empty())
        {
            write(SenderKind::Data, [&](mxlFlowWriter writer) { writeGrain(writer, index, copy(frame.anc)); });
        }
    }
    else
    {
        // Interlaced (shared MXL interlaced convention): frame k is written as two fields, grain 2k the
        // first (top) field, grain 2k+1 the second; its ANC likewise at the field rate.
        auto const rowBytes = v210RowBytes(cfg.format.width);
        auto const fieldBytes = rowBytes * static_cast<std::size_t>(cfg.format.height / 2);
        for (std::uint64_t grain = 2 * index; grain <= 2 * index + 1; ++grain)
        {
            if (frame.v210.size() >= 2 * fieldBytes)
            {
                write(SenderKind::Video, [&](mxlFlowWriter writer) {
                    writeGrain(writer, grain, [&](std::uint8_t* payload, std::size_t size) {
                        if (size >= fieldBytes)
                        {
                            extractField(frame.v210.data(), rowBytes, cfg.format.height, fieldParity(grain, false), payload);
                        }
                    });
                });
            }
            auto const& anc = grain % 2 == 0 ? frame.anc : frame.ancSecond;
            if (!anc.empty())
            {
                write(SenderKind::Data, [&](mxlFlowWriter writer) { writeGrain(writer, grain, copy(anc)); });
            }
        }
    }
#endif
}

void MxlBridge::publishAudio(int channel, std::vector<float> const& audio, std::uint64_t taiNs)
{
#if !defined(REPLAY_WITH_MXL)
    (void)channel;
    (void)audio;
    (void)taiNs;
#else
    if (!active_ || channel < 1 || channel > static_cast<int>(impl_->outputs.size() / kSenderKinds.size()))
    {
        return;
    }
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    auto const index = mxlTimestampToIndex(&rate, taiNs);
    auto& output = impl_->output(channel, SenderKind::Audio);
    std::lock_guard lock{output.mutex};
    if (output.writer != nullptr && !audio.empty())
    {
        // The frame's samples [first, end) at 48 kHz, addressed by their end index; each
        // channel has its own ring (`stride` apart), possibly wrapped into two fragments.
        auto const first = audioSamplesUntil(index, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const end = audioSamplesUntil(index + 1, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const count = std::min(static_cast<std::size_t>(end - first), audio.size() / 2);
        mxlMutableWrappedMultiBufferSlice slices{};
        if (count > 0 && mxlFlowWriterOpenSamples(output.writer, first + count, count, &slices) == MXL_STATUS_OK)
        {
            for (std::size_t channel = 0; channel < slices.count && channel < 2; ++channel)
            {
                std::size_t sample = 0;
                for (auto const& fragment : slices.base.fragments)
                {
                    auto* out = reinterpret_cast<float*>(static_cast<std::uint8_t*>(fragment.pointer) + channel * slices.stride);
                    for (std::size_t i = 0; i < fragment.size / sizeof(float) && sample < count; ++i, ++sample)
                    {
                        out[i] = audio[sample * 2 + channel];
                    }
                }
            }
            mxlFlowWriterCommitSamples(output.writer);
        }
    }
#endif
}

void MxlBridge::readInput(int camera, int phase)
{
#if defined(REPLAY_WITH_MXL)
    auto const& cfg = engine_.config();
    mxlRational const rate{cfg.format.rateNum, cfg.format.rateDen};
    auto const rowBytes = v210RowBytes(cfg.format.width);
    // The reader is kept open while its route stays the same. Opening a reader scans
    // every domain and maps every grain of the flow, so doing it per grain recorded
    // about 9 of 50 grains per camera.
    struct Input
    {
        std::string domainId;
        std::string flowId;
        std::string path;           // the domain's directory
        ino_t inode = 0;            // the flow's data file when it was opened
        bool delivered = false;     // something was read from it
        std::uint64_t signalNs = 0; // when it was opened, checked or last read
        mxlInstance instance = nullptr;
        mxlFlowReader reader = nullptr;
        std::uint64_t next = 0;
        // Video only: how long the flow keeps a grain, and whether the reader waits for its writer.
        std::uint64_t historyNs = 0;
        ReaderWait wait;
        // An interlaced flow (VideoInputMode): its fields are woven into `frame`.
        bool interlaced = false;
        std::vector<std::uint8_t> frame;
    };
    Input input;
    auto close = [](Input& open, bool pinned) {
        if (open.reader != nullptr)
        {
            if (pinned)
            {
                // The encoder page-locked this reader's grains; unlock before they are unmapped.
                gpuReleaseHostMemory();
            }
            mxlReleaseFlowReader(open.instance, open.reader);
        }
        if (open.instance != nullptr)
        {
            mxlDestroyInstance(open.instance);
        }
        open = Input{};
    };
    // A flow that MXL reported as invalid before it delivered anything (files another tool copied): the same
    // files are opened again after 2 s only, a new file at once.
    struct Refused
    {
        std::string path, flowId;
        ino_t inode = 0;
        std::uint64_t atNs = 0;
        std::uint64_t lookedNs = 0; // for a live copy
    };
    auto closeInvalid = [&](Input& open, Refused& refused, bool pinned) {
        refused = open.delivered ? Refused{} : Refused{open.path, open.flowId, open.inode, mxlGetTime(), 0};
        close(open, pinned);
    };
    // Opens the reader for `route` unless it is open already; false when the flow cannot be read yet.
    // While an open flow delivers nothing for 1 s, a live copy is looked for once a second.
    auto attach = [&](Input& open, Refused& refused, Route const& route, bool pinned) -> bool {
        std::optional<DomainInfo> domain;
        if (open.reader != nullptr && open.domainId == route.domainId && open.flowId == route.flowId)
        {
            if (mxlGetTime() < open.signalNs + 1000000000ull)
            {
                return true;
            }
            open.signalNs = mxlGetTime();
            domain = findLiveCopy(cfg.scanPath, route.domainId, route.flowId, open.path);
            if (!domain)
            {
                return true;
            }
            logInfo("input_flow_moved", {{"camera", std::to_string(camera)}, {"flow", route.flowId}, {"path", domain->path}});
        }
        else
        {
            domain = resolveDomain(cfg.scanPath, route.domainId, route.flowId);
            if (domain && domain->path == refused.path && route.flowId == refused.flowId && mxlGetTime() < refused.atNs + 2000000000ull &&
                flowInode(domain->path, route.flowId) == refused.inode)
            {
                if (mxlGetTime() < refused.lookedNs + 1000000000ull)
                {
                    return false;
                }
                refused.lookedNs = mxlGetTime();
                domain = findLiveCopy(cfg.scanPath, route.domainId, route.flowId, domain->path);
                if (!domain)
                {
                    return false;
                }
            }
        }
        close(open, pinned);
        ino_t inode = 0;
        auto const openIn = [&] {
            inode = domain ? flowInode(domain->path, route.flowId) : 0;
            open.instance = domain ? mxlCreateInstance(domain->path.c_str(), nullptr) : nullptr;
            if (open.instance != nullptr && mxlCreateFlowReader(open.instance, route.flowId.c_str(), nullptr, &open.reader) == MXL_STATUS_OK)
            {
                return true;
            }
            open.reader = nullptr;
            close(open, pinned);
            return false;
        };
        if (!openIn())
        {
            // What a dead flow left can also be a directory that no longer opens.
            domain = domain ? findLiveCopy(cfg.scanPath, route.domainId, route.flowId, domain->path) : std::nullopt;
            if (!openIn())
            {
                return false;
            }
        }
        open.domainId = route.domainId;
        open.flowId = route.flowId;
        open.path = domain->path;
        open.inode = inode;
        engine_.metrics().inc("input_flow_opens_total", {{"camera", std::to_string(camera)}, {"kind", &open == &input ? "video" : "audio"}});
        open.signalNs = mxlGetTime();
        return true;
    };
    // Phase 1 also reads the camera's audio: the samples of each video grain's frame time are
    // stored with that frame (SPECIFICATION.md §4.2), as interleaved stereo (mono doubled).
    bool const withAudio = phase == 1 && camera >= 1 && camera <= static_cast<int>(cfg.cameras.size()) &&
                           cfg.cameras[static_cast<std::size_t>(camera - 1)].audio;
    Input audio;
    Refused refusedAudio, refusedVideo;
    std::string audioState;
    // A writer may commit a frame's audio a little after its video: wait up to one frame for
    // it. After three misses in a row, wait once every 50 frames only, so a stalled audio flow
    // costs the video at most one frame per 50.
    std::uint64_t audioMisses = 0;
    auto const audioWaitNs = static_cast<std::uint64_t>(framePeriodNs(cfg.format.rateNum, cfg.format.rateDen));
    // Why the last audio read gave no samples: "" (it did), "off" (not routed, or not 48 kHz),
    // "flow_missing" or "no_samples".
    std::string audioProblem;
    // An audio flow that is not 48 kHz: its route and when it was checked. It is checked again once a second.
    std::string audioRefused;
    std::uint64_t audioRefusedAtNs = 0;
    auto audioRoute = [&](Route const& route, std::string const& state) {
        if (state != audioState)
        {
            // The route changed meanwhile (an IS-05 activation): forget the state, set it on the new route next time.
            audioState = engine_.setRouteState(camera, 1, false, route, state) ? state : std::string{};
        }
    };
    auto readAudio = [&](std::uint64_t index) -> std::vector<float> {
        auto const route = engine_.route(camera, 1, false);
        audioProblem = "off";
        if (!route.active || route.flowId.empty() || route.domainId.empty())
        {
            close(audio, false);
            audioState.clear();
            audioMisses = 0;
            audioRefused.clear();
            return {};
        }
        auto const flowKey = route.domainId + "/" + route.flowId;
        if (flowKey == audioRefused && mxlGetTime() < audioRefusedAtNs + 1000000000ull)
        {
            return {};
        }
        auto const before = audio.path;
        bool const same = audio.domainId == route.domainId && audio.flowId == route.flowId;
        if (!attach(audio, refusedAudio, route, false))
        {
            audioRoute(route, "waiting");
            audioProblem = "flow_missing";
            return {};
        }
        if (!same || audio.path != before)
        {
            audioMisses = 0;
            mxlFlowConfigInfo info{};
            if (mxlFlowReaderGetConfigInfo(audio.reader, &info) != MXL_STATUS_OK || info.common.grainRate.numerator != 48000 ||
                info.common.grainRate.denominator != 1 || info.continuous.channelCount == 0)
            {
                if (flowKey != audioRefused)
                {
                    logWarn("mxl_audio_unsupported", {{"camera", std::to_string(camera)}, {"flow", route.flowId}, {"reason", "needs 48 kHz float32 audio"}});
                }
                audioRefused = flowKey;
                audioRefusedAtNs = mxlGetTime();
                close(audio, false);
                audioRoute(route, "unsupported");
                return {};
            }
            audioRefused.clear();
        }
        auto const first = audioSamplesUntil(index, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const end = audioSamplesUntil(index + 1, cfg.format.rateNum, cfg.format.rateDen, 48000);
        auto const count = static_cast<std::size_t>(end - first);
        // The samples of [first, end): MXL addresses `count` samples ending at `end`.
        mxlWrappedMultiBufferSlice slices{};
        bool const wait = audioMisses < 3 || audioMisses % 50 == 0;
        auto const status = count == 0 ? MXL_ERR_INVALID_ARG
                            : wait     ? mxlFlowReaderGetSamples(audio.reader, end, count, audioWaitNs, &slices)
                                       : mxlFlowReaderGetSamplesNonBlocking(audio.reader, end, count, &slices);
        if (status != MXL_STATUS_OK || slices.count == 0)
        {
            audioProblem = "no_samples";
            ++audioMisses;
            if (status == MXL_ERR_FLOW_INVALID)
            {
                // Removed or created again (its writer restarted): open it again with the next frame.
                closeInvalid(audio, refusedAudio, false);
            }
            return {};
        }
        audioMisses = 0;
        audio.delivered = true;
        audio.signalNs = mxlGetTime();
        std::vector<float> pcm(count * 2, 0.f);
        for (std::size_t channel = 0; channel < 2; ++channel)
        {
            auto const source = std::min(channel, slices.count - 1);
            std::size_t sample = 0;
            for (auto const& fragment : slices.base.fragments)
            {
                auto const* in = reinterpret_cast<float const*>(static_cast<std::uint8_t const*>(fragment.pointer) + source * slices.stride);
                for (std::size_t i = 0; i < fragment.size / sizeof(float) && sample < count; ++i, ++sample)
                {
                    pcm[sample * 2 + channel] = in[i];
                }
            }
        }
        audioRoute(route, "running");
        audioProblem.clear();
        return pcm;
    };
    // Logs once when the camera's audio stops while its video records, and again when it is back.
    auto const period = framePeriodNs(cfg.format.rateNum, cfg.format.rateDen);
    AudioWatch audioWatch{static_cast<std::uint64_t>(std::ceil(cfg.inputStallS * 1e9 / static_cast<double>(period)))};
    // The audio of frame `index` that was not there in time, or was skipped with its picture.
    auto missingSamples = [&](std::uint64_t index, std::uint64_t frames) {
        auto const count = audioSamplesUntil(index + frames, cfg.format.rateNum, cfg.format.rateDen, 48000) - audioSamplesUntil(index, cfg.format.rateNum, cfg.format.rateDen, 48000);
        engine_.metrics().inc("input_missing_samples_total", {{"input", std::to_string(camera)}}, static_cast<double>(count));
    };
    auto watchAudio = [&](std::uint64_t index, bool samples) {
        if (audioProblem == "off")
        {
            audioWatch.reset();
            return;
        }
        engine_.metrics().inc("record_audio_missing_total", {{"camera", std::to_string(camera)}}, samples ? 0 : 1);
        missingSamples(index, samples ? 0 : 1);
        std::uint64_t gap = 0;
        auto const change = audioWatch.frame(samples, &gap);
        if (change == AudioWatch::Change::Stopped)
        {
            logWarn("recording_audio_stopped", {{"camera", std::to_string(camera)}, {"reason", audioProblem}});
        }
        else if (change == AudioWatch::Change::Resumed)
        {
            logInfo("recording_audio_resumed", {{"camera", std::to_string(camera)}, {"gap_ms", std::to_string(gap * static_cast<std::uint64_t>(period) / 1000000)}});
        }
    };
    // Logs once when the camera input stops (InputWatch) and again when it resumes.
    InputWatch watch{static_cast<std::uint64_t>(cfg.inputStallS * 1e9)};
    LogFields const where{{"camera", std::to_string(camera)}, {"phase", std::to_string(phase)}};
    // A grain that is invalid or never completed: not recorded, counted.
    auto skip = [&] {
        ++watch.skipped;
        engine_.metrics().inc("record_invalid_total", {{"camera", std::to_string(camera)}});
    };
    engine_.metrics().inc("record_invalid_total", {{"camera", std::to_string(camera)}}, 0);
    auto stalled = [&](bool open) {
        if (watch.idle(mxlGetTime()))
        {
            auto fields = where;
            fields.emplace_back("reason", watch.reason(open));
            logWarn("recording_stopped", fields);
        }
    };
    // A flow that cannot be recorded (an interlaced one): its route ("<domain>/<flow>") and when it was
    // checked. It is not read; it is checked again once a second, so a writer that makes it again as
    // progressive is recorded.
    std::string unsupportedFlow, unsupportedReason;
    std::uint64_t unsupportedAtNs = 0;
    // Reads (and encodes) every grain due since the last call; false when nothing was read.
    auto step = [&]() -> bool {
        auto const route = engine_.route(camera, phase, true);
        if (!route.active || route.flowId.empty() || route.domainId.empty())
        {
            close(input, true);
            watch = InputWatch{watch.timeoutNs};
            unsupportedFlow.clear();
            return false;
        }
        auto const flowKey = route.domainId + "/" + route.flowId;
        if (flowKey == unsupportedFlow && mxlGetTime() < unsupportedAtNs + 1000000000ull)
        {
            return false;
        }
        watch.connect(mxlGetTime());
        auto const before = input.path;
        bool const same = input.domainId == route.domainId && input.flowId == route.flowId;
        if (!attach(input, refusedVideo, route, true))
        {
            engine_.setRouteState(camera, phase, true, route, "waiting");
            stalled(false);
            return false;
        }
        if (!same || input.path != before)
        {
            auto const mode = videoInputMode(readFlowDef(input.instance, route.flowId), cfg.format);
            auto const& reason = mode.unsupported;
            input.interlaced = mode.interlaced;
            input.frame.assign(mode.interlaced ? v210Size(cfg.format.width, cfg.format.height) : 0, 0);
            if (!reason.empty())
            {
                if (flowKey != unsupportedFlow || reason != unsupportedReason)
                {
                    auto fields = where;
                    fields.emplace_back("flow", route.flowId);
                    fields.emplace_back("reason", reason);
                    logWarn("mxl_video_unsupported", fields);
                    engine_.metrics().inc("record_unsupported_total", {{"camera", std::to_string(camera)}, {"reason", reason}});
                }
                unsupportedFlow = flowKey;
                unsupportedReason = reason;
                unsupportedAtNs = mxlGetTime();
                close(input, true);
                watch = InputWatch{watch.timeoutNs};
                engine_.setRouteState(camera, phase, true, route, "unsupported");
                return false;
            }
            unsupportedFlow.clear();
        }
        if (input.historyNs == 0)
        {
            // A grain is readable while the writer writes the next grainCount - 1 grains.
            mxlFlowConfigInfo info{};
            if (mxlFlowReaderGetConfigInfo(input.reader, &info) == MXL_STATUS_OK && info.common.grainRate.numerator > 0 && info.discrete.grainCount > 1)
            {
                auto const period = framePeriodNs(static_cast<int>(info.common.grainRate.numerator), static_cast<int>(info.common.grainRate.denominator));
                input.historyNs = (info.discrete.grainCount - 1) * static_cast<std::uint64_t>(period);
            }
        }
        // Stay two grains behind the current index, as before, and read every grain since the last one.
        auto const now = mxlTimestampToIndex(&rate, mxlGetTime());
        auto const last = now > 2 ? now - 2 : now;
        if (input.next == 0 || input.next > last + 1)
        {
            input.next = last;
        }
        bool read = false;
        for (; input.next <= last; ++input.next)
        {
            mxlGrainInfo info{};
            std::uint8_t* payload = nullptr;
            // Progressive: grain `next` is the frame. Interlaced: grains 2·next (the first, top field) and
            // 2·next + 1 are woven into input.frame; `grain` is the one that was not readable.
            auto grain = input.interlaced ? 2 * input.next : input.next;
            auto status = mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload);
            bool valid = status == MXL_STATUS_OK && payload != nullptr && (info.flags & MXL_GRAIN_FLAG_INVALID) == 0;
            if (input.interlaced && status == MXL_STATUS_OK)
            {
                for (int field = 0; field < 2 && status == MXL_STATUS_OK; ++field)
                {
                    if (field == 1)
                    {
                        ++grain;
                        status = mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload);
                        valid = valid && status == MXL_STATUS_OK && payload != nullptr && (info.flags & MXL_GRAIN_FLAG_INVALID) == 0;
                    }
                    valid = valid && info.grainSize >= input.frame.size() / 2;
                    if (valid)
                    {
                        weaveField(payload, rowBytes, cfg.format.height, fieldParity(grain, false), input.frame.data());
                    }
                }
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
            {
                // Gone from the history. Not a drop when the reader was waiting for it: the
                // writer started (or resumed) after it, so it was never written.
                if (input.wait.lateIsDrop(mxlGetTime(), input.historyNs))
                {
                    engine_.countDropped(camera, 1);
                    missingSamples(input.next, audio.reader != nullptr ? 1 : 0);
                }
                continue;
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
            {
                // Still incomplete although the writer's head is past it: a writer that started
                // or resumed after this grain never writes it (one that moves on marks a grain
                // it gave up as invalid). Skip it instead of waiting until the history drops it.
                mxlFlowRuntimeInfo runtime{};
                if (mxlFlowReaderGetRuntimeInfo(input.reader, &runtime) == MXL_STATUS_OK && runtime.headIndex > grain &&
                    mxlFlowReaderGetGrainNonBlocking(input.reader, grain, &info, &payload) == MXL_ERR_OUT_OF_RANGE_TOO_EARLY)
                {
                    skip();
                    continue;
                }
                input.wait.wait(mxlGetTime());
                break;
            }
            if (status != MXL_STATUS_OK)
            {
                closeInvalid(input, refusedVideo, true);
                engine_.setRouteState(camera, phase, true, route, "waiting");
                break;
            }
            input.wait.read();
            input.delivered = true;
            input.signalNs = mxlGetTime();
            if (valid)
            {
                if (withAudio)
                {
                    // Taken by the next frame this phase stores, which is this grain's.
                    auto pcm = readAudio(input.next);
                    watchAudio(input.next, !pcm.empty());
                    engine_.ingestAudio(camera, mxlIndexToTimestamp(&rate, input.next), std::move(pcm), 2);
                }
                if (input.interlaced)
                {
                    engine_.ingestV210(camera, phase, mxlIndexToTimestamp(&rate, input.next), input.frame.data(), input.frame.size());
                }
                else
                {
                    engine_.ingestV210(camera, phase, mxlIndexToTimestamp(&rate, input.next), payload, info.grainSize);
                }
                engine_.setRouteState(camera, phase, true, route, "running");
                read = true;
                if (auto const gap = watch.recorded(mxlGetTime()); gap != 0)
                {
                    auto fields = where;
                    fields.emplace_back("gap_ms", std::to_string(gap / 1000000));
                    logInfo("recording_resumed", fields);
                }
            }
            else
            {
                missingSamples(input.next, audio.reader != nullptr ? 1 : 0);
                skip();
            }
        }
        if (!read)
        {
            stalled(input.reader != nullptr);
        }
        return read;
    };
    auto const name = "camera " + std::to_string(camera) + (phase > 1 ? " phase " + std::to_string(phase) : std::string{});
    while (run_.load())
    {
        engine_.health().threads.beat(name);
        if (!step())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    close(input, true);
    close(audio, false);
#else
    (void)engine_;
    (void)camera;
    (void)phase;
#endif
}
} // namespace replay
