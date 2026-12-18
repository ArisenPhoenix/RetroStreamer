#pragma once

#include "host/admin/host_app_config.hpp"
#include "host/session/host_session_hub.hpp"
#include "host/input/input_router.hpp"
#include "host/input/input_router_demux.hpp"
#include "host/contracts/launch.hpp"
#include "host/video/media_server.hpp"
#include "host/emulator_ipc/melonds_ctrl_client.hpp"
#include "host/input/network_input_receiver.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/emulators/switch/ryujinx_startup_watchdog.hpp"
#include "host/session/control_monitor.hpp"
#include "host/session/launch_assemble.hpp"
#include "host/session/launch_types.hpp"
#include "host/session/lobby.hpp"
#include "host/session/runtime.hpp"
#include "host/session/slot_lease.hpp"
#include "host/session/types.hpp"
#include "host/video/capture_platform.hpp"
#include "host/audio/streaming_audio_sink.hpp"
#include "host/audio/audio_channel.hpp"
#include "host/db/cadence_session_tracker.hpp"
#include "host/input/virtual_keyboard.hpp"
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
#include <queue>
#include <string>
#include <thread>
#include <utility>

namespace archstreamer {

class GameCatalog;
struct LocalControllerBridge;
class ControllerDevice;
struct SessionBackendState;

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
    void publish_connected_presence(
        ClientId client_id,
        const ClientHello& hello,
        const SessionPlan& plan) const;
    SessionClientConnection* attach_pending_join(
        ClientId client_id,
        std::uint64_t udp_session_token,
        const MediaEndpoint& endpoint,
        SessionClientConnection* reconnecting_client,
        PendingSessionJoin& pending,
        SessionPlan& plan);

    void cleanup(
        int slot,
        SessionBackendState& backends,
        const std::string& admin_stop_reason,
        std::optional<std::string> session_end_reason,
        const std::function<bool()>& should_stop);

    void drain_pending_joins();
    void register_input_clients();
    void unregister_input_clients();
    void shutdown_media_and_clients(const std::string& end_reason);
    std::optional<GbaNetplayRelaunchRequest> consume_gba_netplay_relaunch();

    /** Locals needed by mid-session RetroArch relaunches (GB link / GBA netplay). */
    struct RelaunchContext {
        SessionCaptureDevices capture;
        EmulatorLaunchEnvRequest* launch_env_request = nullptr;
    };
    void poll_while(
        const std::function<bool()>& should_stop,
        std::optional<std::string>& session_end_reason,
        const RelaunchContext& relaunch_ctx);

    /**
     * Add this slot's audio identity and held pads to the emulator environment.
     * Needed before every start: building the launch env replaces the old one.
     */
    void apply_slot_child_environment(RetroArchLaunchConfig& launch_config) const;
    /** Point audio tracking and the cadence record at the restarted emulator. */
    void adopt_relaunched_emulator();

    RetroArchOverrideParams make_relaunch_override_params(
        RetroArchPort players,
        const std::filesystem::path& core_path,
        const RelaunchContext& ctx) const;

    /** nullopt = keep running; set = end session with this reason. */
    std::optional<std::string> poll_session_monitor_stop();
    std::optional<std::string> handle_pending_link_promotion();
    std::optional<std::string> handle_gb_link_relaunch(const RelaunchContext& ctx);
    std::optional<std::string> handle_gba_netplay_relaunch(const RelaunchContext& ctx);

    ActiveSessionSlotConfig config_;
    std::thread worker_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> finished_{false};
    mutable std::mutex destroy_mutex_;
    std::optional<std::string> request_destroy_reason_;

    std::mutex join_mutex_;
    std::queue<PendingSessionJoin> pending_joins_;

    std::mutex gba_netplay_mutex_;
    std::optional<GbaNetplayRelaunchRequest> pending_gba_netplay_;

    std::unique_ptr<HostVirtualGamepadBus> gamepads_;
    std::unique_ptr<VirtualKeyboard> keyboard_;
    std::unique_ptr<InputRouter> input_router_;
    /** Persistent melonDS ctrl socket for remoted stylus (TouchInput). */
    std::unique_ptr<MelonDsCtrlClient> melonds_touch_ctrl_;
    /** Last DS screen layout broadcast to clients (for change detection + late joins). */
    std::optional<DsScreenLayout> last_ds_screen_layout_;
    std::chrono::steady_clock::time_point last_ds_screen_query_{};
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
    std::size_t virtual_joypad_index_ = 0;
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

/** Display number out of a `:N` string; 99 when unparseable. */
int parse_virtual_display_number(const std::string& virtual_display);

/** Set virtual pad product ids from a cadence-claimed base. */
void apply_product_id_base(std::vector<VirtualGamepadIdentity>& identities, std::uint16_t base);

} // namespace archstreamer
