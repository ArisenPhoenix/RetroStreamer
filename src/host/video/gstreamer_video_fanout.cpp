#include "host/video/gstreamer_video_fanout.hpp"

#include "common/addresses.hpp"
#include "common/platform/paths.hpp"
#include "common/platform/process_utils.hpp"
#include "host/video/rtp_frame_pace_debug.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace archstreamer {
namespace {

bool same_sink_list(
    std::vector<std::pair<std::string, std::uint16_t>> left,
    std::vector<std::pair<std::string, std::uint16_t>> right) {
    std::sort(left.begin(), left.end());
    std::sort(right.begin(), right.end());
    return left == right;
}

} // namespace

GStreamerVideoFanout::~GStreamerVideoFanout() {
    stop();
}

GStreamerVideoFanout::Destination* GStreamerVideoFanout::find_destination(ClientId client_id) {
    for (auto& destination : destinations_) {
        if (destination.client_id == client_id) {
            return &destination;
        }
    }
    return nullptr;
}

const GStreamerVideoFanout::Destination* GStreamerVideoFanout::find_destination(
    ClientId client_id) const {
    for (const auto& destination : destinations_) {
        if (destination.client_id == client_id) {
            return &destination;
        }
    }
    return nullptr;
}

std::string GStreamerVideoFanout::staging_encode_log_path() {
    const auto directory = std::filesystem::path{archstreamer_cache_directory()};
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    return (directory / "gst-video-staging-encode.log").string();
}

std::vector<MediaClientStream> GStreamerVideoFanout::start(
    const std::string& display,
    const std::vector<MediaStreamRequest>& destinations,
    const VideoEncodeSettings& initial_settings) {
    if (!destinations_.empty() || shared_pipeline_running()) {
        throw std::runtime_error("video fanout is already running");
    }

    source_kind_ = SourceKind::X11;
    display_ = display;
    pipewire_target_ = {};
    auto streams = std::vector<MediaClientStream>{};
    streams.reserve(destinations.size());
    for (const auto& destination : destinations) {
        Destination slot{};
        slot.client_id = destination.client_id;
        slot.host = destination.destination_host;
        slot.base_port = destination.port;
        slot.port = destination.port;
        slot.settings = initial_settings.bitrate_kbps == 0
            ? video_encode_settings(MediaStreamSize::P720, MediaQualityTier::Medium)
            : initial_settings;
        destinations_.push_back(std::move(slot));
        streams.push_back(MediaClientStream{
            destination.client_id,
            destination.destination_host,
            MediaEndpoint{rtp_h264_uri(destination.destination_host, destination.port), ""},
        });
    }
    if (!destinations_.empty()) {
        restart_pipeline();
    }
    return streams;
}

std::vector<MediaClientStream> GStreamerVideoFanout::start_pipewire(
    const GamescopePipeWireTarget& pipewire_target,
    const std::vector<MediaStreamRequest>& destinations,
    const VideoEncodeSettings& initial_settings) {
    if (!destinations_.empty() || shared_pipeline_running()) {
        throw std::runtime_error("video fanout is already running");
    }

    source_kind_ = SourceKind::PipeWire;
    display_.clear();
    pipewire_target_ = pipewire_target;
    auto streams = std::vector<MediaClientStream>{};
    streams.reserve(destinations.size());
    for (const auto& destination : destinations) {
        Destination slot{};
        slot.client_id = destination.client_id;
        slot.host = destination.destination_host;
        slot.base_port = destination.port;
        slot.port = destination.port;
        slot.settings = initial_settings.bitrate_kbps == 0
            ? video_encode_settings(MediaStreamSize::P720, MediaQualityTier::Medium)
            : initial_settings;
        destinations_.push_back(std::move(slot));
        streams.push_back(MediaClientStream{
            destination.client_id,
            destination.destination_host,
            MediaEndpoint{rtp_h264_uri(destination.destination_host, destination.port), ""},
        });
    }
    if (!destinations_.empty()) {
        restart_pipeline();
    }
    return streams;
}

