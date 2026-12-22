#include "host/session/session_video_controller.hpp"

#include "common/serialization.hpp"
#include "host/client/client_stream_policy.hpp"
#include "host/client/stream_adaptation.hpp"

#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace archstreamer {
namespace {

// Media is still settling; loss and frame counts say little yet.
constexpr auto kStartupGrace = std::chrono::seconds(15);
constexpr auto kMinReconfigureInterval = std::chrono::seconds(5);
// After cutover promote the remote may briefly report 0 decoded frames until IDR.
constexpr auto kPostReconfigureGrace = std::chrono::seconds(12);
// The client only ACKs after proving the staging port really carries video, so
// this has to cover probe startup plus a couple of seconds of confirmed frames.
constexpr auto kVideoCutoverTimeout = std::chrono::seconds(12);
// After a failed High stay, wait before retrying — High is heavier on Wi‑Fi.
constexpr auto kHighTierFailureCooldown = std::chrono::seconds(180);
constexpr std::uint8_t kBadHealthThreshold = 3;
// Demote from High only after a longer bad streak; brief decode stalls are common at 60fps.
constexpr std::uint8_t kBadHealthThresholdFromHigh = 6;
constexpr std::uint8_t kGoodHealthThreshold = 10;           // Low → Medium (~10s)
constexpr std::uint8_t kGoodHealthThresholdForHigh = 45;    // Medium → Med-High (~45s)
constexpr std::uint16_t kHighLossPermille = 100;
// Require sustained decode rate before climbing (heartbeats are ~1 Hz).
constexpr std::uint16_t kMinFramesForStepUp = 8;
constexpr std::uint16_t kMinFramesForHighStepUp = 20;
// Hard restart is a last-resort fallback. Brief Chromecast decoder blanks often
// report frames=0 while RTP is still flowing (low loss) — do not thrash shared
// media for those. High loss means the pipe looks dead; allow a faster recovery.
constexpr std::uint8_t kDeadPipeHighLossStallThreshold = 8;
constexpr std::uint8_t kDeadPipeLowLossStallThreshold = 25;
constexpr std::uint8_t kTvInitialVideoReadyHeartbeats = 2;
// After promote/reconfigure, zero frames are expected until the new IDR lands.
constexpr auto kPostReconfigureStallGrace = std::chrono::seconds(12);
// Only watch for a never-recovered cutover — not two minutes of idle hiccups.
constexpr auto kPostReconfigureStallWindow = std::chrono::seconds(45);
constexpr auto kVideoStallRestartInterval = std::chrono::seconds(30);
constexpr std::uint8_t kMaxUnhelpedStallRestarts = 2;
constexpr auto kDecodePressureLogInterval = std::chrono::seconds(5);
constexpr std::uint16_t kTvDecodePressureP95Ms = 200;
// Auto must not walk into High/Very-High: each step still costs a dual-stream
// cutover. 1080p60@12–25 Mbps also overloads many Wi‑Fi clients. Players can
// still pick High/Very-High explicitly in the client UI.
constexpr MediaQualityTier kAutoMaxTier = MediaQualityTier::MediumHigh;

std::string stream_request_log_string(const StreamRequest& request) {
    std::ostringstream out;
    out << media_stream_size_name(request.size)
        << "/" << media_quality_tier_name(request.tier)
        << "/" << media_stream_bitrate_name(request.bitrate)
        << "/" << media_stream_feel_name(request.feel)
        << "/" << media_stream_fps_name(request.fps);
    return out.str();
}

void log_stream_request_resolution(
    const SessionClientConnection& client,
    std::string_view label,
    const StreamRequest& requested,
    const StreamRequestResolution& resolution) {
    if (!resolution.limited_by_metrics ||
        resolution.reason.empty() ||
        resolution.reason.find("hold current") != std::string_view::npos) {
        return;
    }
    std::cerr
        << "Stream request resolved for " << label
        << " device=" << client_device_class_name(client.hello.device.device_class)
        << " perf=" << client_performance_class_name(client.hello.device.performance_class)
        << " requested=" << stream_request_log_string(requested)
        << " effective=" << stream_request_log_string(resolution.request)
        << ": " << resolution.reason << '\n';
}

void sync_applied_to_session(SessionClientConnection& client, const SessionPlan& plan) {
    client.stream_preferences.applied_size = plan.stream.video_size;
    client.stream_preferences.applied_tier = plan.stream.video_tier;
    client.stream_preferences.applied_feel = plan.stream.video_feel;
    client.stream_preferences.applied_bitrate = plan.stream.video_bitrate;
    client.stream_preferences.applied_fps = plan.stream.video_fps;
}

void sync_all_applied_to_session(SessionPlan& plan) {
    for (auto& client : plan.clients) {
        if (client.lifecycle.connection_state != SessionConnectionState::Connected) {
            continue;
        }
        sync_applied_to_session(client, plan);
    }
}

void sync_applied_from_branch_decision(
    SessionClientConnection& client,
    const StreamBranchDecision& decision,
    const SessionPlan& plan) {
    if (decision.action == StreamBranchAction::TakeTrunk) {
        sync_applied_to_session(client, plan);
        return;
    }
    client.stream_preferences.applied_size = media_stream_size_for_settings(decision.settings);
    client.stream_preferences.applied_tier = media_quality_tier_for_settings(decision.settings);
    client.stream_preferences.applied_feel = media_stream_feel_for_settings(decision.settings);
    client.stream_preferences.applied_bitrate = media_stream_bitrate_for_settings(decision.settings);
    client.stream_preferences.applied_fps = media_stream_fps_for_framerate(decision.settings.framerate);
}

/** One client on one trunk stream: its warm staging encode can simply be promoted. */
bool fanout_is_trunk_only_promote(const StreamFanoutPlan& fanout) {
    return fanout.streams.size() == 1 &&
        fanout.streams.front().is_trunk &&
        fanout.branches.size() == 1 &&
        fanout.branches.front().action == StreamBranchAction::TakeTrunk;
}

void sync_all_applied_from_fanout(SessionPlan& plan, const StreamFanoutPlan& fanout) {
    for (const auto& decision : fanout.branches) {
        for (auto& client : plan.clients) {
            if (client.info.client_id != decision.client_id ||
                client.lifecycle.connection_state != SessionConnectionState::Connected) {
                continue;
            }
            sync_applied_from_branch_decision(client, decision, plan);
            break;
        }
    }
}

void log_stream_fanout_plan(const StreamFanoutPlan& fanout, std::string_view reason) {
    if (fanout.trunk_action == StreamPipelineAction::SyncToTrunk && !fanout.trunk_changes) {
        return;
    }
    std::cerr
        << "Stream fanout plan [" << stream_pipeline_action_name(fanout.trunk_action) << "]"
        << " trunk_changes=" << (fanout.trunk_changes ? "yes" : "no")
        << " streams=" << fanout.streams.size()
        << " branches=" << fanout.branches.size()
        << " reason=" << reason << '\n';
    for (const auto& stream : fanout.streams) {
        std::cerr
            << "  stream " << (stream.is_trunk ? "trunk" : "sample")
            << " owner=" << static_cast<int>(stream.owner_client_id)
            << " members=" << stream.member_client_ids.size()
            << " @" << stream.settings.bitrate_kbps << "kbps/"
            << static_cast<int>(stream.settings.framerate) << "fps";
        if (stream.settings.width > 0 && stream.settings.height > 0) {
            std::cerr << "/" << stream.settings.width << "x" << stream.settings.height;
        }
        std::cerr << '\n';
        for (const auto& step : migrations_for_stream(stream)) {
            std::cerr
                << "    client " << static_cast<int>(step.client_id)
                << " -> " << stream_branch_action_name(step.action);
            if (step.action == StreamBranchAction::ReuseClient) {
                std::cerr << " (owner " << static_cast<int>(step.stream_owner_client_id) << ")";
            }
            std::cerr << '\n';
        }
    }
}

/** Forgets the replacement encode being warmed up, but not how often that failed. */
void clear_cutover(SessionClientConnection& client) {
    auto& cutover = client.video_cutover;
    cutover.pending_video_uri.reset();
    cutover.pending_tier.reset();
    cutover.pending_size.reset();
    cutover.pending_feel.reset();
    cutover.pending_bitrate.reset();
    cutover.pending_fps.reset();
    cutover.started = {};
}

} // namespace

