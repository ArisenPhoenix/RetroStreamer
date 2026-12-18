#pragma once

#include "common/protocol.hpp"
#include "host/input/input_router.hpp"
#include "host/video/media_server.hpp"
#include "host/session/lobby.hpp"
#include "host/session/session_video_controller.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace archstreamer {

class HostSessionHub;

/**
 * Reads the control connections of a running session: heartbeats, leaves and
 * kicks, disc and keyboard requests, and timeouts. SessionVideoController turns
 * the heartbeats into stream quality.
 */
class SessionControlMonitor {
public:
    SessionControlMonitor(
        SessionPlan& plan,
        InputRouter& input_router,
        MediaServer& media_server,
        std::chrono::seconds heartbeat_timeout,
        std::chrono::seconds reconnect_timeout,
        HostSessionHub* host_hub = nullptr,
        std::uint16_t capture_width = 1920,
        std::uint16_t capture_height = 1080,
        std::filesystem::path save_root = {},
        int slot_index = -1,
        std::string session_id = {});

    /** Handles everything pending. Returns why the session should end, if it should. */
    std::optional<std::string> poll();

private:
    /** What became of a client while it was being handled. */
    enum class ClientState {
        Connected,
        /** A player whose seat is kept for a while. */
        Disconnected,
        /** A viewer, erased from the plan: its index now names the next client. */
        Removed,
    };

    std::optional<std::string> poll_admin_disconnects();
    void send_soft_keyboard_request();
    void update_framecount_osd(std::chrono::steady_clock::time_point now);

    /** Sets `end_reason` when what the client sent ends the session. */
    ClientState receive_packets(std::size_t index, std::optional<std::string>& end_reason);
    ClientState handle_leave(
        std::size_t index,
        const ClientSessionLeave& leave,
        std::optional<std::string>& end_reason);
    void handle_packet(SessionClientConnection& client, const PacketPayload& payload);
    void handle_heartbeat(SessionClientConnection& client, const ViewerHeartbeat& heartbeat);

    ClientState drop_client(std::size_t index, std::string_view reason);
    bool remove_viewer(std::size_t index, std::string_view reason);
    void mark_player_disconnected(SessionClientConnection& client, std::string_view reason);

    SessionPlan& plan_;
    InputRouter& input_router_;
    MediaServer& media_server_;
    std::chrono::seconds heartbeat_timeout_;
    std::chrono::seconds reconnect_timeout_;
    std::chrono::steady_clock::time_point started_at_;
    HostSessionHub* host_hub_ = nullptr;
    SessionVideoController video_;
    std::filesystem::path save_root_;
    int slot_index_ = -1;
    std::string session_id_;
};

} // namespace archstreamer
