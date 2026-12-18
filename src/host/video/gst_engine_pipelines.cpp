#include "host/gpu/gpu_select.hpp"
#include "host/video/gst/gst_video_command.hpp"
#include "host/video/video_pipeline_runners.hpp"
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
#include "host/video/gst/gst_video_engine.hpp"
#include "host/video/gst/gst_video_pipeline.hpp"
#include "host/video/gst/gst_video_worker_client.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include <unistd.h>

namespace archstreamer {
namespace {

#if defined(ARCHSTREAMER_HAS_GST_LIBS)
bool getenv_bool(const char* key) {
    const char* raw = std::getenv(key);
    auto value = raw != nullptr ? std::string(raw) : std::string{};
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value == "1" || value == "true" || value == "yes" || value == "on";
}

std::string video_settings_summary(const VideoEncodeSettings& settings) {
    const int bitrate = settings.bitrate_kbps == 0 ? 1500 : settings.bitrate_kbps;
    const int framerate = settings.framerate == 0 ? 60 : static_cast<int>(settings.framerate);
    const int queue_buffers =
        settings.queue_buffers == 0 ? 1 : static_cast<int>(settings.queue_buffers);
    std::ostringstream out;
    out << bitrate << "kbps/" << framerate << "fps";
    if (settings.width > 0 && settings.height > 0) {
        out << "/" << settings.width << "x" << settings.height;
    }
    out << " queue=" << queue_buffers;
    return out.str();
}

std::string managed_pipeline_summary(
    const SharedVideoSource& source,
    std::string_view selector_label,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    int attempt) {
    std::ostringstream out;
    out << "source="
        << (source.kind == SharedVideoSource::Kind::PipeWire ? "pipewire" : "ximagesrc");
    if (!selector_label.empty()) {
        out << " " << selector_label;
    } else if (!source.value.empty()) {
        out << " " << source.value;
    }
    out << " encoder=" << h264_encoder_name(options);
    if (options.encoder == GstVideoEncoder::Nvenc && options.nvenc_cuda_device_id >= 0) {
        out << " cuda=" << options.nvenc_cuda_device_id;
    }
    if (attempt > 1) {
        out << " attempt=" << attempt;
    }
    out << " branches=" << branches.size();
    for (const auto& branch : branches) {
        out << " [" << video_settings_summary(branch.settings)
            << " -> " << multiudp_clients_arg(branch.clients) << "]";
    }
    return out.str();
}

GstVideoGraph gst_graph_from_branches(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options) {
    GstVideoGraph graph;
    graph.source.kind = source.kind == SharedVideoSource::Kind::PipeWire
        ? GstVideoSourceKind::PipeWire
        : GstVideoSourceKind::X11;
    graph.source.value = source.value;
    graph.source.target_object = source.target_object;
    graph.encoder = options.encoder;
    graph.nvenc_cuda_device_id = options.nvenc_cuda_device_id;
    graph.branches.reserve(branches.size());
    for (const auto& branch : branches) {
        GstVideoBranch gst_branch;
        gst_branch.encode = GstVideoEncode{
            branch.settings.bitrate_kbps,
            branch.settings.framerate,
            branch.settings.key_int_max,
            branch.settings.width,
            branch.settings.height,
            branch.settings.queue_buffers,
            branch.settings.nvenc_high_quality,
        };
        for (const auto& [host, port] : branch.clients) {
            gst_branch.sinks.push_back(GstVideoSink{host, port});
        }
        graph.branches.push_back(std::move(gst_branch));
    }
    return graph;
}

std::string gst_worker_executable() {
    if (const char* env = std::getenv("ARCHSTREAMER_GST_WORKER");
        env != nullptr && env[0] != '\0' && access(env, X_OK) == 0) {
        return env;
    }
    char self[4096];
    const ssize_t length = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (length > 0) {
        self[length] = '\0';
        const auto sibling = std::filesystem::path(self).parent_path() / "archstreamer_gst_worker";
        if (access(sibling.c_str(), X_OK) == 0) {
            return sibling.string();
        }
    }
    return "archstreamer_gst_worker";
}
#endif

class ManagedGStreamerVideoPipelineRunner final : public SharedVideoPipelineRunner {
public:
    ManagedGStreamerVideoPipelineRunner() {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        engine_.set_event_handler([](const GstVideoEvent& event) {
            switch (event.kind) {
            case GstVideoEventKind::Error:
                std::cerr << "Managed GStreamer video runtime error: " << event.message << '\n';
                break;
            case GstVideoEventKind::Warning:
                std::cerr << "Managed GStreamer video warning: " << event.message << '\n';
                break;
            case GstVideoEventKind::Eos:
                std::cerr << "Managed GStreamer video runtime EOS\n";
                break;
            default:
                break;
            }
        });
#endif
    }

    ~ManagedGStreamerVideoPipelineRunner() override {
        stop();
    }

    void stop() override {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        engine_.execute(gst_video_stop_command());
#endif
    }

    [[nodiscard]] bool running() const override {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        return engine_.running();
#else
        return false;
#endif
    }