SessionVideoController::SessionVideoController(
    SessionPlan& plan,
    MediaServer& media_server,
    CaptureSize capture,
    std::chrono::steady_clock::time_point started_at)
    : plan_(plan),
      media_server_(media_server),
      capture_(capture),
      started_at_(started_at) {
    configure_initial_session_video(plan_, capture_.width, capture_.height);
    for (auto& client : plan_.clients) {
        client.stream_preferences.wanted_tier = MediaQualityTier::Auto;
        client.stream_preferences.wanted_size = MediaStreamSize::Auto;
        client.stream_preferences.wanted_feel = MediaStreamFeel::LowLatency;
        client.stream_preferences.wanted_bitrate = MediaStreamBitrate::Auto;
        sync_applied_to_session(client, plan_);
    }
}

void SessionVideoController::record_heartbeat(
    SessionClientConnection& client,
    const ViewerHeartbeat& heartbeat) {
    const auto now = std::chrono::steady_clock::now();
    client.stream_preferences.wanted_tier = heartbeat.wanted_tier;
    client.stream_preferences.wanted_size = heartbeat.wanted_size;
    client.stream_preferences.wanted_feel = heartbeat.wanted_feel;
    client.stream_preferences.wanted_bitrate = heartbeat.wanted_bitrate;
    client.stream_preferences.max_bitrate_kbps = heartbeat.max_bitrate_kbps;
    client.video_health.decode_queue_p95_ms = heartbeat.decode_queue_p95_ms;
    client.video_health.decode_queue_max_ms = heartbeat.decode_queue_max_ms;
    client.video_health.au_queue_p95_ms = heartbeat.au_queue_p95_ms;
    client.video_health.last_loss_permille = heartbeat.loss_permille;
    client.video_health.last_frames_decoded_delta = heartbeat.frames_decoded_delta;

    if (client_is_tv(client) &&
        client.video_health.decode_queue_p95_ms != ViewerHeartbeatLatencyUnknownMs &&
        client.video_health.decode_queue_p95_ms >= kTvDecodePressureP95Ms &&
        (client.video_health.last_decode_pressure_log.time_since_epoch().count() == 0 ||
         now - client.video_health.last_decode_pressure_log >= kDecodePressureLogInterval)) {
        client.video_health.last_decode_pressure_log = now;
        std::cerr
            << "TV decode pressure on " << session_client_label(client)
            << ": queue_p95=" << client.video_health.decode_queue_p95_ms
            << "ms queue_max=" << client.video_health.decode_queue_max_ms
            << "ms au_p95=" << client.video_health.au_queue_p95_ms << "ms\n";
    }
}

