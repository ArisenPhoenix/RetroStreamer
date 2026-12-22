#include "host/video/gstreamer_media_server.hpp"

#include "common/addresses.hpp"

#include <iostream>
#include <stdexcept>
#include <utility>

namespace archstreamer {

GStreamerMediaServer::GStreamerMediaServer(GStreamerMediaCaptureConfig capture)
    : capture_(std::move(capture)) {
}

void GStreamerMediaServer::start(
    const MediaPlanConfig& plan,
    const std::vector<MediaDestination>& destinations,
    std::vector<MediaClientStream>& streams) {
    plan_ = plan;
    destinations_ = destinations;
    if (capture_.video) {
        virtual_display_ = make_virtual_display(capture_.display_backend);
        if (virtual_display_) {
            virtual_display_->start(capture_.virtual_display, capture_.video_resolution);
            if (capture_.verbose) {
                std::cout << "Virtual display backend=";
                switch (virtual_display_->backend()) {
                case VirtualDisplayBackend::Gamescope:
                    std::cout << "gamescope (PipeWire"
                              << (gamescope_headless_backend() ? ", headless" : ", nested window")
                              << ")";
                    break;
                case VirtualDisplayBackend::VirtualGL:
                    std::cout << "virtualgl (Xvfb + vglrun)";
                    break;
                case VirtualDisplayBackend::Xephyr:
                    std::cout << "xephyr on " << capture_.virtual_display;
                    break;
                case VirtualDisplayBackend::Xvfb:
                    std::cout << "xvfb on " << capture_.virtual_display;
                    break;
                case VirtualDisplayBackend::Desktop:
                    std::cout << "desktop (host capture)";
                    break;
                case VirtualDisplayBackend::None:
                    std::cout << "none";
                    break;
                }
                std::cout << '\n';
            }
        }

        defer_pipewire_video_ =
            virtual_display_ && virtual_display_->uses_pipewire_video();
        if (defer_pipewire_video_) {
            // Assign RTP URIs now; attach pipewiresrc after gamescope publishes its node.
            const auto requests = video_requests_from_media_destinations(plan, destinations);
            for (const auto& request : requests) {
                for (auto& media_stream : streams) {
                    if (media_stream.client_id == request.client_id) {
                        media_stream.endpoint.video_uri =
                            rtp_h264_uri(request.destination_host, request.port);
                    }
                }
            }
            if (capture_.verbose) {
                std::cout << "Video capture deferred until gamescope PipeWire node is ready.\n";
            }
        } else {
            video_fanout_.emplace();
            video_fanout_->set_nvenc_cuda_device_id(capture_.nvenc_cuda_device_id);
            const auto video_streams = video_fanout_->start(
                capture_.virtual_display,
                video_requests_from_media_destinations(plan, destinations),
                plan_.initial_video_settings);
            for (const auto& stream : video_streams) {
                for (auto& media_stream : streams) {
                    if (media_stream.client_id == stream.client_id) {
                        media_stream.endpoint.video_uri = stream.endpoint.video_uri;
                    }
                }
            }
        }
    }
    if (capture_.audio) {
        try {
            audio_fanout_.emplace();
            const auto audio_streams = audio_fanout_->start(
                capture_.audio_backend,
                capture_.audio_source,
                audio_requests_from_media_destinations(plan, destinations));
            for (const auto& stream : audio_streams) {
                for (auto& media_stream : streams) {
                    if (media_stream.client_id == stream.client_id) {
                        media_stream.endpoint.audio_uri = stream.endpoint.audio_uri;
                    }
                }
            }
        } catch (const std::exception& error) {
            audio_fanout_.reset();
            capture_.audio = false;
            std::cerr << "Warning: audio streaming disabled: " << error.what() << '\n';
        }
    }
}

bool GStreamerMediaServer::video_deferred() const {
    return defer_pipewire_video_ && !video();
}

void GStreamerMediaServer::start_pipewire_video(
    const GamescopePipeWireTarget& pipewire_target,
    std::vector<MediaClientStream>& streams) {
    if (!capture_.video || pipewire_target.path.empty()) {
        return;
    }
    if (video()) {
        video_fanout_->stop();
        video_fanout_.reset();
    }
    video_fanout_.emplace();
    video_fanout_->set_nvenc_cuda_device_id(capture_.nvenc_cuda_device_id);
    const auto video_streams = video_fanout_->start_pipewire(
        pipewire_target,
        video_requests_from_media_destinations(plan_, destinations_),
        plan_.initial_video_settings);
    for (const auto& stream : video_streams) {
        for (auto& media_stream : streams) {
            if (media_stream.client_id == stream.client_id) {
                media_stream.endpoint.video_uri = stream.endpoint.video_uri;
            }
        }
    }
    defer_pipewire_video_ = false;
}

MediaEndpoint GStreamerMediaServer::add_client(
    ClientId client_id,
    const std::string& destination_host,
    std::size_t media_index,
    bool wants_video,
    bool wants_audio) {
    auto endpoint = MediaEndpoint{};
    const auto destination = MediaDestination{client_id, destination_host};
    if (wants_video && capture_.video && video()) {
        const auto stream = video_fanout_->add(
            capture_.virtual_display,
            video_request_for_destination(plan_, destination, media_index),
            plan_.initial_video_settings);
        endpoint.video_uri = stream.endpoint.video_uri;
    }
    if (wants_audio && capture_.audio && audio()) {
        const auto stream = audio_fanout_->add(
            capture_.audio_backend,
            capture_.audio_source,
            audio_request_for_destination(plan_, destination, media_index));
        endpoint.audio_uri = stream.endpoint.audio_uri;
    }
    return endpoint;
}

void GStreamerMediaServer::remove_client(ClientId client_id) {
    if (video()) {
        video_fanout_->stop_client(client_id);
    }
    if (audio()) {
        audio_fanout_->stop_client(client_id);
    }
}

bool GStreamerMediaServer::reconfigure_shared_video(const VideoEncodeSettings& settings) {
    if (!video()) {
        return false;
    }
    plan_.initial_video_settings = settings;
    return video_fanout_->reconfigure_shared(settings);
}

bool GStreamerMediaServer::apply_video_branch_layout(
    const VideoEncodeSettings& trunk,
    const std::vector<std::pair<ClientId, VideoEncodeSettings>>& per_client) {
    if (!video()) {
        return false;
    }
    plan_.initial_video_settings = trunk;
    return video_fanout_->apply_branch_layout(trunk, per_client);
}

bool GStreamerMediaServer::consume_video_layout_rebuilt() {
    if (!video()) {
        return false;
    }
    return video_fanout_->consume_last_layout_rebuilt();
}

bool GStreamerMediaServer::restart_video_keeping_layout() {
    return video() && video_fanout_->restart_current_layout();
}

bool GStreamerMediaServer::recover_dead_video() {
    return video() && video_fanout_->recover_dead_pipeline();
}

bool GStreamerMediaServer::restart_shared_audio() {
    if (!audio()) {
        return false;
    }
    try {
        audio_fanout_->restart();
        return true;
    } catch (const std::exception& error) {
        std::cerr << "Shared audio restart failed: " << error.what() << '\n';
        return false;
    }
}

bool GStreamerMediaServer::complete_video_tier_cutover(
    ClientId client_id,
    std::string_view staging_video_uri) {
    if (!video()) {
        return false;
    }
    return video_fanout_->complete_tier_cutover(client_id, staging_video_uri);
}

void GStreamerMediaServer::abort_video_tier_cutover(ClientId client_id) {
    if (video()) {
        video_fanout_->abort_tier_cutover(client_id);
    }
}

bool GStreamerMediaServer::video_cutover_in_flight(ClientId client_id) const {
    return video() && video_fanout_->cutover_in_flight(client_id);
}

std::optional<std::string> GStreamerMediaServer::current_video_uri(ClientId client_id) const {
    if (!video()) {
        return std::nullopt;
    }
    return video_fanout_->current_video_uri(client_id);
}

std::optional<std::string> GStreamerMediaServer::begin_video_tier_cutover(
    ClientId client_id,
    const VideoEncodeSettings& settings) {
    if (!video()) {
        return std::nullopt;
    }
    return video_fanout_->begin_tier_cutover(client_id, settings);
}

void GStreamerMediaServer::stop() {
    if (audio()) {
        audio_fanout_->stop();
        audio_fanout_.reset();
    }
    if (video()) {
        video_fanout_->stop();
        video_fanout_.reset();
    }
    if (virtual_display_) {
        virtual_display_->stop();
        virtual_display_.reset();
    }
}

std::unique_ptr<MediaServer> make_gstreamer_media_server(const GStreamerMediaCaptureConfig& capture) {
    return std::make_unique<GStreamerMediaServer>(capture);
}

} // namespace archstreamer