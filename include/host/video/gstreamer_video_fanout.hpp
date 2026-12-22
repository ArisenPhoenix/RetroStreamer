#pragma once

#include "common/protocol.hpp"
#include "host/contracts/media.hpp"
#include "host/video/gamescope_pipewire_node.hpp"
#include "host/video/media_server.hpp"
#include "host/video/video_pipeline.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace archstreamer {

// Encode ladder: one capture → one shared H.264 encode → multiudpsink fanout.
// Mid-session quality changes may stage a dedicated encode for the player before
// promoting it, leaving the old shared encode alive for viewers during warm-up.
class GStreamerVideoFanout {
public:
    ~GStreamerVideoFanout();

    void set_nvenc_cuda_device_id(int nvidia_index) { nvenc_cuda_device_id_ = nvidia_index; }

    std::vector<MediaClientStream> start(
        const std::string& display,
        const std::vector<MediaStreamRequest>& destinations,
        const VideoEncodeSettings& initial_settings = {});
    std::vector<MediaClientStream> start_pipewire(
        const GamescopePipeWireTarget& pipewire_target,
        const std::vector<MediaStreamRequest>& destinations,
        const VideoEncodeSettings& initial_settings = {});
    MediaClientStream add(
        const std::string& display,
        const MediaStreamRequest& destination,
        const VideoEncodeSettings& settings = {});

    /** Apply [settings] to every destination; no-ops when the shared pipeline already matches. */
    bool reconfigure_shared(const VideoEncodeSettings& settings);
    /**
     * Set each destination's encode settings and rebuild the capture → branch ladder.
     * Matching settings merge into one multiudpsink branch (reuse).
     */
    bool apply_branch_layout(
        const VideoEncodeSettings& trunk,
        const std::vector<std::pair<ClientId, VideoEncodeSettings>>& per_client);
    bool consume_last_layout_rebuilt();
    /** Restart the shared encode on the fallback encoder if it died. True when restarted. */
    bool recover_dead_pipeline();
    /**
     * Restart the encode with every client kept on the branch it has now (stall
     * recovery): staging and dedicated encodes stop, ports go back to base, nobody's
     * settings change. False when there is nothing to restart.
     */
    bool restart_current_layout();

    // Legacy dual-stream API — warm probe for trunk replace; commit uses shared restart.
    std::optional<std::string> begin_tier_cutover(
        ClientId client_id,
        const VideoEncodeSettings& settings);
    bool complete_tier_cutover(ClientId client_id, std::string_view staging_video_uri);
    void abort_tier_cutover(ClientId client_id);
    bool cutover_in_flight(ClientId client_id) const;
    std::optional<std::string> current_video_uri(ClientId client_id) const;

    void stop();
    void stop_client(ClientId client_id);

private:
    static constexpr std::uint16_t StagingPortOffset = 128;
    static constexpr std::uint16_t AlternateStagingPortOffset = 129;
    static constexpr std::chrono::seconds RecoveryInterval{5};
    static constexpr int MaxFailedRecoveries = 3;

    struct Destination {
        ClientId client_id = 0;
        std::string host;
        /** Originally assigned media_index port (low half of the slot block). */
        std::uint16_t base_port = 0;
        /** Port the client currently receives on. */
        std::uint16_t port = 0;
        /** Current encode settings (session ceiling; same for all shared clients). */
        VideoEncodeSettings settings{};
        /** Dedicated warm encode promoted during cutover. */
        std::unique_ptr<SharedVideoPipelineRunner> dedicated;
        std::unique_ptr<SharedVideoPipelineRunner> staging;
        bool staging_active = false;
        std::uint16_t staging_port = 0;
        VideoEncodeSettings staging_settings{};
        std::chrono::steady_clock::time_point staging_started{};
    };

    Destination* find_destination(ClientId client_id);
    const Destination* find_destination(ClientId client_id) const;
    void restart_pipeline();
    void apply_encode_tree(const VideoEncodeSettings& trunk);
    void stop_sample_pipelines();
    void stop_shared_pipeline();
    bool shared_pipeline_running() const;
    /** Staging encodes log to a file so a failed cutover is diagnosable. */
    static std::string staging_encode_log_path();

    struct SampleEncode {
        VideoEncodeSettings settings{};
        std::vector<std::pair<std::string, std::uint16_t>> clients;
        std::unique_ptr<SharedVideoPipelineRunner> pipeline;
    };

    enum class SourceKind { X11, PipeWire };
    SourceKind source_kind_ = SourceKind::X11;
    std::string display_;
    GamescopePipeWireTarget pipewire_target_;
    // nvidia-smi index for nvenc; -1 = session is not on an NVIDIA GPU, never use nvenc.
    int nvenc_cuda_device_id_ = -1;
    // Position in the encoder candidate list; advances when an encoder fails.
    std::size_t encoder_index_ = 0;
    int failed_recoveries_ = 0;
    std::chrono::steady_clock::time_point next_recovery_{};
    std::vector<Destination> destinations_;
    std::unique_ptr<SharedVideoPipelineRunner> shared_pipeline_;
    std::vector<SampleEncode> sample_encodes_;
    VideoEncodeSettings trunk_settings_{};
    std::vector<std::pair<std::string, std::uint16_t>> trunk_clients_{};
    bool last_layout_rebuilt_ = true;
};

} // namespace archstreamer