void SessionVideoController::adapt_to_heartbeat(
    SessionClientConnection& client,
    const ViewerHeartbeat& heartbeat) {
    const auto now = std::chrono::steady_clock::now();
    if (!client.hello.wants_video) {
        return;
    }

    if (heartbeat.frames_decoded_delta > 0) {
        if (client.video_health.positive_video_heartbeats < 255) {
            ++client.video_health.positive_video_heartbeats;
        }
        const auto ready_needed = client_is_tv(client)
            ? kTvInitialVideoReadyHeartbeats
            : static_cast<std::uint8_t>(1);
        if (!client.video_health.initial_video_settings_ready &&
            client.video_health.positive_video_heartbeats >= ready_needed) {
            client.video_health.initial_video_settings_ready = true;
            if (client.video_health.initial_video_settings_defer_logged) {
                std::cerr
                    << "Initial video ready for " << session_client_label(client)
                    << " (" << static_cast<int>(client.video_health.positive_video_heartbeats)
                    << " positive frame heartbeat(s)); stream settings may apply\n";
            }
        }
    }

    // Viewers only receive the session encode; never raise or Auto-ladder it.
    if (!client_is_seated_player(client)) {
        sync_applied_to_session(client, plan_);
        client.video_health.bad_health_streak = 0;
        client.video_health.good_health_streak = 0;
        return;
    }

    if (cutover_in_flight(client)) {
        return;
    }

    // Client resolves Auto size before send; omitted/legacy → keep applied size.
    MediaStreamSize resolved_size =
        heartbeat.wanted_size == MediaStreamSize::Auto
            ? client.stream_preferences.applied_size
            : heartbeat.wanted_size;
    MediaStreamFeel resolved_feel = heartbeat.wanted_feel;
    MediaStreamBitrate resolved_bitrate = heartbeat.wanted_bitrate;

    auto resolved_requested_tier = heartbeat.wanted_tier != MediaQualityTier::Auto
        ? select_video_tier(heartbeat.wanted_tier, client.stream_preferences.applied_tier, client.stream_preferences.max_bitrate_kbps)
        : client.stream_preferences.applied_tier;
    MediaStreamFps resolved_fps = effective_fps_cap_for(client);
    const auto current_request = stream_request_from_applied(client);
    const auto requested = StreamRequest{
        resolved_size,
        resolved_requested_tier,
        resolved_feel,
        resolved_bitrate,
        resolved_fps,
    };
    auto health = stream_health_metrics_from_heartbeat(heartbeat);
    // Handover / post-promote blanks and stale queue samples are not encode overload.
    const bool within_cutover_grace =
        cutover_in_flight(client) ||
        (client.video_health.last_video_reconfigure.time_since_epoch().count() != 0 &&
         now - client.video_health.last_video_reconfigure < kPostReconfigureGrace);
    if (within_cutover_grace) {
        health.decode_queue_p95_ms = ViewerHeartbeatLatencyUnknownMs;
        health.decode_queue_max_ms = ViewerHeartbeatLatencyUnknownMs;
        health.au_queue_p95_ms = ViewerHeartbeatLatencyUnknownMs;
        client.video_health.decode_pressure_streak = 0;
    }
    const auto resolution = resolve_stream_request_for_client(
        client,
        current_request,
        requested,
        health);
    // "hold current" can fire every heartbeat while mildly pressurized — only
    // log actual step-downs / caps so the host log stays readable.
    log_stream_request_resolution(client, session_client_label(client), requested, resolution);
    resolved_size = resolution.request.size;
    resolved_requested_tier = resolution.request.tier;
    resolved_feel = resolution.request.feel;
    resolved_bitrate = resolution.request.bitrate;
    resolved_fps = resolution.request.fps;
    if (recover_stalled_video_if_needed(client, heartbeat)) {
        return;
    }

    auto restage_reason = [&](
        MediaQualityTier tier,
        MediaStreamSize size,
        MediaStreamFeel feel,
        MediaStreamBitrate bitrate,
        MediaStreamFps fps) -> const char* {
        if (resolution.limited_by_metrics && !resolution.reason.empty()) {
            return resolution.reason.c_str();
        }
        const bool tier_changed = tier != client.stream_preferences.applied_tier;
        const bool size_changed = size != client.stream_preferences.applied_size;
        const bool feel_changed = feel != client.stream_preferences.applied_feel;
        const bool bitrate_changed = bitrate != client.stream_preferences.applied_bitrate;
        const bool fps_changed = fps != client.stream_preferences.applied_fps;
        if (fps_changed && !tier_changed && !size_changed && !feel_changed && !bitrate_changed) {
            return "host TV FPS cap";
        }
        if (feel_changed && !tier_changed && !size_changed && !bitrate_changed && !fps_changed) {
            return "client requested stream feel";
        }
        if (bitrate_changed && !tier_changed && !size_changed && !feel_changed && !fps_changed) {
            return "client requested bitrate";
        }
        if (size_changed && !tier_changed && !feel_changed && !bitrate_changed && !fps_changed) {
            return "client requested size";
        }
        if (tier_changed && !size_changed && !feel_changed && !bitrate_changed && !fps_changed) {
            return "client requested frame rate";
        }
        return "client requested size/quality";
    };

    if (heartbeat.wanted_tier != MediaQualityTier::Auto) {
        const auto resolved = resolved_requested_tier;
        if (resolved != client.stream_preferences.applied_tier ||
            resolved_size != client.stream_preferences.applied_size ||
            resolved_feel != client.stream_preferences.applied_feel ||
            resolved_bitrate != client.stream_preferences.applied_bitrate ||
            resolved_fps != client.stream_preferences.applied_fps) {
            apply_video_encode(
                client,
                StreamRequest{
                    resolved_size,
                    resolved,
                    resolved_feel,
                    resolved_bitrate,
                    resolved_fps,
                },
                restage_reason(resolved, resolved_size, resolved_feel, resolved_bitrate, resolved_fps));
        }
        if (!resolution.limited_by_metrics) {
            client.video_health.bad_health_streak = 0;
            client.video_health.good_health_streak = 0;
        }
        return;
    }

    // Size / feel / bitrate / fps can still change under Auto frame rate.
    if (resolved_size != client.stream_preferences.applied_size ||
        resolved_feel != client.stream_preferences.applied_feel ||
        resolved_bitrate != client.stream_preferences.applied_bitrate ||
        resolved_fps != client.stream_preferences.applied_fps) {
        apply_video_encode(
            client,
            StreamRequest{
                resolved_size,
                client.stream_preferences.applied_tier,
                resolved_feel,
                resolved_bitrate,
                resolved_fps,
            },
            restage_reason(
                client.stream_preferences.applied_tier, resolved_size, resolved_feel, resolved_bitrate, resolved_fps));
        return;
    }

    step_auto_quality(client, heartbeat, now);
}

