#pragma once

#include "common/protocol.hpp"
#include "host/client/stream_adaptation.hpp"
#include "host/session/lobby.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace archstreamer {

/** Capture size of the running game; encodes never exceed it. */
struct CaptureSize {
    std::uint16_t width = 1920;
    std::uint16_t height = 1080;
};

/** Plan as if this client had already been given `request`. */
struct ClientStreamOverride {
    ClientId client_id = 0;
    StreamRequest request;
};

bool tier_above(MediaQualityTier a, MediaQualityTier b);

/**
 * The shared encode that satisfies every connected seated player. Viewers never
 * raise it. With no such player it is the session's current encode.
 */
SessionVideoCeiling compute_session_video_ceiling(
    const SessionPlan& plan,
    CaptureSize capture,
    const std::optional<ClientStreamOverride>& override_client = std::nullopt);

/**
 * What each connected client wanting video should receive if the shared encode
 * became `trunk`. May update the adaptive state of clients other than the
 * overridden one, as resolve_stream_request_for_client() does.
 */
std::vector<StreamBranchCandidate> stream_branch_candidates(
    SessionPlan& plan,
    CaptureSize capture,
    const VideoEncodeSettings& trunk,
    const ClientStreamOverride& override_client);

} // namespace archstreamer
