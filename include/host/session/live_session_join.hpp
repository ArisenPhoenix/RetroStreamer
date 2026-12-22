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
#include <string_view>
#include <vector>

namespace archstreamer {

ClientId next_session_client_id(const SessionPlan& plan);
// Prefer a Disconnected seat; otherwise take over a still-Connected seat for the
// same username (app swipe-kill / Leave crash leaves CLOSE-WAIT on the host) — but
// only when the hello comes from that seat's own address, or the seat has gone quiet.
// A seat whose owner still heartbeats from elsewhere is a second device under the
// same name, not a reconnect. [peer_address] is the new connection's; empty = unknown.
SessionClientConnection* disconnected_player_for_reconnect(
    SessionPlan& plan,
    const ClientHello& hello,
    std::string_view peer_address = {});
/**
 * Ports a player joining a running Multiplayer game may take: inside the game's
 * player_capacity, and either never seated or held by a player who left for good.
 * Lowest first. Empty for Singleplayer.
 */
std::vector<RetroArchPort> free_late_player_ports(const SessionPlan& plan);

struct LiveSessionJoinTarget {
    ClientId client_id = 0;
    std::uint64_t udp_session_token = 0;
    SessionClientConnection* reconnecting_client = nullptr;
    /** A new player in a running Multiplayer game: the ports they get, one per local player. */
    std::vector<RetroArchPort> late_player_ports;
};

/**
 * Give [target]'s late player their seats in plan.seats, taking each port from whoever
 * left it. Done before the handshake, which sends the seats to the joiner.
 */
void claim_late_player_seats(SessionPlan& plan, const LiveSessionJoinTarget& target);
/** Undo claim_late_player_seats for a join that failed. */
void release_seats_of(SessionPlan& plan, ClientId client_id);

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
    bool reconnect_requested = false,
    std::string_view peer_address = {});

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