void SessionVideoController::step_auto_quality(
    SessionClientConnection& client,
    const ViewerHeartbeat& heartbeat,
    std::chrono::steady_clock::time_point now) {
    const bool bitrate_fixed = heartbeat.wanted_bitrate != MediaStreamBitrate::Auto;
    const bool hard_loss = heartbeat.loss_permille >= kHighLossPermille;

    // Wait for media to settle before using best-effort loss/frame stats for Auto.
    if (now - started_at_ < kStartupGrace) {
        return;
    }
    if (client.video_health.last_video_reconfigure.time_since_epoch().count() != 0 &&
        now - client.video_health.last_video_reconfigure < kPostReconfigureGrace) {
        return;
    }

    // Auto ceiling: with fixed bitrate only climb Low/Medium/High; with Auto bitrate
    // keep the legacy combined ladder ceiling (MediumHigh).
    const MediaQualityTier auto_ceiling =
        bitrate_fixed ? MediaQualityTier::High : kAutoMaxTier;
    if (tier_above(client.stream_preferences.applied_tier, auto_ceiling)) {
        apply_video_encode(
            client,
            StreamRequest{
                client.stream_preferences.applied_size,
                auto_ceiling,
                client.stream_preferences.applied_feel,
                client.stream_preferences.applied_bitrate,
                client.stream_preferences.applied_fps,
            },
            bitrate_fixed ? "auto ceiling (frame rate)" : "auto ceiling (cap High/Very-High)");
        return;
    }

    if (hard_loss) {
        ++client.video_health.bad_health_streak;
        client.video_health.good_health_streak = 0;
        const auto bad_needed =
            (client.stream_preferences.applied_tier == MediaQualityTier::High ||
             client.stream_preferences.applied_tier == MediaQualityTier::MediumHigh ||
             client.stream_preferences.applied_tier == MediaQualityTier::VeryHigh)
                ? kBadHealthThresholdFromHigh
                : kBadHealthThreshold;
        if (client.video_health.bad_health_streak >= bad_needed) {
            const auto previous = client.stream_preferences.applied_tier;
            const auto next = bitrate_fixed
                ? step_framerate_tier_down(client.stream_preferences.applied_tier)
                : step_quality_tier_down(client.stream_preferences.applied_tier);
            if (next != client.stream_preferences.applied_tier) {
                apply_video_encode(
                    client,
                    StreamRequest{
                        client.stream_preferences.applied_size,
                        next,
                        client.stream_preferences.applied_feel,
                        client.stream_preferences.applied_bitrate,
                        client.stream_preferences.applied_fps,
                    },
                    "auto step-down (loss)");
                if (previous == MediaQualityTier::High ||
                    previous == MediaQualityTier::VeryHigh ||
                    previous == MediaQualityTier::MediumHigh) {
                    client.video_health.high_tier_cooldown_until = now + kHighTierFailureCooldown;
                }
            }
            client.video_health.bad_health_streak = 0;
        }
        return;
    }

    client.video_health.bad_health_streak = 0;
    const auto next = bitrate_fixed
        ? step_framerate_tier_up(client.stream_preferences.applied_tier)
        : step_quality_tier_up(client.stream_preferences.applied_tier);
    if (next == client.stream_preferences.applied_tier || tier_above(next, auto_ceiling)) {
        client.video_health.good_health_streak = 0;
        return;
    }

    const bool promoting_to_60fps =
        next == MediaQualityTier::MediumHigh ||
        next == MediaQualityTier::High ||
        next == MediaQualityTier::VeryHigh;
    const auto good_needed =
        promoting_to_60fps ? kGoodHealthThresholdForHigh : kGoodHealthThreshold;
    if (promoting_to_60fps && heartbeat.frames_decoded_delta == 0) {
        client.video_health.good_health_streak = 0;
        return;
    }
    if (heartbeat.frames_decoded_delta >= 2 &&
        heartbeat.frames_decoded_delta <
            (promoting_to_60fps ? kMinFramesForHighStepUp : kMinFramesForStepUp)) {
        client.video_health.good_health_streak = 0;
        return;
    }
    if (promoting_to_60fps &&
        client.video_health.high_tier_cooldown_until.time_since_epoch().count() != 0 &&
        now < client.video_health.high_tier_cooldown_until) {
        client.video_health.good_health_streak = 0;
        return;
    }

    ++client.video_health.good_health_streak;
    if (client.video_health.good_health_streak >= good_needed) {
        apply_video_encode(
            client,
            StreamRequest{
                client.stream_preferences.applied_size,
                next,
                client.stream_preferences.applied_feel,
                client.stream_preferences.applied_bitrate,
                client.stream_preferences.applied_fps,
            },
            "auto step-up (healthy)");
        client.video_health.good_health_streak = 0;
    }
}

