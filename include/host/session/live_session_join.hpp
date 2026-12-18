#pragma once

#include "client/controller_manager.hpp"
#include "common/protocol.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/host_launch_planner.hpp"
#include "host/video/media_server.hpp"
#include "host/session/types.hpp"

#include <functional>
#include <optional>
#include <cstddef>

namespace archstreamer {

ClientId next_session_client_id(const SessionPlan& plan);
// Prefer a Disconnected seat; otherwise take over a still-Connected seat for the
// same username (app swipe-kill / Leave crash leaves CLOSE-WAIT on the host).
SessionClientConnection* disconnected_player_for_reconnect(SessionPlan& plan, const ClientHello& hello);
struct LiveSessionJoinTarget {
    ClientId client_id = 0;
    std::uint64_t udp_session_token = 0;
    SessionClientConnection* reconnecting_client = nullptr;
};

struct LiveSessionJoinHandshake {
    TcpStream& stream;
    const ClientHello& hello;
    ClientId client_id = 0;
    std::uint64_t udp_session_token = 0;
    SessionPlan& plan;
    const MediaPlanConfig& media_config;
    std::size_t& media_index;
    MediaServer& media_server;
};

LiveSessionJoinTarget resolve_live_session_join_target(
    SessionPlan& plan,
    const ClientHello& hello,
    bool reconnect_requested = false);

MediaEndpoint send_live_session_join_handshake(const LiveSessionJoinHandshake& join);

void reset_reconnected_session_client(
    SessionClientConnection& client,
    const ClientHello& hello,
    TcpStream&& stream,
    const SessionPlan& plan,
    const MediaEndpoint& endpoint);

std::optional<std::string> sdl_ignore_list_for_session(const SessionPlan& plan);
HostPlayerControllerIdentity host_player_controller_identity(const ControllerDevice& device);

} // namespace archstreamer
