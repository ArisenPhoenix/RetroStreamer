#include "host/session/control_monitor.hpp"

#include "common/client_logs.hpp"
#include "common/serialization.hpp"
#include "host/admin/cadence_session_events.hpp"
#include "host/admin/save_active_sessions.hpp"
#include "host/catalog/user_credentials.hpp"
#include "host/client/client_stream_policy.hpp"
#include "host/emulator_ipc/retroarch_netcmd.hpp"
#include "host/emulators/retroarch_config_writer.hpp"
#include "host/pair_form_relay.hpp"
#include "host/session/active_session_slot.hpp"
#include "host/session/host_session_hub.hpp"
#include "host/session/session_link_requests.hpp"
#include "host/user/controls_db_sync.hpp"

#include <algorithm>
#include <iostream>
#include <utility>
#include <variant>

namespace archstreamer {
namespace {

constexpr auto kStartupHeartbeatGrace = std::chrono::seconds(15);
constexpr auto kFramecountOsdInterval = std::chrono::milliseconds(500);

bool any_connected_seated_player(const SessionPlan& plan) {
    for (const auto& client : plan.clients) {
        if (client_is_seated_player(client) &&
            client.lifecycle.connection_state == SessionConnectionState::Connected) {
            return true;
        }
    }
    return false;
}

/** Whether a multiplayer game is still worth running once this player's rejoin window is over. */
bool others_can_play_on(const SessionPlan& plan, const SessionClientConnection& gone) {
    if (plan.game.session_mode != GameSessionMode::Multiplayer) {
        return false;
    }
    int players = present_player_count(plan);
    for (const auto& client : plan.clients) {
        // Someone else who dropped out may still be back in time.
        if (&client != &gone &&
            client.lifecycle.connection_state == SessionConnectionState::Disconnected &&
            !client.lifecycle.reconnect_expired) {
            players += client.hello.requested_players;
        }
    }
    return players >= 2;
}

std::chrono::seconds reconnect_grace_for(const SessionClientConnection& client, std::chrono::seconds full) {
    // Explicit ClientSessionLeave / admin Kick → end immediately (no reconnect hold).
    // TCP close / heartbeat loss → full reconnect window for flaky links.
    if (client.lifecycle.disconnect_reason == "left" || client.lifecycle.disconnect_reason == "kicked") {
        return std::chrono::seconds(0);
    }
    return full;
}

} // namespace

SessionControlMonitor::SessionControlMonitor(
    SessionPlan& plan,
    InputRouter& input_router,
    MediaServer& media_server,
    std::chrono::seconds heartbeat_timeout,
    std::chrono::seconds reconnect_timeout,
    HostSessionHub* host_hub,
    std::uint16_t capture_width,
    std::uint16_t capture_height,
    std::filesystem::path save_root,
    int slot_index,
    std::string session_id)
    : plan_(plan),
      input_router_(input_router),
      media_server_(media_server),
      heartbeat_timeout_(heartbeat_timeout),
      reconnect_timeout_(reconnect_timeout),
      started_at_(std::chrono::steady_clock::now()),
      host_hub_(host_hub),
      video_(
          plan,
          media_server,
          CaptureSize{
              capture_width == 0 ? std::uint16_t{1920} : capture_width,
              capture_height == 0 ? std::uint16_t{1080} : capture_height,
          },
          started_at_),
      save_root_(std::move(save_root)),
      slot_index_(slot_index),
      session_id_(std::move(session_id)) {
    for (auto& client : plan_.clients) {
        client.lifecycle.last_seen = started_at_;
    }
}

std::optional<std::string> SessionControlMonitor::poll() {
    const auto now = std::chrono::steady_clock::now();
    const auto in_startup_grace = now - started_at_ < kStartupHeartbeatGrace;

    if (auto end_reason = poll_admin_disconnects()) {
        return end_reason;
    }
    send_soft_keyboard_request();

    for (std::size_t i = 0; i < plan_.clients.size();) {
        auto& client = plan_.clients[i];
        if (client.lifecycle.connection_state == SessionConnectionState::Disconnected) {
            const auto grace = reconnect_grace_for(client, reconnect_timeout_);
            if (!client.lifecycle.reconnect_expired &&
                now - client.lifecycle.disconnected_at >= grace) {
                // Last seated player gave up reconnecting → end session (host returns to lobby).
                if (!any_connected_seated_player(plan_)) {
                    return session_client_label(client) + " left; ending session for a new lobby";
                }
                if (!others_can_play_on(plan_, client)) {
                    return session_client_label(client) + " reconnect timed out";
                }
                client.lifecycle.reconnect_expired = true;
                std::cerr
                    << session_client_label(client)
                    << " did not come back; the others carry on\n";
            }
            ++i;
            continue;
        }

        std::optional<std::string> end_reason;
        auto state = receive_packets(i, end_reason);
        if (end_reason.has_value()) {
            return end_reason;
        }
        if (state == ClientState::Connected) {
            video_.expire_cutover(client, now);
            if (client.lifecycle.stream.peer_closed()) {
                state = drop_client(i, "disconnected");
            } else if (!in_startup_grace && now - client.lifecycle.last_seen > heartbeat_timeout_) {
                state = drop_client(i, "heartbeat timed out");
            }
        }
        if (state != ClientState::Removed) {
            ++i;
        }
    }

    update_framecount_osd(now);
    return std::nullopt;
}

std::optional<std::string> SessionControlMonitor::poll_admin_disconnects() {
    // Users-tab Kick of a single connection (viewer or seated player).
    for (std::size_t i = 0; i < plan_.clients.size();) {
        auto& client = plan_.clients[i];
        if (client.lifecycle.connection_state != SessionConnectionState::Connected) {
            ++i;
            continue;
        }
        auto reason = take_connected_client_disconnect_request(
            save_root_, client.info.client_id, slot_index_);
        if (!reason.has_value()) {
            ++i;
            continue;
        }
        std::cerr
            << "Admin disconnect client " << static_cast<int>(client.info.client_id)
            << " (" << client.info.username << "): " << *reason << '\n';
        try {
            client.lifecycle.stream = TcpStream{};
        } catch (const std::exception&) {
        }
        clear_connected_client(save_root_, client.info.client_id, slot_index_);
        if (remove_viewer(i, *reason)) {
            continue;
        }
        // Treat admin kick like an explicit leave (no reconnect grace).
        mark_player_disconnected(client, "left");
        client.lifecycle.disconnect_reason = *reason;
        if (!any_connected_seated_player(plan_)) {
            return session_client_label(client) + " kicked; ending session for a new lobby";
        }
        if (plan_.game.session_mode == GameSessionMode::SinglePlayer) {
            return session_client_label(client) + " kicked; ending singleplayer session";
        }
        ++i;
    }
    return std::nullopt;
}

void SessionControlMonitor::send_soft_keyboard_request() {
    if (!plan_.control.soft_keyboard) {
        return;
    }
    // Only consume the request once somebody can actually receive it, otherwise it
    // is marked sent and lost. This replaces the old timed re-publish.
    const bool any_connected = std::any_of(
        plan_.clients.begin(),
        plan_.clients.end(),
        [](const auto& client) {
            return client.lifecycle.connection_state == SessionConnectionState::Connected;
        });
    std::optional<SoftKeyboardRequest> request;
    if (any_connected) {
        request = plan_.control.soft_keyboard->take_unsent_request();
    }
    if (request.has_value()) {
        for (auto& client : plan_.clients) {
            if (client.lifecycle.connection_state != SessionConnectionState::Connected) {
                continue;
            }
            try {
                client.lifecycle.stream.send_packet(serialize_packet(*request));
                std::cout
                    << "Soft keyboard request id=" << request->request_id
                    << " sent to " << session_client_label(client) << '\n';
            } catch (const std::exception& error) {
                std::cerr
                    << "Failed to send SoftKeyboardRequest to "
                    << session_client_label(client) << ": " << error.what() << '\n';
            }
        }
    }
}

SessionControlMonitor::ClientState SessionControlMonitor::receive_packets(
    std::size_t index,
    std::optional<std::string>& end_reason) {
    auto& client = plan_.clients[index];
    while (client.lifecycle.stream.readable()) {
        const auto payload = receive_session_packet(client);
        if (!payload.has_value()) {
            return drop_client(index, "disconnected");
        }
        if (const auto* leave = std::get_if<ClientSessionLeave>(&*payload); leave != nullptr) {
            return handle_leave(index, *leave, end_reason);
        }
        handle_packet(client, *payload);
    }
    return ClientState::Connected;
}

SessionControlMonitor::ClientState SessionControlMonitor::handle_leave(
    std::size_t index,
    const ClientSessionLeave& leave,
    std::optional<std::string>& end_reason) {
    auto& client = plan_.clients[index];
    const auto reason = leave.reason.empty() ? "left" : leave.reason;
    std::cout
        << "ClientSessionLeave from " << session_client_label(client)
        << " reason=\"" << reason << "\"\n";
    if (remove_viewer(index, reason)) {
        return ClientState::Removed;
    }
    mark_player_disconnected(client, "left");
    if (!any_connected_seated_player(plan_)) {
        end_reason = session_client_label(client) + " left; ending session for a new lobby";
    } else if (plan_.game.session_mode == GameSessionMode::SinglePlayer) {
        // Singleplayer: one seated player left — end even if viewers remain wait.
        end_reason = session_client_label(client) + " left; ending singleplayer session";
    }
    return ClientState::Disconnected;
}

void SessionControlMonitor::handle_packet(
    SessionClientConnection& client,
    const PacketPayload& payload) {
    if (const auto* heartbeat = std::get_if<ViewerHeartbeat>(&payload); heartbeat != nullptr) {
        if (heartbeat->client_id == client.info.client_id) {
            handle_heartbeat(client, *heartbeat);
        }
    } else if (const auto* disc_request = std::get_if<DiscControlRequest>(&payload);
               disc_request != nullptr) {
        const auto response = apply_disc_control(plan_, *disc_request);
        try {
            client.lifecycle.stream.send_packet(serialize_packet(response));
        } catch (const std::exception& error) {
            std::cerr << "Failed to send DiscControlResponse: " << error.what() << '\n';
        }
        if (response.ok) {
            std::cout << "Disc control: " << response.message << '\n';
        } else {
            std::cerr << "Disc control failed: " << response.message << '\n';
        }
    } else if (const auto* soft_keyboard = std::get_if<SoftKeyboardResponse>(&payload);
               soft_keyboard != nullptr) {
        if (plan_.control.soft_keyboard) {
            plan_.control.soft_keyboard->submit_response(*soft_keyboard);
            if (soft_keyboard->request_id == 0) {
                std::cout
                    << "Soft keyboard manual inject"
                    << " accepted=" << (soft_keyboard->accepted ? "yes" : "no")
                    << " from " << session_client_label(client) << '\n';
            } else {
                std::cout
                    << "Soft keyboard response id=" << soft_keyboard->request_id
                    << " accepted=" << (soft_keyboard->accepted ? "yes" : "no")
                    << " from " << session_client_label(client) << '\n';
            }
        }
    } else if (const auto* emu_control = std::get_if<EmulatorControl>(&payload);
               emu_control != nullptr) {
        if (emu_control->client_id == client.info.client_id) {
            // Multiplayer refuses pauses (VirtualKeyboard), so the video side must not
            // start treating the stream as paused either.
            const bool pause_refused = plan_.game.session_mode == GameSessionMode::Multiplayer &&
                emu_control->pause == EmulatorControlState::On;
            if (emu_control->pause != EmulatorControlState::Unchanged && !pause_refused) {
                video_.set_emulator_paused(emu_control->pause == EmulatorControlState::On);
            }
            input_router_.apply_emulator_control(*emu_control);
        }
    } else if (const auto* log_bundle = std::get_if<ClientLogBundle>(&payload);
               log_bundle != nullptr) {
        try {
            client.lifecycle.stream.send_packet(
                serialize_packet(acknowledge_client_log_bundle(*log_bundle)));
        } catch (const std::exception&) {
        }
    } else if (const auto* password_change = std::get_if<PasswordChange>(&payload);
               password_change != nullptr) {
        try {
            client.lifecycle.stream.send_packet(serialize_packet(
                acknowledge_password_change(save_root_, *password_change)));
        } catch (const std::exception&) {
        }
    } else if (std::holds_alternative<ControlsDbPull>(payload)
               || std::holds_alternative<ControlsDbPush>(payload)) {
        try {
            const auto claimed = !client.info.username.empty()
                ? client.info.username
                : plan_.game.save_username;
            auto reply = handle_controls_db_packet(save_root_, claimed, payload);
            if (!reply.empty()) {
                client.lifecycle.stream.send_packet(reply);
            }
        } catch (const std::exception&) {
        }
    } else if (is_pair_form_relay_packet(payload)) {
        try {
            auto reply = handle_pair_form_relay_packet(payload);
            if (!reply.empty()) {
                client.lifecycle.stream.send_packet(reply);
            }
        } catch (const std::exception&) {
        }
    } else if (const auto* video_ready = std::get_if<MediaVideoReady>(&payload);
               video_ready != nullptr) {
        video_.handle_video_ready(client, *video_ready);
    } else if (const auto* link_request = std::get_if<LinkRequest>(&payload);
               link_request != nullptr) {
        handle_session_link_request(plan_, host_hub_, client, *link_request);
    }
}

void SessionControlMonitor::update_framecount_osd(std::chrono::steady_clock::time_point now) {
    bool want_framecount = false;
    for (const auto& client : plan_.clients) {
        if (client.lifecycle.connection_state == SessionConnectionState::Connected && client.stream_preferences.show_framecount) {
            want_framecount = true;
            break;
        }
    }
    if (want_framecount != plan_.control.framecount_osd_enabled) {
        plan_.control.framecount_osd_enabled = want_framecount;
        std::cout
            << "RetroArch Frames OSD "
            << (want_framecount ? "enabled" : "disabled")
            << " (client request)\n";
        if (!want_framecount) {
            plan_.control.framecount_osd_tick = 0;
        }
    }
    if (plan_.control.framecount_osd_enabled &&
        (plan_.control.framecount_osd_last_sent.time_since_epoch().count() == 0 ||
         now - plan_.control.framecount_osd_last_sent >= kFramecountOsdInterval)) {
        // RetroArch has no netcmd for framecount_show; SHOW_MSG is the live toggle path.
        // Changing text each tick also forces GL/Xvfb presents on static menus.
        const auto message = "Frames: " + std::to_string(plan_.control.framecount_osd_tick++);
        if (send_retroarch_netcmd(
                std::string("SHOW_MSG ") + message,
                plan_.control.retroarch_netcmd_port)) {
            plan_.control.framecount_osd_last_sent = now;
        }
    }
}

void SessionControlMonitor::handle_heartbeat(
    SessionClientConnection& client,
    const ViewerHeartbeat& heartbeat) {
    client.lifecycle.last_seen = std::chrono::steady_clock::now();
    client.stream_preferences.show_framecount = heartbeat.show_framecount;
    video_.record_heartbeat(client, heartbeat);

    if (heartbeat.display_layout != DisplayLayoutPreference::Auto &&
        heartbeat.display_layout != client.stream_preferences.display_layout) {
        client.stream_preferences.display_layout = heartbeat.display_layout;
        client.hello.display_layout = heartbeat.display_layout;
        if (plan_.game.system_key == "nds") {
            apply_nds_screen_layout(heartbeat.display_layout);
        }
    } else if (heartbeat.display_layout != DisplayLayoutPreference::Auto) {
        client.stream_preferences.display_layout = heartbeat.display_layout;
        client.hello.display_layout = heartbeat.display_layout;
    }

    video_.adapt_to_heartbeat(client, heartbeat);
}

SessionControlMonitor::ClientState SessionControlMonitor::drop_client(
    std::size_t index,
    std::string_view reason) {
    if (remove_viewer(index, reason)) {
        return ClientState::Removed;
    }
    mark_player_disconnected(plan_.clients[index], reason);
    return ClientState::Disconnected;
}

bool SessionControlMonitor::remove_viewer(std::size_t index, std::string_view reason) {
    if (plan_.clients[index].hello.requested_players != 0) {
        return false;
    }

    const auto username = plan_.clients[index].info.username;
    std::cerr
        << "Removing viewer " << static_cast<int>(plan_.clients[index].info.client_id)
        << " (" << username << "): "
        << reason << '\n';
    plan_.link.coordinator.clear_client(plan_.clients[index].info.client_id);
    if (host_hub_ != nullptr) {
        host_hub_->clear_link_client(plan_.clients[index].info.client_id);
    }
    if (plan_.clients[index].info.client_id == plan_.link.cable.client_a() ||
        plan_.clients[index].info.client_id == plan_.link.cable.client_b()) {
        plan_.link.cable.clear();
    }
    media_server_.remove_client(plan_.clients[index].info.client_id);
    clear_connected_client(save_root_, plan_.clients[index].info.client_id, slot_index_);
    plan_.clients.erase(plan_.clients.begin() + static_cast<std::ptrdiff_t>(index));
    record_client_left(
        slot_index_,
        username,
        plan_.game.selected_game_id,
        std::string(reason),
        session_id_);
    return true;
}

void SessionControlMonitor::mark_player_disconnected(SessionClientConnection& client, std::string_view reason) {
    plan_.link.coordinator.clear_client(client.info.client_id);
    if (host_hub_ != nullptr) {
        host_hub_->clear_link_client(client.info.client_id);
    }
    if (client.info.client_id == plan_.link.cable.client_a() ||
        client.info.client_id == plan_.link.cable.client_b()) {
        plan_.link.cable.clear();
    }
    media_server_.remove_client(client.info.client_id);
    clear_connected_client(save_root_, client.info.client_id, slot_index_);
    client.lifecycle.connection_state = SessionConnectionState::Disconnected;
    client.lifecycle.disconnected_at = std::chrono::steady_clock::now();
    client.lifecycle.disconnect_reason = std::string(reason);
    input_router_.neutralize_client(client.info.client_id);
    // Drop this seat's contribution; remaining players own the ceiling.
    video_.release_player(client);

    const auto grace = reconnect_grace_for(client, reconnect_timeout_);
    std::cerr
        << "Player " << static_cast<int>(client.info.client_id)
        << " (" << client.info.username << ") disconnected: "
        << reason;
    if (grace.count() == 0) {
        std::cerr << "; ending seat immediately (client left)\n";
    } else {
        std::cerr << "; reserving seats for " << grace.count() << "s\n";
    }
    record_client_left(
        slot_index_,
        client.info.username,
        plan_.game.selected_game_id,
        std::string(reason),
        session_id_);
}

} // namespace archstreamer