bool SessionVideoController::recover_stalled_video_if_needed(
    SessionClientConnection& client,
    const ViewerHeartbeat& heartbeat) {
    if (heartbeat.frames_decoded_delta > 0) {
        client.video_health.video_zero_frame_streak = 0;
        client.video_health.unhelped_stall_restarts = 0;
        client.video_health.stall_restarts_given_up_logged = false;
        return false;
    }
    // Warm cutover / pending URI: zero frames on the old or new path are normal.
    if (!client_is_seated_player(client) ||
        !plan_.stream.video_configured ||
        emulator_paused_ ||
        cutover_in_flight(client)) {
        client.video_health.video_zero_frame_streak = 0;
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    // Right after promote/reconfigure the client may still report blanks while
    // the new encode starts (or while UI rebinds). Do not accumulate those.
    if (client.video_health.last_video_reconfigure.time_since_epoch().count() != 0 &&
        now - client.video_health.last_video_reconfigure < kPostReconfigureStallGrace) {
        client.video_health.video_zero_frame_streak = 0;
        return false;
    }

    if (client.video_health.video_zero_frame_streak < 255) {
        ++client.video_health.video_zero_frame_streak;
    }

    if (client.video_health.last_video_reconfigure.time_since_epoch().count() == 0) {
        return false;
    }
    const auto since_reconfigure = now - client.video_health.last_video_reconfigure;
    const bool in_reconfigure_recovery_window =
        since_reconfigure >= kPostReconfigureStallGrace &&
        since_reconfigure <= kPostReconfigureStallWindow;
    if (!in_reconfigure_recovery_window) {
        return false;
    }

    // Low loss + zero frames ≈ local decoder blank (packets still arriving).
    // High loss ≈ dead/broken pipe — recover sooner.
    const bool pipe_looks_dead = heartbeat.loss_permille >= kHighLossPermille;
    const auto restart_threshold = pipe_looks_dead
        ? kDeadPipeHighLossStallThreshold
        : kDeadPipeLowLossStallThreshold;
    if (client.video_health.video_zero_frame_streak < restart_threshold) {
        return false;
    }

    if (client.video_health.last_video_stall_restart.time_since_epoch().count() != 0 &&
        now - client.video_health.last_video_stall_restart < kVideoStallRestartInterval) {
        return false;
    }
    // A restart blanks every screen for seconds. When the last ones did not bring this
    // client a single frame, the problem is on its side: stop freezing everyone else.
    if (client.video_health.unhelped_stall_restarts >= kMaxUnhelpedStallRestarts) {
        if (!client.video_health.stall_restarts_given_up_logged) {
            client.video_health.stall_restarts_given_up_logged = true;
            std::cerr
                << "Session video: " << session_client_label(client) << " still shows no frames after "
                << static_cast<int>(client.video_health.unhelped_stall_restarts)
                << " restarts; not restarting the shared encode for it again until it decodes\n";
        }
        return false;
    }
    ++client.video_health.unhelped_stall_restarts;

    std::cerr
        << "Session video post-reconfigure stall on " << session_client_label(client)
        << " (" << static_cast<int>(client.video_health.video_zero_frame_streak)
        << " zero-frame heartbeats, loss=" << heartbeat.loss_permille
        << "‰); restarting shared media fanout\n";
    // Keep everyone on the branch they asked for: forcing all clients onto the trunk
    // gave a phone on 1.5 Mbps the 25 Mbps stream another player wanted.
    const bool kept_layout = media_server_.restart_video_keeping_layout();
    if (!kept_layout && !media_server_.reconfigure_shared_video(plan_.stream.video_settings)) {
        return false;
    }
    // The restart stopped every staging encode; their warm-ups cannot finish now.
    for (auto& other : plan_.clients) {
        if (other.video_cutover.pending_video_uri.has_value()) {
            clear_cutover(other);
        }
    }
    if (media_server_.restart_shared_audio()) {
        std::cerr << "Session audio fanout restarted after video stall\n";
    }

    retarget_moved_clients("Stall recovery");

    reset_stall_tracking();
    note_video_rebuilt();
    return true;
}

void SessionVideoController::apply_video_encode(
    SessionClientConnection& client,
    StreamRequest request,
    std::string_view reason) {
    const auto now = std::chrono::steady_clock::now();
    const bool within_reconfigure_cooldown =
        client.video_health.last_video_reconfigure.time_since_epoch().count() != 0 &&
        now - client.video_health.last_video_reconfigure < kMinReconfigureInterval;

    if (request.size == MediaStreamSize::Auto) {
        request.size = client.stream_preferences.applied_size;
    }
    request.tier = select_video_tier(
        request.tier,
        client.stream_preferences.applied_tier,
        client.stream_preferences.max_bitrate_kbps);
    const auto current_request = stream_request_from_applied(client);
    const auto resolution = resolve_stream_request_for_client(
        client,
        current_request,
        request,
        stream_health_metrics_from_client(client));
    log_stream_request_resolution(client, session_client_label(client), request, resolution);

    // Branch targets are resolved against the proposed trunk (destination state).
    const ClientStreamOverride proposed{client.info.client_id, resolution.request};
    const auto ceilings = compute_session_video_ceiling(plan_, capture_, proposed);
    auto candidates = stream_branch_candidates(plan_, capture_, ceilings.settings, proposed);

    const auto fanout = build_stream_fanout_plan(
        client,
        client_is_seated_player(client),
        plan_.stream.video_configured,
        plan_.stream.video_settings,
        ceilings.settings,
        ceilings,
        std::move(candidates),
        cutover_in_flight(client),
        within_reconfigure_cooldown);
    if (fanout.trunk_action == StreamPipelineAction::None) {
        return;
    }
    // Wait for real decoded frames before raising/replacing/reshaping media.
    // Manual mid-session changes still apply once initial_video_settings_ready.
    if (!client.video_health.initial_video_settings_ready &&
        (fanout.trunk_action == StreamPipelineAction::ReplaceTrunk ||
         fanout.trunk_action == StreamPipelineAction::HardRestartTrunk ||
         fanout.trunk_action == StreamPipelineAction::SampleFromTrunk)) {
        if (!client.video_health.initial_video_settings_defer_logged) {
            client.video_health.initial_video_settings_defer_logged = true;
            std::cerr
                << "Deferring stream change until video is stable for "
                << session_client_label(client)
                << " [" << stream_pipeline_action_name(fanout.trunk_action) << "]\n";
        }
        return;
    }

    client.video_health.bad_health_streak = 0;
    client.video_health.good_health_streak = 0;
    if (fanout.trunk_action != StreamPipelineAction::SampleFromTrunk) {
        log_stream_fanout_plan(fanout, reason);
    }

    switch (fanout.trunk_action) {
    case StreamPipelineAction::None:
        return;
    case StreamPipelineAction::SyncToTrunk:
        // Trunk unchanged and everyone rides it — no media restart.
        sync_applied_to_session(client, plan_);
        return;
    case StreamPipelineAction::SampleFromTrunk:
        // Trunk unchanged; reshape sample/reuse branches only.
        if (!apply_layout(fanout)) {
            return;
        }
        log_stream_fanout_plan(fanout, reason);
        std::cerr
            << "Branch layout refreshed without trunk replace from "
            << session_client_label(client) << ": " << reason << '\n';
        return;
    case StreamPipelineAction::ReplaceTrunk:
        // A warm-up only pays off when its encode can be promoted as-is. With sample
        // branches the commit rebuilds the layout anyway, and a staging encode still
        // running makes every other client's commit rebuild it again — one blackout
        // per client. Rebuild once now; the others' wants are already in this layout.
        if (fanout_is_trunk_only_promote(fanout) && begin_trunk_replace(client, fanout)) {
            return;
        }
        [[fallthrough]];
    case StreamPipelineAction::HardRestartTrunk:
        if (!apply_layout(fanout)) {
            return;
        }
        retarget_moved_clients("Layout rebuild");
        std::cerr
            << "Session trunk committed -> "
            << media_stream_size_name(fanout.proposed_size) << "/"
            << media_quality_tier_name(fanout.proposed_tier) << "/"
            << media_stream_bitrate_name(fanout.proposed_bitrate) << "/"
            << media_stream_feel_name(fanout.proposed_feel) << "/"
            << media_stream_fps_name(fanout.proposed_fps)
            << " from " << session_client_label(client)
            << ": " << reason
            << " [" << stream_pipeline_action_name(fanout.trunk_action) << "]\n";
        return;
    }
}

bool SessionVideoController::begin_trunk_replace(
    SessionClientConnection& client,
    const StreamFanoutPlan& fanout) {
    // Starting the encode takes seconds and counts towards kVideoCutoverTimeout.
    const auto started = std::chrono::steady_clock::now();
    if (const auto staging_uri = media_server_.begin_video_tier_cutover(
            client.info.client_id,
            fanout.proposed_trunk);
        staging_uri.has_value()) {
        client.video_cutover.pending_video_uri = *staging_uri;
        client.video_cutover.pending_tier = fanout.proposed_tier;
        client.video_cutover.pending_size = fanout.proposed_size;
        client.video_cutover.pending_feel = fanout.proposed_feel;
        client.video_cutover.pending_bitrate = fanout.proposed_bitrate;
        client.video_cutover.pending_fps = fanout.proposed_fps;
        client.video_cutover.started = started;
        try {
            client.lifecycle.stream.send_packet(serialize_packet(MediaVideoPending{*staging_uri}));
            std::cerr
                << "Trunk replace warm-up for " << session_client_label(client)
                << " uri=" << *staging_uri
                << " target=" << fanout.proposed_trunk.bitrate_kbps << "kbps/"
                << static_cast<int>(fanout.proposed_trunk.framerate) << "fps"
                << "/" << fanout.proposed_trunk.width << "x" << fanout.proposed_trunk.height
                << " streams=" << fanout.streams.size()
                << " [" << stream_pipeline_action_name(StreamPipelineAction::ReplaceTrunk)
                << "]\n";
            return true;
        } catch (const std::exception& error) {
            media_server_.abort_video_tier_cutover(client.info.client_id);
            clear_cutover(client);
            std::cerr
                << "Trunk replace notify failed for " << session_client_label(client)
                << ": " << error.what() << "; falling back to hard restart\n";
        }
    }
    return false;
}

bool SessionVideoController::apply_layout(const StreamFanoutPlan& fanout) {
    if (!media_server_.apply_video_branch_layout(
            fanout.proposed_trunk,
            branch_layout_client_settings(fanout))) {
        return false;
    }
    commit_trunk(fanout);
    if (!media_server_.consume_video_layout_rebuilt()) {
        return false;
    }
    reset_stall_tracking();
    note_video_rebuilt();
    return true;
}

void SessionVideoController::handle_video_ready(
    SessionClientConnection& client,
    const MediaVideoReady& ready) {
    auto& cutover = client.video_cutover;
    if (!cutover.pending_video_uri.has_value()) {
        return;
    }
    const auto elapsed = cutover.started.time_since_epoch().count() == 0
        ? std::chrono::milliseconds{0}
        : std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - cutover.started);
    if (ready.video_uri.empty()) {
        media_server_.abort_video_tier_cutover(client.info.client_id);
        clear_cutover(client);
        std::cerr
            << "Video staging NACK from " << session_client_label(client)
            << " after " << elapsed.count() << "ms\n";
        return;
    }
    if (ready.video_uri != *cutover.pending_video_uri) {
        media_server_.abort_video_tier_cutover(client.info.client_id);
        std::cerr
            << "Video staging ACK rejected from " << session_client_label(client)
            << " after " << elapsed.count() << "ms"
            << " uri=\"" << ready.video_uri << "\""
            << " expected=\"" << *cutover.pending_video_uri << "\"\n";
        clear_cutover(client);
        return;
    }

    const auto& prefs = client.stream_preferences;
    const ClientStreamOverride proposed{
        client.info.client_id,
        StreamRequest{
            cutover.pending_size.value_or(prefs.applied_size),
            cutover.pending_tier.value_or(prefs.applied_tier),
            cutover.pending_feel.value_or(prefs.applied_feel),
            cutover.pending_bitrate.value_or(prefs.applied_bitrate),
            cutover.pending_fps.value_or(prefs.applied_fps),
        },
    };
    const auto ceiling = compute_session_video_ceiling(plan_, capture_, proposed);
    const auto fanout = build_stream_fanout_plan(
        client,
        true,
        true,
        plan_.stream.video_settings,
        ceiling.settings,
        ceiling,
        stream_branch_candidates(plan_, capture_, ceiling.settings, proposed),
        false,
        false);
    log_stream_fanout_plan(fanout, "trunk replace commit");
    if (finish_trunk_replace(client, fanout, ready.video_uri, elapsed)) {
        note_video_rebuilt();
    }
    clear_cutover(client);
    cutover.failures = 0;
}

