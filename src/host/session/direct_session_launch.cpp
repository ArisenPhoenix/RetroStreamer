#include "host/session/direct_session_launch.hpp"

#include "common/catalog_presenter.hpp"
#include "common/cli_common.hpp"
#include "common/participant_role.hpp"
#include "host/db/cadence_resource_lease.hpp"
#include "host/admin/cadence_session_events.hpp"
#include "host/session/live_session_join.hpp"
#include "host/input/input_router.hpp"
#include "host/contracts/launch.hpp"
#include "host/emulators/nds/melonds_backend.hpp"
#include "host/input/pad_plan.hpp"
#include "host/emulators/retroarch_config_writer.hpp"
#include "host/emulators/retroarch_resolve.hpp"
#include "host/session/emulator_backend.hpp"
#include "host/session/launch_assemble.hpp"
#include "host/session/run_helpers.hpp"
#include "host/input/soft_keyboard_host.hpp"
#include "host/emulators/switch/switch_backend.hpp"
#include "host/input/virtual_gamepad.hpp"
#include "host/input/virtual_joypad_resolve.hpp"

#include <algorithm>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace archstreamer {

std::optional<SessionLaunchContext> prepare_direct_session_context(
    HostAppConfig& config,
    GameCatalog& catalog,
    const GameList& list,
    const std::optional<HostPlayerControllerIdentity>& bridge_identity) {
    const auto game_id = select_game_for_launch(list, *config.game.selector);
    if (!game_id.has_value()) {
        std::cerr << "Game not found: " << *config.game.selector << '\n';
        return std::nullopt;
    }
    const auto selected_game = game_info_for(list, *game_id);
    if (!selected_game.has_value()) {
        throw std::runtime_error("selected game is missing from game list");
    }

    if (config.username.empty()) {
        config.username = default_cli_username();
    }
    auto launch_plan = launch_plan_for_direct(
        *selected_game,
        config.session_mode,
        config.players,
        config.username,
        bridge_identity);

    if (launch_plan.save_username.empty()) {
        launch_plan.save_username = default_cli_username();
    }
    if (!valid_username(launch_plan.save_username)) {
        throw std::runtime_error("save username must be 1-64 characters and contain only letters, numbers, underscores, or hyphens");
    }
    if (launch_plan.virtual_identities.size() < launch_plan.players) {
        launch_plan.virtual_identities.resize(launch_plan.players);
    }

    return prepare_session_launch_context(
        config,
        catalog,
        std::move(launch_plan));
}



void print_direct_launch_summary(
    const HostAppConfig& config,
    const HostLaunchPlan& launch_plan,
    const SaveProfile& save_profile,
    const RetroArchLaunchConfig& launch_config,
    const std::vector<MediaClientStream>& media_streams,
    const std::string& capture_display) {
    std::cout
        << "Selected game: " << launch_plan.game_id
        << "\nRetroArch: " << launch_config.retroarch_path
        << "\nCore:      " << launch_config.core_path
        << "\nContent:   " << launch_config.content_path
        << "\nMode:      " << session_mode_name(launch_plan.session_mode)
        << "\nPlayers:   " << static_cast<int>(launch_plan.players)
        << "\nHostRole:  " << participant_role_name(config.host_role)
        << "\nJoypad:    " << config.pads.retroarch_joypad_driver
        << "\nUser:      " << save_profile.username
        << "\nSaves:     " << save_profile.savefile_directory
        << "\nStates:    " << save_profile.savestate_directory
        << '\n';
    for (const auto& stream : media_streams) {
        if (!stream.endpoint.video_uri.empty()) {
            std::cout
                << "Video:     client " << static_cast<int>(stream.client_id)
                << " " << stream.endpoint.video_uri
                << " from display " << capture_display
                << " at " << config.media.video.resolution << '\n';
        }
        if (!stream.endpoint.audio_uri.empty()) {
            std::cout
                << "Audio:     client " << static_cast<int>(stream.client_id)
                << " " << stream.endpoint.audio_uri;
            if (!config.media.audio.source.empty()) {
                std::cout << " from " << config.media.audio.source;
            }
            std::cout
                << " via "
                << (config.media.audio.backend == AudioCaptureBackend::PipeWire
                        ? "pipewire"
                        : config.media.audio.backend == AudioCaptureBackend::Wasapi ? "wasapi"
                                                                             : "pulse")
                << '\n';
        }
    }
    for (RetroArchPort port = 0; port < launch_plan.players; ++port) {
        const auto identity = identity_for_port(launch_plan.virtual_identities, port);
        std::cout
            << "Virtual:   P" << static_cast<int>(port) + 1
            << " " << identity.name << " P" << static_cast<int>(port) + 1
            << " " << hex_vid_pid(
                identity.vendor_id,
                static_cast<std::uint16_t>(identity.product_id + port))
            << '\n';
    }
    if (config.pads.ignore_controller.has_value()) {
        std::cout << "Ignoring:  " << *config.pads.ignore_controller << '\n';
    }
}

