#pragma once

#include "common/protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace archstreamer {

/** One running capture → encode → send pipeline. */
class SharedVideoPipelineRunner {
public:
    virtual ~SharedVideoPipelineRunner() = default;
    virtual void stop() = 0;
    [[nodiscard]] virtual bool running() const = 0;
};

struct SharedVideoSource {
    enum class Kind { X11, PipeWire };
    Kind kind = Kind::X11;
    std::string value;
    std::string target_object;
};

struct SharedVideoBranch {
    VideoEncodeSettings settings;
    std::vector<std::pair<std::string, std::uint16_t>> clients;
};

enum class VideoPipelineUse {
    Shared,
    Staging,
};

/**
 * Start on candidate [encoder_index]; if it fails, move down to the next encoder.
 * encoder_index only advances once a fallback actually runs, and stays there for the
 * session: retrying a full GPU on every quality change would stall players each time.
 */
std::unique_ptr<SharedVideoPipelineRunner> start_video_pipeline_with_fallback(
    const SharedVideoSource& source,
    const std::vector<SharedVideoBranch>& branches,
    int nvenc_cuda_device_id,
    std::size_t& encoder_index,
    VideoPipelineUse use,
    const std::optional<std::string>& stderr_path = std::nullopt);

/** How many encoders start_video_pipeline_with_fallback can try for this session. */
std::size_t video_encoder_candidate_count(int nvenc_cuda_device_id);

bool pipeline_running(const std::unique_ptr<SharedVideoPipelineRunner>& pipeline);
/** Stop and release; fine on null. */
void stop_pipeline(std::unique_ptr<SharedVideoPipelineRunner>& pipeline);

bool gst_element_available(const char* element);
/** Make the user's PipeWire reachable before capturing a gamescope node. */
void configure_managed_pipewire_environment();

} // namespace archstreamer