MediaClientStream GStreamerVideoFanout::add(
    const std::string& display,
    const MediaStreamRequest& destination,
    const VideoEncodeSettings& settings) {
    display_ = display;
    stop_client(destination.client_id);

    Destination slot{};
    slot.client_id = destination.client_id;
    slot.host = destination.destination_host;
    slot.base_port = destination.port;
    slot.port = destination.port;
    slot.settings = settings.bitrate_kbps == 0
        ? video_encode_settings(MediaStreamSize::P720, MediaQualityTier::Medium)
        : settings;
    destinations_.push_back(std::move(slot));
    restart_pipeline();

    return MediaClientStream{
        destination.client_id,
        destination.destination_host,
        MediaEndpoint{rtp_h264_uri(destination.destination_host, destination.port), ""},
    };
}

bool GStreamerVideoFanout::reconfigure_shared(const VideoEncodeSettings& settings) {
    if (destinations_.empty()) {
        return false;
    }
    if (source_kind_ == SourceKind::X11 && display_.empty()) {
        return false;
    }
    if (source_kind_ == SourceKind::PipeWire && pipewire_target_.path.empty()) {
        return false;
    }

    bool already_configured = shared_pipeline_running();
    for (const auto& destination : destinations_) {
        if (destination.staging_active ||
            pipeline_running(destination.dedicated) ||
            destination.port != destination.base_port ||
            destination.settings != settings) {
            already_configured = false;
            break;
        }
    }
    if (already_configured) {
        return true;
    }

    for (auto& destination : destinations_) {
        if (destination.staging_active) {
            stop_pipeline(destination.staging);
            if (destination.staging_port != 0) {
                terminate_gst_multiudpsink_on_port(destination.staging_port);
                rtp_frame_pace_debug::stop_tee(destination.staging_port);
            }
            destination.staging_active = false;
            destination.staging_port = 0;
        }
        stop_pipeline(destination.dedicated);
        if (destination.port != destination.base_port) {
            rtp_frame_pace_debug::stop_tee(destination.port);
            destination.port = destination.base_port;
        }
        destination.settings = settings;
    }

    stop_sample_pipelines();
    restart_pipeline();
    const bool ok = shared_pipeline_running();
    if (ok) {
        std::cout
            << "Shared video reconfigured -> "
            << media_stream_size_name(media_stream_size_for_settings(settings))
            << "/" << media_quality_tier_name(media_quality_tier_for_settings(settings))
            << " (" << settings.bitrate_kbps << " kbps, "
            << static_cast<int>(settings.framerate) << " fps";
        if (settings.width > 0 && settings.height > 0) {
            std::cout << ", " << settings.width << "x" << settings.height;
        }
        std::cout
            << ", queue=" << static_cast<int>(settings.queue_buffers)
            << ", nvenc=" << (settings.nvenc_high_quality ? "hq" : "hp")
            << ", clients=" << destinations_.size() << ")\n";
    } else {
        std::cerr << "Shared video reconfigure failed to start pipeline\n";
    }
    return ok;
}

bool GStreamerVideoFanout::restart_current_layout() {
    if (destinations_.empty()) {
        return false;
    }
    if (source_kind_ == SourceKind::X11 && display_.empty()) {
        return false;
    }
    if (source_kind_ == SourceKind::PipeWire && pipewire_target_.path.empty()) {
        return false;
    }
    for (auto& destination : destinations_) {
        if (destination.staging_active) {
            stop_pipeline(destination.staging);
            if (destination.staging_port != 0) {
                terminate_gst_multiudpsink_on_port(destination.staging_port);
                rtp_frame_pace_debug::stop_tee(destination.staging_port);
            }
            destination.staging_active = false;
            destination.staging_port = 0;
        }
        stop_pipeline(destination.dedicated);
        if (destination.port != destination.base_port) {
            rtp_frame_pace_debug::stop_tee(destination.port);
            destination.port = destination.base_port;
        }
    }
    stop_sample_pipelines();
    restart_pipeline();
    const bool ok = shared_pipeline_running();
    if (ok) {
        std::cout << "Shared video restarted on its current layout (clients="
                  << destinations_.size() << ")\n";
    } else {
        std::cerr << "Shared video restart on current layout failed to start pipeline\n";
    }
    return ok;
}