std::string direct_emulator_command(
    const RetroArchLaunchConfig& launch_config,
    const ResolvedRetroArch& resolved_retroarch) {
    std::string command;
    for (const auto& arg : launch_config.command_prefix) {
        if (!command.empty()) {
            command.push_back(' ');
        }
        command += arg;
    }
    if (launch_config.standalone) {
        if (!command.empty()) {
            command.push_back(' ');
        }
        command += launch_config.core_path.string();
        for (const auto& arg : launch_config.standalone_args_before_content) {
            command.push_back(' ');
            command += arg;
        }
        for (const auto& arg : launch_config.extra_args) {
            command.push_back(' ');
            command += arg;
        }
        command.push_back(' ');
        command += launch_config.content_path.string();
        return command;
    }

    if (command.empty()) {
        command = resolved_retroarch.display_path;
    }
    for (const auto& arg : launch_config.extra_args) {
        command.push_back(' ');
        command += arg;
    }
    command += " -L ";
    command += launch_config.core_path.string();
    command.push_back(' ');
    command += launch_config.content_path.string();
    return command;
}

void log_direct_emulator_command(
    const RetroArchLaunchConfig& launch_config,
    const ResolvedRetroArch& resolved_retroarch) {
    std::cout
        << (launch_config.standalone ? "Launching standalone emulator..." : "Launching RetroArch...")
        << "\nCommand: " << direct_emulator_command(launch_config, resolved_retroarch) << '\n';
}

void print_input_seats(const SeatAssignment& seats) {
    std::cout << "Input seats: " << seats.seats.size() << '\n';
    for (const auto& seat : seats.seats) {
        std::cout
            << "  client " << static_cast<int>(seat.client_id)
            << " local P" << static_cast<int>(seat.local_player) + 1
            << " -> RetroArch P" << static_cast<int>(seat.retroarch_port) + 1 << '\n';
    }
}

DirectCadenceSession open_direct_cadence_session(
    const HostLaunchPlan& launch_plan,
    HostAppConfig& config) {
    DirectCadenceSession opened;
    std::ostringstream detail;
    detail << session_mode_name(launch_plan.session_mode) << " direct";
    opened.tracker.begin(
        0,
        launch_plan.save_username,
        launch_plan.game_id,
        {},
        detail.str());
    if (!opened.tracker.active()) {
        throw std::runtime_error("cadence unavailable; cannot allocate session resources");
    }
    auto lease = opened.tracker.leases();
    lease.set_pools(cadence_resource_pools_from(config.media));
    opened.grant = allocate_session_resources(lease, SessionResourceNeed{});
    apply_session_resource_grant(config.media, opened.grant);
    return opened;
}

void attach_direct_cadence_emulator(
    CadenceSessionTracker& cadence_tracker,
    const HostLaunchPlan& launch_plan,
    const SessionRuntime& session_runtime) {
    if (const auto pid = session_runtime.emulator().process_id(); pid.has_value()) {
        cadence_tracker.claim_emulator_pid(*pid);
    }
    std::ostringstream detail;
    detail << session_mode_name(launch_plan.session_mode) << " direct";
    record_session_started(
        0,
        launch_plan.save_username,
        launch_plan.game_id,
        detail.str(),
        cadence_tracker.session_id());
}

void end_direct_cadence_session(
    CadenceSessionTracker& cadence_tracker,
    const HostLaunchPlan& launch_plan,
    std::string_view end_reason) {
    record_session_ended(
        0,
        launch_plan.save_username,
        launch_plan.game_id,
        end_reason,
        cadence_tracker.session_id());
    cadence_tracker.end(end_reason);
}

EmulatorLaunchEnvRequest build_launch_env_request(
    const HostAppConfig& config,
    const PresentTarget& present,
    bool host_plays_locally,
    CadenceResourceLease& lease) {
    EmulatorLaunchEnvRequest launch_env_request;
    launch_env_request.host_plays_locally = host_plays_locally;
    launch_env_request.stream_media = config.media.audio.enabled || config.media.video.enabled;
    launch_env_request.stream_audio = config.media.audio.enabled;
    launch_env_request.ignore_devices = *config.pads.ignore_controller;
    const auto xtest_display = present.uses_pipewire()
        ? lease.claim_next(cadence::resource::kXtestDisplay)
        : present.display;
    bind_session_plug(launch_env_request, present, config, xtest_display);
    launch_env_request.session_id = lease.session_id();
    return launch_env_request;
}


SessionGpuSelection prepare_direct_gpu(
    const HostAppConfig& config,
    EmulatorLaunchEnvRequest& launch_env_request,
    const PresentTarget& present) {
    auto gpu_selection = resolve_session_gpu_selection(
        config.gpu,
        present,
        {},
        /*detailed_logging=*/true);
    apply_session_gpu_to_launch_request(launch_env_request, gpu_selection);
    return gpu_selection;
}

SessionLaunchEnvironment prepare_direct_launch_environment(
    HostAppConfig& config,
    RetroArchLaunchConfig& launch_config,
    bool host_plays_locally,
    CadenceResourceLease& lease) {
    auto present = resolve_session_present_target(config, launch_config);
    auto request = build_launch_env_request(config, present, host_plays_locally, lease);
    auto gpu = prepare_direct_gpu(config, request, present);
    return SessionLaunchEnvironment{
        std::move(present),
        std::move(request),
        std::move(gpu),
    };
}

void prepare_direct_backend(
    SessionBackendPrepareContext& backend,
    VirtualKeyboard& keyboard,
    std::uint16_t netcmd_port) {
    const auto result = prepare_session_emulator_backend(
        backend,
        SessionBackendPrepareOptions{
            0,
            true,
            false,
            netcmd_port,
            &keyboard,
        });
    if (result.soft_keyboard) {
        backend.input.devices.keyboard.standalone_soft_keyboard = result.soft_keyboard;
    }
}

} // namespace archstreamer
