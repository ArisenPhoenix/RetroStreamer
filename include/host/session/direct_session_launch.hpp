#pragma once

#include "common/protocol.hpp"
#include "host/db/cadence_resource_lease.hpp"
#include "host/db/cadence_session_tracker.hpp"
#include "host/catalog/game_catalog.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/host_launch_planner.hpp"
#include "host/video/media_server.hpp"
#include "host/emulator_ipc/melonds_ctrl_client.hpp"
#include "host/emulators/retroarch_process.hpp"
#include "host/emulators/retroarch_resolve.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/session/backend_state.hpp"
#include "host/session/launch_types.hpp"
#include "host/session/runtime.hpp"
#include "host/input/virtual_keyboard.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

class InputRouter;

std::optional<SessionLaunchContext> prepare_direct_session_context(
    HostAppConfig& config,
    GameCatalog& catalog,
    const GameList& list,
    const std::optional<HostPlayerControllerIdentity>& bridge_identity);

void print_direct_launch_summary(
    const HostAppConfig& config,
    const HostLaunchPlan& launch_plan,
    const SaveProfile& save_profile,
    const RetroArchLaunchConfig& launch_config,
    const std::vector<MediaClientStream>& media_streams,
    const std::string& capture_display);

void log_direct_emulator_command(
    const RetroArchLaunchConfig& launch_config,
    const ResolvedRetroArch& resolved_retroarch);

void print_input_seats(const SeatAssignment& seats);

struct DirectCadenceSession {
    CadenceSessionTracker tracker;
    SessionResourceGrant grant;
};

/** Begin the cadence session and allocate names before the emulator starts. */
DirectCadenceSession open_direct_cadence_session(
    const HostLaunchPlan& launch_plan,
    HostAppConfig& config);

void attach_direct_cadence_emulator(
    CadenceSessionTracker& cadence_tracker,
    const HostLaunchPlan& launch_plan,
    const SessionRuntime& session_runtime);

void end_direct_cadence_session(
    CadenceSessionTracker& cadence_tracker,
    const HostLaunchPlan& launch_plan,
    std::string_view end_reason);

SessionLaunchEnvironment prepare_direct_launch_environment(
    HostAppConfig& config,
    RetroArchLaunchConfig& launch_config,
    bool host_plays_locally,
    CadenceResourceLease& lease);

void prepare_direct_backend(
    SessionBackendPrepareContext& backend,
    VirtualKeyboard& keyboard,
    std::uint16_t netcmd_port);

} // namespace archstreamer
