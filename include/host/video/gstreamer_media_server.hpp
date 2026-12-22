#pragma once

#include "common/protocol.hpp"
#include "common/platform/default_platform.hpp"
#include "host/audio/gstreamer_audio_fanout.hpp"
#include "host/video/gamescope_pipewire_node.hpp"
#include "host/contracts/media.hpp"
#include "host/video/gstreamer_video_fanout.hpp"
#include "host/video/media_server.hpp"
#include "host/video/virtual_display.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace archstreamer {

class GStreamerMediaServer final : public MediaServer {
public:
    explicit GStreamerMediaServer(GStreamerMediaCaptureConfig capture);
    bool audio() const {return audio_fanout_.has_value();}
    bool video() const {return video_fanout_.has_value();}

    void start(
        const MediaPlanConfig& plan,
        const std::vector<MediaDestination>& destinations,
        std::vector<MediaClientStream>& streams) override;
    MediaEndpoint add_client(
        ClientId client_id,
        const std::string& destination_host,
        std::size_t media_index,
        bool wants_video,
        bool wants_audio) override;
    void remove_client(ClientId client_id) override;
    bool reconfigure_shared_video(const VideoEncodeSettings& settings) override;
    bool apply_video_branch_layout(
        const VideoEncodeSettings& trunk,
        const std::vector<std::pair<ClientId, VideoEncodeSettings>>& per_client) override;
    bool consume_video_layout_rebuilt() override;
    bool recover_dead_video() override;
    bool restart_video_keeping_layout() override;
    bool restart_shared_audio() override;
    std::optional<std::string> begin_video_tier_cutover(
        ClientId client_id,
        const VideoEncodeSettings& settings) override;
    bool complete_video_tier_cutover(
        ClientId client_id,
        std::string_view staging_video_uri) override;
    void abort_video_tier_cutover(ClientId client_id) override;
    bool video_cutover_in_flight(ClientId client_id) const override;
    std::optional<std::string> current_video_uri(ClientId client_id) const override;
    void stop() override;

    // Gamescope: video fanout is deferred until the PipeWire node appears after launch.
    [[nodiscard]] bool video_deferred() const;
    void start_pipewire_video(
        const GamescopePipeWireTarget& pipewire_target,
        std::vector<MediaClientStream>& streams);

private:
    GStreamerMediaCaptureConfig capture_;
    MediaPlanConfig plan_;
    std::vector<MediaDestination> destinations_;
    bool defer_pipewire_video_ = false;
    std::unique_ptr<VirtualDisplay> virtual_display_;
    std::optional<GStreamerVideoFanout> video_fanout_;
    std::optional<GStreamerAudioFanout> audio_fanout_;
};

std::unique_ptr<MediaServer> make_gstreamer_media_server(const GStreamerMediaCaptureConfig& capture);

} // namespace archstreamer