bool SessionVideoController::finish_trunk_replace(
    SessionClientConnection& client,
    const StreamFanoutPlan& fanout,
    const std::string& video_uri,
    std::chrono::milliseconds elapsed) {
    if (fanout_is_trunk_only_promote(fanout) &&
        media_server_.complete_video_tier_cutover(client.info.client_id, video_uri)) {
        // Promote the already-warm encode; client keeps that URI.
        commit_trunk(fanout);
        auto endpoint = client.media.endpoint.value_or(MediaEndpoint{});
        endpoint.video_uri = video_uri;
        send_video_endpoint(client, endpoint);
        std::cerr
            << "Trunk replace promoted warm encode for " << session_client_label(client)
            << " after " << elapsed.count() << "ms"
            << " -> " << video_uri << '\n';
        return true;
    }

    // Sample branches (or promote failure): fall back to shared restart.
    media_server_.abort_video_tier_cutover(client.info.client_id);
    reset_stall_tracking();
    if (!media_server_.apply_video_branch_layout(
            fanout.proposed_trunk,
            branch_layout_client_settings(fanout))) {
        std::cerr << "Trunk replace commit failed for " << session_client_label(client) << '\n';
        return false;
    }
    commit_trunk(fanout);
    if (client.media.endpoint.has_value()) {
        send_video_endpoint(client, *client.media.endpoint);
    }
    std::cerr
        << "Trunk replace committed via branch layout for " << session_client_label(client)
        << " streams=" << fanout.streams.size() << '\n';
    return true;
}

