#include "host/video/video_pipeline.hpp"

#include "host/video/video_pipeline_runners.hpp"
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
#include "host/video/gst/gst_element.hpp"
#include "host/video/gst/gst_video_codec.hpp"
#include "host/video/gst/gst_video_pipeline.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <system_error>

#include <unistd.h>

namespace archstreamer {
namespace {

std::string getenv_string(const char* key) {
    const char* value = std::getenv(key);
    return value != nullptr ? std::string(value) : std::string{};
}

std::string pipewire_user_runtime_dir() {
    const auto env_runtime = getenv_string("XDG_RUNTIME_DIR");
    if (!env_runtime.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path(env_runtime) / "pipewire-0", ec) && !ec) {
            return env_runtime;
        }
    }
    const auto user_runtime =
        std::filesystem::path("/run/user") / std::to_string(static_cast<long long>(geteuid()));
    return user_runtime.string();
}

enum class VideoPipelineMode {
    Auto,
    Child,
    Managed,
    Worker,
};

VideoPipelineMode video_pipeline_mode_from_environment() {
    auto mode = getenv_string("ARCHSTREAMER_VIDEO_PIPELINE");
    std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (mode.empty() || mode == "worker" || mode == "managed-worker") {
        return VideoPipelineMode::Worker;
    }
    if (mode == "managed" || mode == "in-process" || mode == "inprocess") {
        return VideoPipelineMode::Managed;
    }
    if (mode == "child" || mode == "gst-launch") {
        return VideoPipelineMode::Child;
    }
    if (mode == "auto") {
        return VideoPipelineMode::Auto;
    }
    return VideoPipelineMode::Worker;
}

const char* h264_encoder_family(GstVideoEncoder encoder) {
    switch (encoder) {
    case GstVideoEncoder::Nvenc:
        return "nvenc";
    case GstVideoEncoder::Vaapi:
        return "vaapi";
    case GstVideoEncoder::X264:
        break;
    }
    return "x264";
}

const char* video_pipeline_use_name(VideoPipelineUse use) {
    switch (use) {
    case VideoPipelineUse::Shared:
        return "shared";
    case VideoPipelineUse::Staging:
        return "staging";
    }
    return "unknown";
}

std::vector<GstVideoEncoder> h264_encoder_candidates(int nvenc_cuda_device_id) {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
    return gst_video_encoder_candidates(nvenc_cuda_device_id);
#else
    (void)nvenc_cuda_device_id;
    return {GstVideoEncoder::X264};
#endif
}

H264BranchOptions h264_branch_options(GstVideoEncoder encoder, int nvenc_cuda_device_id) {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
    const auto probed = gst_video_h264_options(encoder, nvenc_cuda_device_id);
    return H264BranchOptions{
        probed.encoder,
        probed.managed_nvenc_device_select,
        probed.nvenc_cuda_device_id,
    };
#else
    return H264BranchOptions{encoder, false, nvenc_cuda_device_id};
#endif
}

bool managed_inprocess_can_run(const H264BranchOptions& options) {
    return options.encoder != GstVideoEncoder::Nvenc ||
        options.nvenc_cuda_device_id < 0 ||
        options.managed_nvenc_device_select;
}

std::unique_ptr<SharedVideoPipelineRunner> start_selected_video_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    VideoPipelineUse use,
    const std::optional<std::string>& stderr_path) {
    const auto pipeline_mode = video_pipeline_mode_from_environment();
    const bool use_managed_inprocess =
        pipeline_mode == VideoPipelineMode::Managed ||
        (pipeline_mode == VideoPipelineMode::Auto && managed_inprocess_can_run(options));

    const auto* label = video_pipeline_use_name(use);
    std::string error;
    if (pipeline_mode == VideoPipelineMode::Worker) {
        std::cout << "Video pipeline runner (" << label << "): gst worker process\n";
        if (auto worker = start_worker_pipeline(source, branches, options, error)) {
            return worker;
        }
        throw std::runtime_error(
            std::string{"gst worker video pipeline failed for "} +
            label + ": " + error);
    }
    if (use_managed_inprocess) {
        std::cout
            << "Video pipeline runner (" << label << "): in-process GStreamer"
            << (pipeline_mode == VideoPipelineMode::Managed ? " (forced)" : " (auto)")
            << '\n';
        if (auto managed = start_in_process_pipeline(source, branches, options, error)) {
            return managed;
        }
        if (pipeline_mode == VideoPipelineMode::Managed) {
            throw std::runtime_error(
                std::string{"forced in-process video pipeline failed for "} +
                label + "; gst-launch fallback disabled: " + error);
        }
        std::cerr
            << "In-process video pipeline failed for " << label
            << "; falling back to gst-launch\n";
    } else if (pipeline_mode == VideoPipelineMode::Child) {
        std::cout << "Video pipeline runner (" << label << "): gst-launch child process (forced)\n";
    } else {
        std::cerr
            << "In-process video pipeline skipped for " << label
            << ": explicit NVENC CUDA device requested but this GStreamer nvcodec build has "
            << "no writable per-element device property; using gst-launch to preserve GPU binding\n";
    }

    return start_gst_launch_pipeline(source, branches, options, stderr_path);
}

} // namespace