bool GStreamerVideoFanout::apply_branch_layout(
    const VideoEncodeSettings& trunk,
    const std::vector<std::pair<ClientId, VideoEncodeSettings>>& per_client) {
    if (destinations_.empty()) {
        return false;
    }
    if (source_kind_ == SourceKind::X11 && display_.empty()) {
        return false;
    }
    if (source_kind_ == SourceKind::PipeWire && pipewire_target_.path.empty()) {
        return false;
    }

    bool already_configured = shared_pipeline_running();
    for (const auto& destination : destinations_) {
        auto expected = trunk;
        for (const auto& [client_id, settings] : per_client) {
            if (client_id == destination.client_id) {
                expected = settings;
                break;
            }
        }
        if (destination.staging_active ||
            pipeline_running(destination.dedicated) ||
            destination.port != destination.base_port ||
            destination.settings != expected) {
            already_configured = false;
            break;
        }
    }
    if (already_configured) {
        last_layout_rebuilt_ = false;
        return true;
    }

    for (auto& destination : destinations_) {
        if (destination.staging_active) {
            stop_pipeline(destination.staging);
            if (destination.staging_port != 0) {
                terminate_gst_multiudpsink_on_port(destination.staging_port);
                rtp_frame_pace_debug::stop_tee(destination.staging_port);
            }
            destination.staging_active = false;
            destination.staging_port = 0;
        }
        stop_pipeline(destination.dedicated);
        if (destination.port != destination.base_port) {
            rtp_frame_pace_debug::stop_tee(destination.port);
            destination.port = destination.base_port;
        }
        destination.settings = trunk;
    }

    for (const auto& [client_id, settings] : per_client) {
        if (Destination* slot = find_destination(client_id); slot != nullptr) {
            slot->settings = settings;
        }
    }

    apply_encode_tree(trunk);
    const bool ok = shared_pipeline_running();
    last_layout_rebuilt_ = ok;
    if (ok) {
        std::cout << "Video branch layout applied (trunk "
                  << trunk.bitrate_kbps << "kbps/"
                  << static_cast<int>(trunk.framerate) << "fps";
        if (trunk.width > 0 && trunk.height > 0) {
            std::cout << "/" << trunk.width << "x" << trunk.height;
        }
        std::cout << ", clients=" << destinations_.size() << ")\n";
    } else {
        std::cerr << "Video branch layout failed to start pipeline\n";
    }
    return ok;
}