void SessionVideoController::expire_cutover(
    SessionClientConnection& client,
    std::chrono::steady_clock::time_point now) {
    if (client.video_cutover.pending_video_uri.has_value() &&
        client.video_cutover.started.time_since_epoch().count() != 0 &&
        now - client.video_cutover.started >= kVideoCutoverTimeout) {
        const auto pending_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - client.video_cutover.started);
        media_server_.abort_video_tier_cutover(client.info.client_id);
        std::cerr
            << "Clearing stale video pending for " << session_client_label(client)
            << " after " << pending_elapsed.count() << "ms"
            << " uri=\"" << *client.video_cutover.pending_video_uri << "\""
            << " (staging warm-up timed out)\n";
        if (client.video_cutover.failures < 255) {
            ++client.video_cutover.failures;
        }
        if (client.video_cutover.failures >= 3) {
            client.video_cutover.suppressed = true;
            std::cerr
                << "Video staging suppressed for " << session_client_label(client)
                << " after repeated warm-up failures\n";
        }
        clear_cutover(client);
    }
}

void SessionVideoController::release_player(SessionClientConnection& client) {
    clear_cutover(client);
    if (!plan_.stream.video_configured || !client.hello.wants_video) {
        return;
    }
    const auto ceilings = compute_session_video_ceiling(plan_, capture_);
    if (ceilings.settings != plan_.stream.video_settings) {
        if (media_server_.reconfigure_shared_video(ceilings.settings)) {
            plan_.stream.video_settings = ceilings.settings;
            plan_.stream.video_size = ceilings.size;
            plan_.stream.video_tier = ceilings.tier;
            plan_.stream.video_feel = ceilings.feel;
            plan_.stream.video_bitrate = ceilings.bitrate;
            plan_.stream.video_fps = ceilings.fps;
            sync_all_applied_to_session(plan_);
            const auto now = std::chrono::steady_clock::now();
            for (auto& other : plan_.clients) {
                if (other.lifecycle.connection_state == SessionConnectionState::Connected) {
                    other.video_health.last_video_reconfigure = now;
                }
            }
            std::cerr
                << "Session video -> " << media_stream_size_name(ceilings.size)
                << "/" << media_quality_tier_name(ceilings.tier)
                << " after " << session_client_label(client) << " left\n";
        }
    }
}