void configure_managed_pipewire_environment() {
#if defined(__unix__)
    const auto runtime = pipewire_user_runtime_dir();
    if (runtime.empty()) {
        return;
    }
    const auto original_pipewire_runtime = getenv_string("PIPEWIRE_RUNTIME_DIR");
    if (getenv_string("XDG_RUNTIME_DIR").empty()) {
        setenv("XDG_RUNTIME_DIR", runtime.c_str(), 1);
    }
    std::cout
        << "Managed GStreamer PipeWire runtime: XDG_RUNTIME_DIR="
        << getenv_string("XDG_RUNTIME_DIR")
        << " PIPEWIRE_RUNTIME_DIR="
        << (original_pipewire_runtime.empty() ? "<unset>" : original_pipewire_runtime)
        << '\n';
#endif
}

bool gst_element_available(const char* element) {
#if defined(ARCHSTREAMER_HAS_GST_LIBS)
    return gst_factory_available(element);
#else
    (void)element;
    return false;
#endif
}

std::string multiudp_clients_arg(
    const std::vector<std::pair<std::string, std::uint16_t>>& clients) {
    std::string joined;
    for (const auto& [host, port] : clients) {
        if (!joined.empty()) {
            joined.push_back(',');
        }
        joined += host;
        joined.push_back(':');
        joined += std::to_string(port);
    }
    return joined;
}

void log_video_ladder(
    const char* mode,
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    int attempt) {
    std::cout << "Video ladder ("
              << (source.kind == SharedVideoSource::Kind::PipeWire ? "pipewire" : "ximagesrc")
              << ", " << h264_encoder_family(options.encoder)
              << ", " << mode;
    if (source.kind == SharedVideoSource::Kind::PipeWire) {
        std::cout << " path=" << source.value;
        if (!source.target_object.empty()) {
            std::cout << " target-object=" << source.target_object;
        }
        if (attempt > 1) {
            std::cout << " attempt=" << attempt;
        }
    }
    if (options.encoder == GstVideoEncoder::Nvenc && options.nvenc_cuda_device_id >= 0) {
        std::cout << " cuda=" << options.nvenc_cuda_device_id;
    }
    std::cout << "):";
    for (const auto& branch : branches) {
        const auto& s = branch.settings;
        std::cout << " " << branch.clients.size()
                  << "@" << s.bitrate_kbps << "kbps/"
                  << static_cast<int>(s.framerate) << "fps";
        if (s.width > 0 && s.height > 0) {
            std::cout << "/" << s.width << "x" << s.height;
        }
    }
    std::cout << '\n';
}

const char* h264_encoder_name(const H264BranchOptions& options) {
    if (options.encoder == GstVideoEncoder::Vaapi) {
        return "vah264enc";
    }
    if (options.encoder == GstVideoEncoder::X264) {
        return "x264enc";
    }
    return options.managed_nvenc_device_select ? "nvautogpuh264enc" : "nvh264enc";
}

std::unique_ptr<SharedVideoPipelineRunner> start_video_pipeline_with_fallback(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    int nvenc_cuda_device_id,
    std::size_t& encoder_index,
    VideoPipelineUse use,
    const std::optional<std::string>& stderr_path) {
    const auto candidates = h264_encoder_candidates(nvenc_cuda_device_id);
    const auto first = std::min(encoder_index, candidates.size() - 1);
    for (auto index = first;; ++index) {
        const auto options = h264_branch_options(candidates[index], nvenc_cuda_device_id);
        try {
            auto pipeline =
                start_selected_video_pipeline(source, branches, options, use, stderr_path);
            if (index != first) {
                std::cerr
                    << "Video encoder fallback: using " << h264_encoder_name(options)
                    << " for the rest of this session\n";
            }
            encoder_index = index;
            return pipeline;
        } catch (const std::exception& error) {
            if (index + 1 >= candidates.size()) {
                throw;
            }
            std::cerr
                << "Video encoder " << h264_encoder_name(options) << " failed for "
                << video_pipeline_use_name(use) << ": " << error.what()
                << "; trying " << h264_encoder_family(candidates[index + 1]) << '\n';
        }
    }
}

std::size_t video_encoder_candidate_count(int nvenc_cuda_device_id) {
    return h264_encoder_candidates(nvenc_cuda_device_id).size();
}

bool pipeline_running(const std::unique_ptr<SharedVideoPipelineRunner>& pipeline) {
    return pipeline != nullptr && pipeline->running();
}

void stop_pipeline(std::unique_ptr<SharedVideoPipelineRunner>& pipeline) {
    if (pipeline != nullptr) {
        pipeline->stop();
        pipeline.reset();
    }
}

} // namespace archstreamer
