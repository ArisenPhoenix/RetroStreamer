#include "host/client/session_video_ceiling.hpp"

#include "host/client/client_stream_policy.hpp"

namespace archstreamer {
namespace {

VideoEncodeSettings video_encode_settings_for_client(
    const SessionClientConnection& client,
    const StreamRequest& request,
    CaptureSize capture) {
    const auto settings = video_encode_settings(
        request.size,
        request.tier,
        capture.width,
        capture.height,
        request.feel,
        request.bitrate,
        request.fps);
    return apply_client_stream_policy(settings, client_stream_policy_for(client));
}

int stream_feel_rank(MediaStreamFeel feel) {
    switch (feel) {
    case MediaStreamFeel::Smooth:
        return 2;
    case MediaStreamFeel::Balanced:
        return 1;
    case MediaStreamFeel::LowLatency:
    default:
        return 0;
    }
}

struct PlayerEncodeContribution {
    VideoEncodeSettings settings{};
    StreamRequest request;
};

/** Uses `override_request` in place of what the client last asked for, when set. */
PlayerEncodeContribution player_encode_contribution(
    const SessionClientConnection& client,
    CaptureSize capture,
    const StreamRequest* override_request) {
    const auto& prefs = client.stream_preferences;
    auto request = override_request != nullptr
        ? *override_request
        : StreamRequest{
              prefs.wanted_size,
              prefs.wanted_tier,
              prefs.wanted_feel,
              prefs.wanted_bitrate,
              effective_fps_cap_for(client),
          };
    if (request.size == MediaStreamSize::Auto) {
        request.size = prefs.applied_size;
    }
    request.tier = select_video_tier(request.tier, prefs.applied_tier, prefs.max_bitrate_kbps);
    return {video_encode_settings_for_client(client, request, capture), request};
}

/** A player nobody is changing right now: what it wants, limited by its health. */
VideoEncodeSettings settled_player_settings(SessionClientConnection& client, CaptureSize capture) {
    const auto& prefs = client.stream_preferences;
    const StreamRequest requested{
        prefs.wanted_size == MediaStreamSize::Auto ? prefs.applied_size : prefs.wanted_size,
        prefs.wanted_tier == MediaQualityTier::Auto
            ? prefs.applied_tier
            : select_video_tier(prefs.wanted_tier, prefs.applied_tier, prefs.max_bitrate_kbps),
        prefs.wanted_feel,
        prefs.wanted_bitrate,
        effective_fps_cap_for(client),
    };
    auto request = resolve_stream_request_for_client(
        client,
        stream_request_from_applied(client),
        requested,
        stream_health_metrics_from_client(client)).request;
    if (request.size == MediaStreamSize::Auto) {
        request.size = prefs.applied_size;
    }
    if (request.tier == MediaQualityTier::Auto) {
        request.tier = prefs.applied_tier;
    }
    return video_encode_settings_for_client(client, request, capture);
}

} // namespace

bool tier_above(MediaQualityTier a, MediaQualityTier b) {
    const auto rank = [](MediaQualityTier tier) {
        switch (tier) {
        case MediaQualityTier::Low:
            return 0;
        case MediaQualityTier::Medium:
        case MediaQualityTier::Auto:
            return 1;
        case MediaQualityTier::MediumHigh:
            return 2;
        case MediaQualityTier::High:
            return 3;
        case MediaQualityTier::VeryHigh:
            return 4;
        }
        return 0;
    };
    return rank(a) > rank(b);
}

SessionVideoCeiling compute_session_video_ceiling(
    const SessionPlan& plan,
    CaptureSize capture,
    const std::optional<ClientStreamOverride>& override_client) {
    SessionVideoCeiling ceiling{};
    bool all_bitrate_auto = true;
    for (const auto& client : plan.clients) {
        if (!client_is_seated_player(client) ||
            client.lifecycle.connection_state != SessionConnectionState::Connected ||
            !client.hello.wants_video) {
            continue;
        }
        const bool overridden =
            override_client && client.info.client_id == override_client->client_id;
        const auto contrib =
            player_encode_contribution(client, capture, overridden ? &override_client->request : nullptr);
        if (contrib.request.bitrate != MediaStreamBitrate::Auto) {
            all_bitrate_auto = false;
        }
        if (!ceiling.any_player) {
            ceiling.settings = contrib.settings;
            ceiling.size = contrib.request.size;
            ceiling.tier = contrib.request.tier;
            ceiling.feel = contrib.request.feel;
            ceiling.bitrate = contrib.request.bitrate;
            ceiling.fps = contrib.request.fps;
            ceiling.any_player = true;
            continue;
        }
        ceiling.settings = dominate_video_encode_settings(ceiling.settings, contrib.settings);
        if (media_stream_size_height(contrib.request.size) > media_stream_size_height(ceiling.size)) {
            ceiling.size = contrib.request.size;
        }
        if (tier_above(contrib.request.tier, ceiling.tier)) {
            ceiling.tier = contrib.request.tier;
        }
        if (stream_feel_rank(contrib.request.feel) > stream_feel_rank(ceiling.feel)) {
            ceiling.feel = contrib.request.feel;
        }
        if (stream_fps_rank(contrib.request.fps) > stream_fps_rank(ceiling.fps)) {
            ceiling.fps = contrib.request.fps;
        }
    }
    if (!ceiling.any_player) {
        if (plan.stream.video_configured) {
            ceiling.settings = plan.stream.video_settings;
            ceiling.size = plan.stream.video_size;
            ceiling.tier = plan.stream.video_tier;
            ceiling.feel = plan.stream.video_feel;
            ceiling.bitrate = plan.stream.video_bitrate;
            ceiling.fps = plan.stream.video_fps;
        } else {
            ceiling.settings = video_encode_settings(
                MediaStreamSize::P720,
                MediaQualityTier::Medium,
                capture.width,
                capture.height);
            ceiling.size = MediaStreamSize::P720;
            ceiling.tier = MediaQualityTier::Medium;
            ceiling.feel = MediaStreamFeel::LowLatency;
            ceiling.bitrate = MediaStreamBitrate::Auto;
            ceiling.fps = MediaStreamFps::Fps60;
        }
        return ceiling;
    }
    ceiling.bitrate = all_bitrate_auto
        ? MediaStreamBitrate::Auto
        : media_stream_bitrate_for_settings(ceiling.settings);
    return ceiling;
}

std::vector<StreamBranchCandidate> stream_branch_candidates(
    SessionPlan& plan,
    CaptureSize capture,
    const VideoEncodeSettings& trunk,
    const ClientStreamOverride& override_client) {
    std::vector<StreamBranchCandidate> candidates;
    candidates.reserve(plan.clients.size());
    for (auto& client : plan.clients) {
        if (client.lifecycle.connection_state != SessionConnectionState::Connected ||
            !client.hello.wants_video) {
            continue;
        }
        StreamBranchCandidate candidate{};
        candidate.client_id = client.info.client_id;
        candidate.connected = true;
        candidate.wants_video = true;
        if (!client_is_seated_player(client)) {
            // Viewers never raise the trunk; they ride it (or a later sample of it).
            candidate.target_settings = trunk;
        } else if (client.info.client_id == override_client.client_id) {
            candidate.target_settings =
                player_encode_contribution(client, capture, &override_client.request).settings;
        } else {
            candidate.target_settings = settled_player_settings(client, capture);
        }
        candidates.push_back(candidate);
    }
    return candidates;
}

} // namespace archstreamer
