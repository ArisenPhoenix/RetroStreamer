#include "host/session/live_session_join.hpp"

#include "common/serialization.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/host_launch_planner.hpp"
#include "host/session/lobby.hpp"
#include "host/input/virtual_gamepad.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <vector>

namespace archstreamer {

ClientId next_session_client_id(const SessionPlan& plan) {
    auto next_id = ClientId{1};
    for (const auto& client : plan.clients) {
        next_id = std::max<ClientId>(next_id, static_cast<ClientId>(client.info.client_id + 1));
    }
    return next_id;
}

namespace {

// Android heartbeats every second; this many seconds without one means the device
// behind a still-Connected seat is gone even if its socket has not said so.
constexpr auto kLiveSeatQuietFor = std::chrono::seconds(5);

bool has_seat(const SessionPlan& plan, ClientId client_id) {
    return std::any_of(plan.seats.seats.begin(), plan.seats.seats.end(), [&](const PlayerSeat& seat) {
        return seat.client_id == client_id;
    });
}

bool live_seat_can_be_taken_over(const SessionClientConnection& client, std::string_view peer_address) {
    const auto& seat_address = client.lifecycle.stream.peer_address();
    if (!peer_address.empty() && !seat_address.empty() && seat_address == peer_address) {
        return true;
    }
    return std::chrono::steady_clock::now() - client.lifecycle.last_seen >= kLiveSeatQuietFor;
}

} // namespace

SessionClientConnection* disconnected_player_for_reconnect(
    SessionPlan& plan,
    const ClientHello& hello,
    std::string_view peer_address) {
    SessionClientConnection* live = nullptr;
    for (auto& client : plan.clients) {
        if (client.hello.requested_players == 0) {
            continue;
        }
        if (client.info.username != hello.username) {
            continue;
        }
        if (client.hello.requested_players != hello.requested_players) {
            continue;
        }
        if (client.lifecycle.connection_state == SessionConnectionState::Disconnected) {
            // A late player may have been given this seat after its owner left for good;
            // then they come back as a new player, not into a seat that is not theirs.
            if (!has_seat(plan, client.info.client_id)) {
                continue;
            }
            return &client;
        }
        if (client.lifecycle.connection_state == SessionConnectionState::Connected &&
            live_seat_can_be_taken_over(client, peer_address)) {
            live = &client;
        }
    }
    return live;
}

std::vector<RetroArchPort> free_late_player_ports(const SessionPlan& plan) {
    std::vector<RetroArchPort> ports;
    if (plan.game.session_mode != GameSessionMode::Multiplayer) {
        return ports;
    }
    const auto gone_for_good = [&](ClientId client_id) {
        if (client_id == HostClientId) {
            return false;
        }
        // No client yet = a join that claimed the seat and is still attaching.
        const auto* client = session_client_for(plan, client_id);
        return client != nullptr &&
            client->lifecycle.connection_state == SessionConnectionState::Disconnected &&
            client->lifecycle.reconnect_expired;
    };
    for (RetroArchPort port = 0; port < plan.game.player_capacity && port < MaxRetroArchPorts; ++port) {
        const auto taken = std::any_of(plan.seats.seats.begin(), plan.seats.seats.end(), [&](const PlayerSeat& seat) {
            return seat.retroarch_port == port && !gone_for_good(seat.client_id);
        });
        if (!taken) {
            ports.push_back(port);
        }
    }
    return ports;
}

void claim_late_player_seats(SessionPlan& plan, const LiveSessionJoinTarget& target) {
    auto& seats = plan.seats.seats;
    LocalPlayerIndex local_player = 0;
    for (const auto port : target.late_player_ports) {
        seats.erase(
            std::remove_if(seats.begin(), seats.end(), [&](const PlayerSeat& seat) {
                return seat.retroarch_port == port;
            }),
            seats.end());
        seats.push_back(PlayerSeat{target.client_id, local_player++, port});
    }
}

void release_seats_of(SessionPlan& plan, ClientId client_id) {
    auto& seats = plan.seats.seats;
    seats.erase(
        std::remove_if(seats.begin(), seats.end(), [&](const PlayerSeat& seat) {
            return seat.client_id == client_id;
        }),
        seats.end());
}

LiveSessionJoinTarget resolve_live_session_join_target(
    SessionPlan& plan,
    const ClientHello& hello,
    bool reconnect_requested,
    std::string_view peer_address) {
    LiveSessionJoinTarget target;
    target.client_id = next_session_client_id(plan);
    target.udp_session_token = make_udp_session_token();
    if (reconnect_requested || hello.requested_players > 0) {
        target.reconnecting_client = disconnected_player_for_reconnect(plan, hello, peer_address);
        if (target.reconnecting_client == nullptr && hello.requested_players > 0) {
            auto free = free_late_player_ports(plan);
            if (plan.game.session_mode != GameSessionMode::Multiplayer) {
                throw std::runtime_error("active sessions only accept late viewers or reconnecting players");
            }
            if (free.size() < hello.requested_players) {
                throw std::runtime_error("this Multiplayer game is full");
            }
            free.resize(hello.requested_players);
            target.late_player_ports = std::move(free);
        }
        if (target.reconnecting_client != nullptr) {
            target.client_id = target.reconnecting_client->info.client_id;
            target.udp_session_token = target.reconnecting_client->info.udp_session_token;
        }
    }
    return target;
}

MediaEndpoint send_live_session_join_handshake(const LiveSessionJoinHandshake& join) {
    auto welcome = HostWelcome{};
    welcome.client_id = join.client_id;
    welcome.max_players_for_client = MaxPlayersPerClient;
    welcome.host_is_player = join.plan.host_hello.has_value();
    welcome.udp_session_token = join.udp_session_token;
    join.stream.send_packet(serialize_packet(welcome));
    join.stream.send_packet(serialize_packet(join.plan.seats));
    join.stream.send_packet(serialize_packet(SessionReady{
        join.plan.game.selected_game_id,
        join.plan.game.session_mode,
        static_cast<std::uint8_t>(assigned_player_count(join.plan.seats)),
    }));

    const auto destination_host = media_destination_host(
        join.media_config,
        join.stream.peer_address());
    auto endpoint = MediaEndpoint{};
    if (join.hello.wants_video || join.hello.wants_audio) {
        endpoint = join.media_server.add_client(
            join.client_id,
            destination_host,
            join.media_index,
            join.hello.wants_video,
            join.hello.wants_audio);
        if (!endpoint.video_uri.empty() || !endpoint.audio_uri.empty()) {
            ++join.media_index;
            join.stream.send_packet(serialize_packet(endpoint));
        }
    }

    join.stream.send_packet(serialize_packet(SessionStarting{
        join.plan.game.selected_game_id,
        join.plan.game.session_mode,
        static_cast<std::uint8_t>(assigned_player_count(join.plan.seats)),
    }));
    return endpoint;
}

void reset_reconnected_session_client(
    SessionClientConnection& client,
    const ClientHello& hello,
    TcpStream&& stream,
    const SessionPlan& plan,
    const MediaEndpoint& endpoint) {
    client.hello = hello;
    const auto udp_session_token = client.info.udp_session_token;
    client.info = client_info_for(client.info.client_id, hello);
    client.info.udp_session_token = udp_session_token;
    client.lifecycle.stream = std::move(stream);
    client.lifecycle.connection_state = SessionConnectionState::Connected;
    client.lifecycle.last_seen = std::chrono::steady_clock::now();
    client.lifecycle.disconnected_at = {};
    client.lifecycle.disconnect_reason.clear();
    client.lifecycle.reconnect_expired = false;
    client.stream_preferences.applied_tier = plan.stream.video_tier;
    client.stream_preferences.applied_size = plan.stream.video_size;
    client.stream_preferences.applied_feel = plan.stream.video_feel;
    client.stream_preferences.applied_bitrate = plan.stream.video_bitrate;
    client.stream_preferences.adaptive_fps_cap = MediaStreamFps::Auto;
    client.stream_preferences.applied_fps = plan.stream.video_fps;
    client.video_cutover.pending_tier.reset();
    client.video_cutover.pending_size.reset();
    client.video_cutover.pending_feel.reset();
    client.video_cutover.pending_bitrate.reset();
    client.video_cutover.pending_fps.reset();
    client.video_cutover.pending_video_uri.reset();
    client.video_cutover.started = {};
    client.video_cutover.failures = 0;
    client.video_cutover.suppressed = false;
    client.video_health.positive_video_heartbeats = 0;
    client.video_health.initial_video_settings_ready = false;
    client.video_health.initial_video_settings_defer_logged = false;
    // add_client restarts the shared encode; arm stall recovery window.
    client.video_health.last_video_reconfigure = std::chrono::steady_clock::now();
    client.video_health.video_zero_frame_streak = 0;
    client.video_health.unhelped_stall_restarts = 0;
    client.video_health.stall_restarts_given_up_logged = false;
    if (!endpoint.video_uri.empty() || !endpoint.audio_uri.empty()) {
        client.media.endpoint = endpoint;
    } else {
        client.media.endpoint.reset();
    }
}

HostPlayerControllerIdentity host_player_controller_identity(const ControllerDevice& device) {
    return HostPlayerControllerIdentity{
        device.name,
        device.guid,
        device.vendor_id,
        device.product_id,
    };
}

std::optional<std::string> sdl_ignore_list_for_session(const SessionPlan& plan) {
    std::vector<std::string> ignored;
    std::string result;
    const auto add_controller = [&](const ControllerInfo& controller) {
        if (controller.vendor_id == 0 || controller.product_id == 0) {
            return;
        }
        const auto vid_pid = hex_vid_pid(controller.vendor_id, controller.product_id);
        if (std::find(ignored.begin(), ignored.end(), vid_pid) != ignored.end()) {
            return;
        }
        ignored.push_back(vid_pid);
        if (!result.empty()) {
            result += ",";
        }
        result += vid_pid;
    };

    if (plan.host_hello.has_value()) {
        for (const auto& controller : plan.host_hello->controllers) {
            add_controller(controller);
        }
    }
    for (const auto& client : plan.clients) {
        for (const auto& controller : client.hello.controllers) {
            add_controller(controller);
        }
    }

    if (result.empty()) {
        return std::nullopt;
    }

    return result;
}

} // namespace archstreamer
