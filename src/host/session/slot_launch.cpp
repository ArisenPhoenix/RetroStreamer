#include "host/session/slot_launch.hpp"

#include "common/participant_role.hpp"
#include "host/client/client_stream_policy.hpp"
#include "host/host_launch_planner.hpp"
#include "host/session/launch_assemble.hpp"
#include "host/session/lobby.hpp"
#include "host/session/run_helpers.hpp"
#ifndef _WIN32
#include "host/input/linux_uinput_isolation.hpp"
#endif

#include <iostream>
#include <stdexcept>
#include <utility>

namespace archstreamer {

bool should_use_slot_streaming_sink(const std::string& audio_source) {
    if (audio_source.empty()) {
        return true;
    }
    if (!audio_source.ends_with(".monitor")) {
        return false;
    }
    const auto sink = audio_source.substr(0, audio_source.size() - 8);
    return StreamingAudioSink::is_streaming_sink_name(sink);
}

int parse_virtual_display_number(const std::string& virtual_display) {
    if (virtual_display.empty() || virtual_display.front() != ':') {
        return 99;
    }
    try {
        return std::stoi(virtual_display.substr(1));
    } catch (const std::exception&) {
        return 99;
    }
}

void apply_product_id_base(std::vector<VirtualGamepadIdentity>& identities, std::uint16_t base) {
    constexpr std::uint16_t kDefault = 0xa517;
    for (auto& identity : identities) {
        const auto extra = identity.product_id >= kDefault
            ? static_cast<std::uint16_t>(identity.product_id - kDefault)
            : std::uint16_t{0};
        identity.product_id = static_cast<std::uint16_t>(base + extra);
    }
}

SlotLaunchEnvironment prepare_slot_launch_environment(
    HostAppConfig& config,
    RetroArchLaunchConfig& launch_config,
    int slot,
    bool host_plays_locally,
    const SessionId& session_id,
    CadenceResourceLease& lease) {
    SlotLaunchEnvironment env;
    env.session.present = resolve_session_present_target(config, launch_config);
    env.session.request.stream_media = config.media.audio.enabled || config.media.video.enabled;
    env.session.request.stream_audio = config.media.audio.enabled;
    env.session.request.host_plays_locally = host_plays_locally;
    env.session.request.ignore_devices = *config.pads.ignore_controller;
    env.xtest_display = env.session.present.uses_pipewire()
        ? lease.claim_next(cadence::resource::kXtestDisplay)
        : env.session.present.display;
    bind_session_plug(env.session.request, env.session.present, config, env.xtest_display);
    if (!session_id.empty()) {
        env.session.request.session_id = session_id;
        if (env.session.present.captures()) {
            register_session_xtest_display(session_id, env.xtest_display);
            std::cout
                << "session slot " << slot << ": session " << session_id
                << " XTest lease " << env.xtest_display << '\n';
        }
    }

    const auto gpu = resolve_session_gpu_selection(
        config.gpu,
        env.session.present,
        "session slot " + std::to_string(slot) + ": ");
    env.session.gpu = std::move(gpu);
    apply_session_gpu_to_launch_request(env.session.request, env.session.gpu);
    return env;
}

void apply_slot_child_environment(
    RetroArchLaunchConfig& launch_config,
    const SessionAudioChannel* audio_channel,
    const HostVirtualGamepadBus* gamepads) {
    ProcessEnvironment env;
    env.merge_pairs(launch_config.environment);
    for (const auto& key : launch_config.unset_environment) {
        env.add_unset(key);
    }
    // Channel owns the authoritative Pulse identity for this slot.
    if (audio_channel != nullptr) {
        env.merge(audio_channel->launch_env());
    }
#ifndef _WIN32
    // The host holds an exclusive grab on this slot's pads. Without the inherited
    // fds the emulator opens the nodes itself and never sees a button press.
    contribute_isolated_pad_environment(env, gamepads);
#else
    (void)gamepads;
#endif
    launch_config.environment = std::move(env.entries);
    launch_config.unset_environment = std::move(env.unset);
}

void prepare_slot_backend(const SlotBackendPrepareRequest& req) {
    try {
        req.backend.input.devices.keyboard.standalone_soft_keyboard =
            req.plan.control.soft_keyboard;
        const auto result = prepare_session_emulator_backend(
            req.backend,
            SessionBackendPrepareOptions{
                req.slot,
                false,
                session_prefers_switch_handheld_mode(req.plan),
                req.plan.control.retroarch_netcmd_port,
                req.keyboard,
            });
        if (result.soft_keyboard) {
            req.plan.control.soft_keyboard = result.soft_keyboard;
        }
    } catch (const std::runtime_error& error) {
        send_error_to_session_clients(req.plan, error.what());
        throw;
    }
}

void print_session_info(
    int slot,
    const HostLaunchPlan& launch_plan,
    const RetroArchLaunchConfig& launch_config,
    const HostAppConfig& config,
    const SaveProfile& save_profile) {
    std::cout
        << "session slot " << slot << ": selected game " << launch_plan.game_id
        << "\nRetroArch: " << launch_config.retroarch_path
        << "\nCore:      " << launch_config.core_path
        << "\nContent:   " << launch_config.content_path
        << "\nMode:      " << session_mode_name(launch_plan.session_mode)
        << "\nPlayers:   " << static_cast<int>(launch_plan.players)
        << "\nHostRole:  " << participant_role_name(config.host_role)
        << "\nJoypad:    " << config.pads.retroarch_joypad_driver
        << "\nUser:      " << save_profile.username
        << '\n';
}

void publish_slot_client_presence(
    const std::filesystem::path& save_root,
    int slot,
    ClientId client_id,
    const ClientHello& hello,
    const SessionPlan& plan) {
    auto info = ClientInfo{};
    info.client_id = client_id;
    info.username = hello.username;
    publish_connected_client(
        save_root,
        make_connected_client_presence(
            std::move(info),
            slot,
            plan.game.selected_game_id,
            "session",
            hello.requested_players > 0));
}

} // namespace archstreamer
