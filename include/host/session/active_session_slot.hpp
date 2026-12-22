#pragma once

#include "host/admin/host_app_config.hpp"
#include "host/session/host_session_hub.hpp"
#include "host/input/input_router.hpp"
#include "host/input/input_router_demux.hpp"
#include "host/contracts/launch.hpp"
#include "host/video/media_server.hpp"
#include "host/input/network_input_receiver.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/emulators/switch/ryujinx_startup_watchdog.hpp"
#include "host/session/control_monitor.hpp"
#include "host/session/launch_assemble.hpp"
#include "host/session/launch_types.hpp"
#include "host/session/lobby.hpp"
#include "host/session/runtime.hpp"
#include "host/session/session_join_queue.hpp"
#include "host/session/session_link_relaunch.hpp"
#include "host/session/slot_lease.hpp"
#include "host/session/touch_area_tracker.hpp"
#include "host/session/types.hpp"
#include "host/video/capture_platform.hpp"
#include "host/audio/streaming_audio_sink.hpp"
#include "host/audio/audio_channel.hpp"
#include "host/db/cadence_session_tracker.hpp"
#include "host/input/virtual_keyboard.hpp"
#include "host/input/virtual_touchscreen.hpp"
#include "host/hardware/default_host_platform.hpp"
#include "client/controller_manager.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace archstreamer {

class GameCatalog;
struct LocalControllerBridge;
class ControllerDevice;
struct SessionBackendState;
class SessionLoopCadence;

struct ActiveSessionSlotConfig {
    int slot_index = 0;
    /** Holds slot_index against every other host process for the slot's lifetime. */
    SessionSlotLease slot_lease;
    /** Lobby / SessionManager identity (distinct from cadence row until aligned). */
    SessionId session_id;
    HostAppConfig host_config;
    SessionPlan plan;
    HostLaunchPlan launch_plan;
    GameCatalog* catalog = nullptr;
    GameList game_list;
    HostSessionHub* hub = nullptr;
    InputRouterDemux* input_demux = nullptr;
    StreamingAudioSink* streaming_audio = nullptr;
    std::optional<ControllerDevice> bridge_device;
    std::function<bool()> should_stop;
};

/**
 * One live play session: own emulator, capture/media, pads, and control clients.
 * Runs on a dedicated thread; HostApp accepts TCP and routes joins / new SP slots.
 */
class ActiveSessionSlot {
public:
    explicit ActiveSessionSlot(ActiveSessionSlotConfig config);
    ~ActiveSessionSlot();

    ActiveSessionSlot(const ActiveSessionSlot&) = delete;
    ActiveSessionSlot& operator=(const ActiveSessionSlot&) = delete;

    void start();
    void request_stop();
    bool finished() const { return finished_.load(); }
    void join();

    int slot_index() const { return config_.slot_index; }
    const SessionId& session_id() const { return config_.session_id; }
    SessionPlan& plan() { return config_.plan; }
    const SessionPlan& plan() const { return config_.plan; }
    bool is_multiplayer() const {
        return config_.plan.game.session_mode == GameSessionMode::Multiplayer;
    }

    /** Read-only diagnostics for Lobby / HostApp / UI. */
    SessionStatusSnapshot status_snapshot() const;

    /**
     * Ask the orchestrator to tear this session down (self-kill path).
     * SessionManager / Lobby apply DestroySession when they see the reason.
     */
    void request_destroy(std::string reason);

    /** Queue an already-handshaken late viewer / reconnect stream for this slot. */
    void enqueue_join(PendingSessionJoin join);

    /** After GBA Link match: relaunch this slot's RetroArch as netplay host or client. */
    void request_gba_netplay_relaunch(GbaNetplayRelaunchRequest request);

    MediaServer* media_server() { return media_server_.get(); }
    InputRouter* input_router() { return input_router_.get(); }
    std::size_t& media_index() { return media_index_; }

private:
    void thread_main();
    void run_session();
    void print_session_data(int slot, const SessionPlan& plan);
    void cleanup(
        int slot,
        SessionBackendState& backends,
        const std::string& admin_stop_reason,
        std::optional<std::string> session_end_reason,
        const std::function<bool()>& should_stop);

    void register_input_clients();
    void unregister_input_clients();
    void shutdown_media_and_clients(const std::string& end_reason);
    void poll_while(
        const std::function<bool()>& should_stop,
        std::optional<std::string>& session_end_reason,
        const SessionRelaunchContext& relaunch_ctx,
        SessionLoopCadence& loop_cadence);

    /** nullopt = keep running; set = end session with this reason. */
    std::optional<std::string> poll_session_monitor_stop();

    ActiveSessionSlotConfig config_;
    std::thread worker_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> finished_{false};
    mutable std::mutex destroy_mutex_;
    std::optional<std::string> request_destroy_reason_;

    SessionJoinQueue joins_;
    SessionLinkRelaunch link_relaunch_;

    std::unique_ptr<HostVirtualGamepadBus> gamepads_;
    std::unique_ptr<VirtualKeyboard> keyboard_;
    std::unique_ptr<InputRouter> input_router_;
    /** Only for systems with touch; null otherwise. */
    std::shared_ptr<VirtualTouchscreen> touchscreen_;
    TouchAreaTracker touch_area_;
    /** Owns per-slot Pulse sink + application.id for concurrent audio. */
    std::unique_ptr<SessionAudioChannel> audio_channel_;
    std::unique_ptr<MediaServer> media_server_;
    std::unique_ptr<SessionRuntime> session_runtime_;
    std::optional<SessionControlMonitor> session_monitor_;

    struct RyujinxData {
        std::optional<std::filesystem::path> ryujinx_control_root;
        std::vector<ArchStreamerSdlPad> ryujinx_control_pads;
        std::string ryujinx_control_filter;
        int ryujinx_reassert_remaining = 0;
        std::chrono::steady_clock::time_point ryujinx_next_reassert;
        /** Ends the session when Ryujinx never reaches loading the game. */
        std::optional<RyujinxStartupWatchdog> startup_watchdog;
    };

    RyujinxData ryujinx;

    SaveProfile save_profile_;
    std::string system_key_;
    std::size_t media_index_ = 0;
    std::string local_view_uri_;
    PresentTarget present_;
    HostAppConfig slot_config_;
    /** True after cadence session_started until session_ended is recorded. */
    bool cadence_session_live_ = false;
    CadenceSessionTracker cadence_tracker_;
};

/** Clamp host max concurrent SP slots (also multi lobby size). */
inline std::uint8_t clamp_max_session_slots(std::uint8_t clients) {
    if (clients < 2) {
        return 2;
    }
    if (clients > MaxConcurrentSessionSlots) {
        return MaxConcurrentSessionSlots;
    }
    return clients;
}

} // namespace archstreamer
