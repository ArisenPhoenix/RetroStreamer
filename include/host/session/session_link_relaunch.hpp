#pragma once

#include "host/admin/host_app_config.hpp"
#include "host/audio/audio_channel.hpp"
#include "host/contracts/launch.hpp"
#include "host/db/cadence_session_tracker.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/hardware/default_host_platform.hpp"
#include "host/link_cable_backend.hpp"
#include "host/session/launch_assemble.hpp"
#include "host/session/launch_types.hpp"
#include "host/session/runtime.hpp"
#include "host/session/types.hpp"
#include "host/video/capture_platform.hpp"

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace archstreamer {

/** The running session a link restart works on. Lives as long as its main loop. */
struct SessionRelaunchContext {
    int slot = 0;
    SessionPlan& plan;
    const HostLaunchPlan& launch_plan;
    const HostAppConfig& config;
    const SaveProfile& save_profile;
    const std::string& system_key;
    std::size_t virtual_joypad_index = 0;
    SessionCaptureDevices capture;
    const EmulatorLaunchEnvRequest& launch_env_request;
    /** Promotion to a link runtime replaces the owner, so not just a pointer. */
    std::unique_ptr<SessionRuntime>& runtime;
    const HostVirtualGamepadBus* gamepads = nullptr;
    SessionAudioChannel* audio_channel = nullptr;
    CadenceSessionTracker& cadence;
};

/** Restarts a slot's emulator as one end of a game link once players matched. */
class SessionLinkRelaunch {
public:
    /** Called by the hub from another thread; picked up by the next poll(). */
    void request_gba_netplay(GbaNetplayRelaunchRequest request);
    /** nullopt = keep running; set = end the session with this reason. */
    std::optional<std::string> poll(const SessionRelaunchContext& ctx);

private:
    std::optional<GbaNetplayRelaunchRequest> consume_gba_netplay();
    std::optional<std::string> handle_gba_netplay(const SessionRelaunchContext& ctx);

    std::mutex gba_netplay_mutex_;
    std::optional<GbaNetplayRelaunchRequest> pending_gba_netplay_;
};

} // namespace archstreamer
