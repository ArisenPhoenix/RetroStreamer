#pragma once

#include "common/protocol.hpp"
#include "host/client/session_video_ceiling.hpp"
#include "host/session/lobby.hpp"
#include "host/video/media_server.hpp"

#include <chrono>
#include <string>
#include <string_view>

namespace archstreamer {

/**
 * Decides the video quality of one running session and has MediaServer apply it.
 *
 * All players share one encode. This raises or lowers it from what clients ask
 * for and how well they are receiving, hands clients over to a replacement
 * encode, and restarts the stream if it stalls after a change.
 *
 * Runs on the session loop thread; `plan` and `media_server` must outlive it.
 */
class SessionVideoController {
public:
    /** Applies the starting quality to `plan`. */
    SessionVideoController(
        SessionPlan& plan,
        MediaServer& media_server,
        CaptureSize capture,
        std::chrono::steady_clock::time_point started_at);

    /** Stores what a heartbeat says the client wants and how it is receiving. */
    void record_heartbeat(SessionClientConnection& client, const ViewerHeartbeat& heartbeat);
    /** Acts on a heartbeat already passed to record_heartbeat(). */
    void adapt_to_heartbeat(SessionClientConnection& client, const ViewerHeartbeat& heartbeat);

    /** The client is receiving the replacement encode, or (empty URI) could not. */
    void handle_video_ready(SessionClientConnection& client, const MediaVideoReady& ready);
    /** Gives up on a replacement encode the client never confirmed. */
    void expire_cutover(
        SessionClientConnection& client,
        std::chrono::steady_clock::time_point now);

    /** Call once the player is marked disconnected; the others set the quality. */
    void release_player(SessionClientConnection& client);
    /** A paused game sends no new frames, which must not look like a stall. */
    void set_emulator_paused(bool paused);

private:
    /** For clients on automatic quality: up after a good run, down after losses. */
    void step_auto_quality(
        SessionClientConnection& client,
        const ViewerHeartbeat& heartbeat,
        std::chrono::steady_clock::time_point now);
    bool recover_stalled_video_if_needed(
        SessionClientConnection& client,
        const ViewerHeartbeat& heartbeat);
    void apply_video_encode(
        SessionClientConnection& client,
        StreamRequest request,
        std::string_view reason);
    bool begin_trunk_replace(SessionClientConnection& client, const StreamFanoutPlan& fanout);
    bool apply_layout(const StreamFanoutPlan& fanout);
    bool finish_trunk_replace(
        SessionClientConnection& client,
        const StreamFanoutPlan& fanout,
        const std::string& video_uri,
        std::chrono::milliseconds elapsed);

    /** A client that cannot be reached is left for the control monitor to drop. */
    void send_video_endpoint(SessionClientConnection& client, const MediaEndpoint& endpoint);
    void commit_trunk(const StreamFanoutPlan& fanout);
    /** Restarts every connected client's grace period after a stream rebuild. */
    /** Resend MediaEndpoint to every client a rebuild moved to another port. */
    void retarget_moved_clients(std::string_view why);
    void note_video_rebuilt();
    void reset_stall_tracking();
    bool cutover_in_flight(const SessionClientConnection& client) const;

    SessionPlan& plan_;
    MediaServer& media_server_;
    CaptureSize capture_;
    std::chrono::steady_clock::time_point started_at_;
    bool emulator_paused_ = false;
};

} // namespace archstreamer