    bool start(
        const SharedVideoSource& source,
        const std::vector<SharedVideoBranch>& branches,
        const H264BranchOptions& options) {
        pin_nvenc_cuda_device_order();
        stop();
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        auto graph = gst_graph_from_branches(source, branches, options);
        const auto summary = managed_pipeline_summary(
            source, {}, branches, options, 1);
        std::cout << "Managed GStreamer video pipeline: " << summary << '\n';
        if (getenv_bool("ARCHSTREAMER_GST_VERBOSE")) {
            std::cout
                << "Managed GStreamer pipeline graph: "
                << gst_video_graph_summary(graph) << '\n';
        }
        const auto reply = engine_.execute(
            gst_video_graph_command(GstVideoCommandVerb::Start, std::move(graph), summary));
        if (reply.kind == GstVideoEventKind::Ready) {
            log_video_ladder(
                "in-process",
                source,
                branches,
                options);
            return true;
        }
        last_error_ = reply.message.empty()
            ? "GStreamer engine failed to start"
            : reply.message;
        std::cerr << "Managed GStreamer video failed: " << last_error_ << '\n';
        return false;
#else
        (void)source;
        (void)branches;
        (void)options;
        last_error_ = "GStreamer libraries are not available in this build";
        std::cerr << "Managed GStreamer video failed: " << last_error_ << '\n';
        return false;
#endif
    }

    [[nodiscard]] const std::string& last_error() const {
        return last_error_;
    }

private:
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
    GstVideoEngine engine_;
#endif
    std::string last_error_;
};

class WorkerVideoPipelineRunner final : public SharedVideoPipelineRunner {
public:
    ~WorkerVideoPipelineRunner() override {
        stop();
    }

    void stop() override {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        client_.stop();
#endif
    }

    [[nodiscard]] bool running() const override {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        return client_.running() && !pipeline_error_.load();
#else
        return false;
#endif
    }

    bool start(
        const SharedVideoSource& source,
        const std::vector<SharedVideoBranch>& branches,
        const H264BranchOptions& options) {
        pin_nvenc_cuda_device_order();
        stop();
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
        pipeline_error_.store(false);
        const auto executable = gst_worker_executable();
        try {
            client_.set_event_handler([this](const GstVideoEvent& event) {
                switch (event.kind) {
                case GstVideoEventKind::Error:
                    // The worker outlives a failed pipeline; report it as dead.
                    pipeline_error_.store(true);
                    std::cerr << "GStreamer worker runtime error: " << event.message << '\n';
                    break;
                case GstVideoEventKind::Warning:
                    std::cerr << "GStreamer worker warning: " << event.message << '\n';
                    break;
                case GstVideoEventKind::Eos:
                    std::cerr << "GStreamer worker runtime EOS\n";
                    break;
                default:
                    break;
                }
            });
            client_.start(executable);
        } catch (const std::exception& error) {
            last_error_ = error.what();
            std::cerr << "GStreamer worker failed: " << last_error_ << '\n';
            return false;
        }

        auto graph = gst_graph_from_branches(source, branches, options);
        const auto summary = managed_pipeline_summary(source, {}, branches, options, 1);
        std::cout << "GStreamer worker video pipeline: " << summary << '\n';
        const auto reply = client_.execute(
            gst_video_graph_command(GstVideoCommandVerb::Start, std::move(graph), summary));
        if (reply.kind == GstVideoEventKind::Ready) {
            pipeline_id_ = gst_video_event_pipeline_id(reply.message);
            std::cout << "GStreamer worker pid=" << client_.pid();
            if (!pipeline_id_.empty()) {
                std::cout
                    << " pipeline=" << pipeline_id_
                    << " record=" << gst_video_pipeline_record_path(pipeline_id_);
            }
            std::cout << '\n';
            log_video_ladder(
                "gst-worker",
                source,
                branches,
                options);
            return true;
        }
        last_error_ = reply.message.empty() ? "GStreamer worker failed to start" : reply.message;
        std::cerr << "GStreamer worker video failed: " << last_error_ << '\n';
        client_.stop();
        return false;
#else
        (void)source;
        (void)branches;
        (void)options;
        last_error_ = "GStreamer libraries are not available in this build";
        std::cerr << "GStreamer worker video failed: " << last_error_ << '\n';
        return false;
#endif
    }

    [[nodiscard]] const std::string& last_error() const {
        return last_error_;
    }

private:
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
    std::atomic<bool> pipeline_error_{false};
    GstVideoWorkerClient client_;
    std::string pipeline_id_;
#endif
    std::string last_error_;
};

} // namespace

std::unique_ptr<SharedVideoPipelineRunner> start_in_process_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    std::string& error) {
    auto managed = std::make_unique<ManagedGStreamerVideoPipelineRunner>();
    if (managed->start(source, branches, options)) {
        return managed;
    }
    error = managed->last_error();
    return nullptr;
}

std::unique_ptr<SharedVideoPipelineRunner> start_worker_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    std::string& error) {
    auto worker = std::make_unique<WorkerVideoPipelineRunner>();
    if (worker->start(source, branches, options)) {
        return worker;
    }
    error = worker->last_error();
    return nullptr;
}

} // namespace archstreamer
