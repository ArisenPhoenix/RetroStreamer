#pragma once

#include "host/video/gst/gst_video_command.hpp"
#include "host/video/video_pipeline.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/**
 * @file
 * The ways one encode can run. Internal to archstreamer_video: call
 * start_video_pipeline_with_fallback, which picks one.
 */
namespace archstreamer {

struct H264BranchOptions {
    GstVideoEncoder encoder = GstVideoEncoder::X264;
    bool managed_nvenc_device_select = false;
    int nvenc_cuda_device_id = -1;
};

/** A `gst-launch-1.0` child process. Throws when it exits straight away. */
std::unique_ptr<SharedVideoPipelineRunner> start_gst_launch_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    const std::optional<std::string>& stderr_path);

/** Inside this process. Null on failure, with the reason in [error]. */
std::unique_ptr<SharedVideoPipelineRunner> start_in_process_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    std::string& error);

/** An `archstreamer_gst_worker` process. Null on failure, with the reason in [error]. */
std::unique_ptr<SharedVideoPipelineRunner> start_worker_pipeline(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    std::string& error);

// Shared by the runners.

const char* h264_encoder_name(const H264BranchOptions& options);
std::string multiudp_clients_arg(
    const std::vector<std::pair<std::string, std::uint16_t>>& clients);
void log_video_ladder(
    const char* mode,
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    const H264BranchOptions& options,
    int attempt = 1);

} // namespace archstreamer