std::optional<std::string> GStreamerVideoFanout::begin_tier_cutover(
    ClientId client_id,
    const VideoEncodeSettings& settings) {
    Destination* slot = find_destination(client_id);
    if (slot == nullptr) {
        return std::nullopt;
    }
    if (source_kind_ == SourceKind::X11 && display_.empty()) {
        return std::nullopt;
    }
    if (source_kind_ == SourceKind::PipeWire && pipewire_target_.path.empty()) {
        return std::nullopt;
    }

    if (slot->staging_active) {
        stop_pipeline(slot->staging);
        if (slot->staging_port != 0) {
            terminate_gst_multiudpsink_on_port(slot->staging_port);
            rtp_frame_pace_debug::stop_tee(slot->staging_port);
        }
        slot->staging_active = false;
        slot->staging_port = 0;
    }

    auto staging_port = static_cast<std::uint16_t>(slot->base_port + StagingPortOffset);
    if (staging_port == slot->port) {
        staging_port = static_cast<std::uint16_t>(slot->base_port + AlternateStagingPortOffset);
    }
    if (staging_port == slot->port || staging_port == slot->base_port) {
        std::cerr
            << "Video staging could not find a free alternate port for client "
            << static_cast<int>(client_id) << '\n';
        return std::nullopt;
    }
    terminate_gst_multiudpsink_on_port(staging_port);
    rtp_frame_pace_debug::stop_tee(staging_port);
    if (!gst_element_available("multiudpsink")) {
        throw std::runtime_error("multiudpsink is required for video staging (gst-plugins-good)");
    }
    if (source_kind_ == SourceKind::PipeWire && !gst_element_available("pipewiresrc")) {
        throw std::runtime_error("pipewiresrc is required for gamescope video staging");
    }
    const SharedVideoSource source{
        source_kind_ == SourceKind::PipeWire
            ? SharedVideoSource::Kind::PipeWire
            : SharedVideoSource::Kind::X11,
        source_kind_ == SourceKind::PipeWire ? pipewire_target_.path : display_,
        source_kind_ == SourceKind::PipeWire ? pipewire_target_.target_object : std::string{},
    };
    const auto branch = SharedVideoBranch{settings, {{slot->host, staging_port}}};
    try {
        slot->staging = start_video_pipeline_with_fallback(
            source,
            {branch},
            nvenc_cuda_device_id_,
            encoder_index_,
            VideoPipelineUse::Staging,
            staging_encode_log_path());
    } catch (const std::exception& ex) {
        std::cerr
            << "Video staging failed for client " << static_cast<int>(client_id)
            << ": " << ex.what() << '\n';
        slot->staging.reset();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (!pipeline_running(slot->staging)) {
        slot->staging.reset();
        slot->staging_port = 0;
        return std::nullopt;
    }

    slot->staging_active = true;
    slot->staging_port = staging_port;
    slot->staging_settings = settings;
    slot->staging_started = std::chrono::steady_clock::now();
    std::cerr
        << "Video staging started for client " << static_cast<int>(client_id)
        << " -> " << slot->host << ":" << staging_port << '\n';
    return rtp_h264_uri(slot->host, staging_port);
}

bool GStreamerVideoFanout::complete_tier_cutover(ClientId client_id, std::string_view video_uri) {
    Destination* slot = find_destination(client_id);
    if (slot == nullptr || !slot->staging_active || slot->staging_port == 0) {
        return false;
    }
    const auto expected = rtp_h264_uri(slot->host, slot->staging_port);
    if (video_uri != expected) {
        std::cerr
            << "Video staging URI mismatch for client " << static_cast<int>(client_id)
            << ": got \"" << video_uri << "\", expected \"" << expected << "\"\n";
        return false;
    }

    stop_pipeline(slot->dedicated);
    if (slot->port != slot->base_port) {
        rtp_frame_pace_debug::stop_tee(slot->port);
    }
    slot->dedicated = std::move(slot->staging);
    slot->port = slot->staging_port;
    slot->settings = slot->staging_settings;
    slot->staging_active = false;
    slot->staging_port = 0;
    slot->staging_started = {};
    std::cerr
        << "Video staging promoted for client " << static_cast<int>(client_id)
        << " on port " << slot->port << '\n';

    bool any_shared = false;
    for (const auto& destination : destinations_) {
        if (!pipeline_running(destination.dedicated)) {
            any_shared = true;
            break;
        }
    }
    if (!any_shared) {
        stop_shared_pipeline();
    } else {
        restart_pipeline();
    }
    return true;
}

void GStreamerVideoFanout::abort_tier_cutover(ClientId client_id) {
    Destination* slot = find_destination(client_id);
    if (slot == nullptr || !slot->staging_active) {
        return;
    }
    stop_pipeline(slot->staging);
    if (slot->staging_port != 0) {
        terminate_gst_multiudpsink_on_port(slot->staging_port);
        rtp_frame_pace_debug::stop_tee(slot->staging_port);
    }
    slot->staging_active = false;
    slot->staging_port = 0;
    std::cerr << "Video cutover aborted for client " << static_cast<int>(client_id) << '\n';
}

bool GStreamerVideoFanout::cutover_in_flight(ClientId client_id) const {
    const Destination* slot = find_destination(client_id);
    return slot != nullptr && slot->staging_active;
}

std::optional<std::string> GStreamerVideoFanout::current_video_uri(ClientId client_id) const {
    const Destination* slot = find_destination(client_id);
    if (slot == nullptr || slot->port == 0 || slot->host.empty()) {
        return std::nullopt;
    }
    return rtp_h264_uri(slot->host, slot->port);
}

void GStreamerVideoFanout::stop() {
    for (auto& destination : destinations_) {
        if (destination.staging_active) {
            stop_pipeline(destination.staging);
            destination.staging_active = false;
            if (destination.staging_port != 0) {
                rtp_frame_pace_debug::stop_tee(destination.staging_port);
            }
        }
        stop_pipeline(destination.dedicated);
        rtp_frame_pace_debug::stop_tee(destination.port);
        rtp_frame_pace_debug::stop_tee(destination.base_port);
    }
    stop_sample_pipelines();
    stop_shared_pipeline();
    destinations_.clear();
    display_.clear();
    trunk_clients_.clear();
    rtp_frame_pace_debug::stop_all();
}

void GStreamerVideoFanout::stop_client(ClientId client_id) {
    Destination* slot = find_destination(client_id);
    if (slot == nullptr) {
        return;
    }
    const bool was_on_shared_tee = !pipeline_running(slot->dedicated);
    if (slot->staging_active) {
        abort_tier_cutover(client_id);
    }
    rtp_frame_pace_debug::stop_tee(slot->port);
    rtp_frame_pace_debug::stop_tee(slot->base_port);
    stop_pipeline(slot->dedicated);
    destinations_.erase(
        std::remove_if(
            destinations_.begin(),
            destinations_.end(),
            [client_id](const Destination& destination) {
                return destination.client_id == client_id;
            }),
        destinations_.end());
    if (was_on_shared_tee) {
        if (destinations_.empty()) {
            stop_sample_pipelines();
            stop_shared_pipeline();
            trunk_clients_.clear();
            return;
        }
        // Only rebuild shared tee when the removed client was on it.
        bool any_shared = false;
        for (const auto& destination : destinations_) {
            if (!pipeline_running(destination.dedicated)) {
                any_shared = true;
                break;
            }
        }
        if (any_shared) {
            restart_pipeline();
        } else {
            stop_shared_pipeline();
        }
    }
}

void GStreamerVideoFanout::stop_sample_pipelines() {
    for (auto& sample : sample_encodes_) {
        stop_pipeline(sample.pipeline);
    }
    sample_encodes_.clear();
}

void GStreamerVideoFanout::stop_shared_pipeline() {
    stop_pipeline(shared_pipeline_);
}

bool GStreamerVideoFanout::consume_last_layout_rebuilt() {
    return std::exchange(last_layout_rebuilt_, true);
}

bool GStreamerVideoFanout::shared_pipeline_running() const {
    return shared_pipeline_ != nullptr && shared_pipeline_->running();
}

bool GStreamerVideoFanout::recover_dead_pipeline() {
    // X11 only: our Xvfb outlives the encoder. A dead PipeWire source usually means
    // gamescope exited, and the session loop is about to notice that itself.
    if (source_kind_ != SourceKind::X11 || display_.empty() || shared_pipeline_running()) {
        return false;
    }
    const bool needs_shared = std::any_of(
        destinations_.begin(), destinations_.end(), [](const Destination& destination) {
            return !pipeline_running(destination.dedicated);
        });
    const auto now = std::chrono::steady_clock::now();
    if (!needs_shared || failed_recoveries_ >= MaxFailedRecoveries || now < next_recovery_) {
        return false;
    }
    next_recovery_ = now + RecoveryInterval;

    const auto last_candidate = video_encoder_candidate_count(nvenc_cuda_device_id_) - 1;
    encoder_index_ = std::min(encoder_index_ + 1, last_candidate);
    std::cerr << "Video pipeline died mid-session; restarting it on the fallback encoder\n";
    try {
        restart_pipeline();
    } catch (const std::exception& error) {
        ++failed_recoveries_;
        std::cerr << "Video pipeline recovery failed: " << error.what() << '\n';
        return false;
    }
    failed_recoveries_ = 0;
    return shared_pipeline_running();
}

void GStreamerVideoFanout::restart_pipeline() {
    std::vector<SharedVideoBranch> branches;
    for (const auto& destination : destinations_) {
        if (pipeline_running(destination.dedicated)) {
            continue;
        }
        const auto client = std::make_pair(destination.host, destination.port);
        bool merged = false;
        for (auto& branch : branches) {
            if (branch.settings == destination.settings) {
                branch.clients.push_back(client);
                merged = true;
                break;
            }
        }
        if (!merged) {
            branches.push_back(SharedVideoBranch{destination.settings, {client}});
        }
    }
    if (branches.empty()) {
        stop_sample_pipelines();
        stop_shared_pipeline();
        trunk_clients_.clear();
        return;
    }
    VideoEncodeSettings trunk = branches.front().settings;
    for (const auto& branch : branches) {
        trunk = dominate_video_encode_settings(trunk, branch.settings);
    }
    apply_encode_tree(trunk);
}

void GStreamerVideoFanout::apply_encode_tree(const VideoEncodeSettings& trunk) {
    std::vector<SharedVideoBranch> branches;
    for (const auto& destination : destinations_) {
        if (pipeline_running(destination.dedicated)) {
            continue;
        }
        const auto client = std::make_pair(destination.host, destination.port);
        bool merged = false;
        for (auto& branch : branches) {
            if (branch.settings == destination.settings) {
                branch.clients.push_back(client);
                merged = true;
                break;
            }
        }
        if (!merged) {
            branches.push_back(SharedVideoBranch{destination.settings, {client}});
        }
    }
    if (branches.empty()) {
        stop_sample_pipelines();
        stop_shared_pipeline();
        trunk_clients_.clear();
        return;
    }

    SharedVideoBranch trunk_branch{trunk, {}};
    std::vector<SharedVideoBranch> samples;
    for (const auto& branch : branches) {
        if (branch.settings == trunk) {
            for (const auto& client : branch.clients) {
                trunk_branch.clients.push_back(client);
            }
        } else {
            samples.push_back(branch);
        }
    }
    if (trunk_branch.clients.empty()) {
        trunk_branch = branches.front();
        samples.clear();
        for (std::size_t i = 1; i < branches.size(); ++i) {
            samples.push_back(branches[i]);
        }
    }

    const auto restart_started = std::chrono::steady_clock::now();
    auto log_restart_step = [&](std::string_view step) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - restart_started);
        std::cout << "Video pipeline restart +" << elapsed.count() << "ms: " << step << '\n';
    };

    if (source_kind_ == SourceKind::X11 && display_.empty()) {
        return;
    }
    if (source_kind_ == SourceKind::PipeWire && pipewire_target_.path.empty()) {
        return;
    }
    if (!gst_element_available("multiudpsink")) {
        throw std::runtime_error("multiudpsink is required for video ladder fanout (gst-plugins-good)");
    }
    log_restart_step("multiudpsink available");
    if (source_kind_ == SourceKind::PipeWire && !gst_element_available("pipewiresrc")) {
        throw std::runtime_error("pipewiresrc is required for gamescope video capture (gst-plugin-pipewire)");
    }
    if (source_kind_ == SourceKind::PipeWire) {
        log_restart_step("pipewiresrc available");
        configure_managed_pipewire_environment();
        log_restart_step("pipewire environment configured");
    }

    const SharedVideoSource source{
        source_kind_ == SourceKind::PipeWire
            ? SharedVideoSource::Kind::PipeWire
            : SharedVideoSource::Kind::X11,
        source_kind_ == SourceKind::PipeWire ? pipewire_target_.path : display_,
        source_kind_ == SourceKind::PipeWire ? pipewire_target_.target_object : std::string{},
    };

    std::vector<SharedVideoBranch> graph_branches;
    graph_branches.push_back(trunk_branch);
    for (const auto& sample : samples) {
        graph_branches.push_back(sample);
    }

    bool samples_unchanged = sample_encodes_.size() == samples.size();
    if (samples_unchanged) {
        for (const auto& wanted : samples) {
            bool found = false;
            for (const auto& existing : sample_encodes_) {
                if (existing.settings == wanted.settings &&
                    same_sink_list(existing.clients, wanted.clients)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                samples_unchanged = false;
                break;
            }
        }
    }

    const bool graph_unchanged =
        shared_pipeline_running() &&
        trunk_settings_ == trunk_branch.settings &&
        same_sink_list(trunk_clients_, trunk_branch.clients) &&
        samples_unchanged;
    if (!graph_unchanged) {
        for (const auto& branch : graph_branches) {
            for (const auto& [host, port] : branch.clients) {
                (void)host;
                terminate_gst_multiudpsink_on_port(port);
            }
        }
        stop_sample_pipelines();
        stop_shared_pipeline();
        shared_pipeline_ = start_video_pipeline_with_fallback(
            source,
            graph_branches,
            nvenc_cuda_device_id_,
            encoder_index_,
            VideoPipelineUse::Shared);
        trunk_settings_ = trunk_branch.settings;
        trunk_clients_ = trunk_branch.clients;
        sample_encodes_.clear();
        for (const auto& sample : samples) {
            SampleEncode slot;
            slot.settings = sample.settings;
            slot.clients = sample.clients;
            sample_encodes_.push_back(std::move(slot));
        }
        log_restart_step(
            samples.empty() ? "trunk encode started" : "trunk+sample tee started");
    } else {
        log_restart_step("trunk encode unchanged");
    }

    std::cout
        << "Video encode tree: trunk "
        << trunk_branch.settings.bitrate_kbps << "kbps/"
        << static_cast<int>(trunk_branch.settings.framerate) << "fps";
    if (trunk_branch.settings.width > 0 && trunk_branch.settings.height > 0) {
        std::cout
            << "/" << trunk_branch.settings.width << "x" << trunk_branch.settings.height;
    }
    std::cout
        << " clients=" << trunk_branch.clients.size()
        << " samples=" << sample_encodes_.size()
        << " capture=single-tee\n";
}

} // namespace archstreamer
