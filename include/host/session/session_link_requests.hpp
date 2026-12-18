#pragma once

#include "common/protocol.hpp"
#include "host/session/lobby.hpp"

namespace archstreamer {

class HostSessionHub;

/**
 * Answers a client's link-cable request and tells the other player. With a hub
 * the peer may be in another session; without one only this session is searched.
 * A match that needs the game restarted is left in plan.link for the slot.
 */
void handle_session_link_request(
    SessionPlan& plan,
    HostSessionHub* hub,
    const SessionClientConnection& client,
    const LinkRequest& request);

} // namespace archstreamer