void SessionVideoController::set_emulator_paused(bool paused) {
    emulator_paused_ = paused;
    reset_stall_tracking();
}

void SessionVideoController::send_video_endpoint(
    SessionClientConnection& client,
    const MediaEndpoint& endpoint) {
    client.media.endpoint = endpoint;
    try {
        client.lifecycle.stream.send_packet(serialize_packet(endpoint));
    } catch (const std::exception& error) {
        std::cerr
            << "Failed to send video address to " << session_client_label(client)
            << ": " << error.what() << '\n';
    }
}

void SessionVideoController::commit_trunk(const StreamFanoutPlan& fanout) {
    plan_.stream.video_settings = fanout.proposed_trunk;
    plan_.stream.video_size = fanout.proposed_size;
    plan_.stream.video_tier = fanout.proposed_tier;
    plan_.stream.video_feel = fanout.proposed_feel;
    plan_.stream.video_bitrate = fanout.proposed_bitrate;
    plan_.stream.video_fps = fanout.proposed_fps;
    plan_.stream.video_configured = true;
    sync_all_applied_from_fanout(plan_, fanout);
}

void SessionVideoController::retarget_moved_clients(std::string_view why) {
    // Promote leaves clients on dedicated/staging ports; a rebuild moves them back to
    // base. Resend MediaEndpoint or they keep listening on a dead port.
    for (auto& other : plan_.clients) {
        if (other.lifecycle.connection_state != SessionConnectionState::Connected ||
            !other.hello.wants_video) {
            continue;
        }
        const auto video_uri = media_server_.current_video_uri(other.info.client_id);
        if (!video_uri.has_value()) {
            continue;
        }
        auto endpoint = other.media.endpoint.value_or(MediaEndpoint{});
        if (endpoint.video_uri == *video_uri) {
            continue;
        }
        endpoint.video_uri = *video_uri;
        send_video_endpoint(other, endpoint);
        std::cerr
            << why << " retargeted video for " << session_client_label(other)
            << " -> " << *video_uri << '\n';
    }
}

void SessionVideoController::note_video_rebuilt() {
    const auto completed_at = std::chrono::steady_clock::now();
    for (auto& client : plan_.clients) {
        if (client.lifecycle.connection_state == SessionConnectionState::Connected) {
            client.video_health.last_video_reconfigure = completed_at;
            client.video_health.last_video_stall_restart = completed_at;
            client.video_health.decode_pressure_streak = 0;
            client.video_health.video_zero_frame_streak = 0;
        }
    }
}

void SessionVideoController::reset_stall_tracking() {
    for (auto& client : plan_.clients) {
        client.video_health.video_zero_frame_streak = 0;
    }
}

bool SessionVideoController::cutover_in_flight(const SessionClientConnection& client) const {
    return client.video_cutover.pending_video_uri.has_value() ||
        media_server_.video_cutover_in_flight(client.info.client_id);
}

} // namespace archstreamer
