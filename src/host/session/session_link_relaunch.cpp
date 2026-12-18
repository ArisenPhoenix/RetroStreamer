#include "host/session/session_link_relaunch.hpp"

#include "host/emulator_ipc/retroarch_netcmd.hpp"
#include "host/emulators/retroarch_config_writer.hpp"
#include "host/session/run_helpers.hpp"
#include "host/session/slot_launch.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <thread>
#include <utility>

namespace archstreamer {
namespace {

/** Point audio tracking and the cadence record at the restarted emulator. */
void adopt_relaunched_emulator(const SessionRelaunchContext& ctx) {
    const auto pid = ctx.runtime->emulator().process_id();
    if (!pid.has_value()) {
        return;
    }
    ctx.cadence.claim_emulator_pid(*pid);
    if (ctx.audio_channel != nullptr && ctx.config.media.audio.enabled) {
        ctx.audio_channel->set_emulator_pid(*pid);
        park_session_game_audio(ctx.audio_channel);
    }
}

RetroArchOverrideParams make_relaunch_override_params(
    RetroArchPort players,
    const std::filesystem::path& core_path,
    const SessionRelaunchContext& ctx) {
    RetroArchOverrideParams override_params;
    override_params.first_virtual_joypad_index = ctx.virtual_joypad_index;
    override_params.identities = &ctx.launch_plan.virtual_identities;
    override_params.joypad_driver = ctx.config.pads.retroarch_joypad_driver;
    override_params.players = players;
    override_params.save_profile = &ctx.save_profile;
    override_params.realtime_pacing = ctx.config.media.audio.enabled || ctx.config.media.video.enabled;
    override_params.capture_fullscreen = ctx.capture.present.captures();
    override_params.capture_resolution = ctx.capture.video_resolution;
    const bool have_gpu = ctx.capture.resolved_gpu.has_value();
    override_params.vulkan_gpu_index =
        (!ctx.capture.present.captures() && have_gpu)
            ? ctx.capture.resolved_gpu->vulkan_index
            : -1;
    override_params.system_key = ctx.system_key;
    override_params.core_path = core_path;
    override_params.resolution_scale = ctx.config.emulator.resolution.retroarch_scale;
    override_params.slot_index = ctx.slot;
    override_params.network_cmd_port = ctx.plan.control.retroarch_netcmd_port;
    override_params.display_layout =
        resolve_session_plan_participants(ctx.save_profile.username, ctx.plan).display_layout;
    return override_params;
}

std::optional<std::string> handle_pending_link_promotion(const SessionRelaunchContext& ctx) {
    auto& plan = ctx.plan;
    if (!plan.link.pending_promotion) {
        return std::nullopt;
    }
    plan.link.pending_promotion = false;
    LinkPromotionRequest promotion;
    promotion.logical_host_client_id = plan.link.pending_host_client_id;
    promotion.logical_client_client_id = plan.link.pending_client_client_id;
    promotion.logical_host_username = plan.link.pending_host_username;
    promotion.logical_client_username = plan.link.pending_client_username;
    promotion.system_key = plan.game.system_key;

    auto link_runtime = promote_to_link_runtime(std::move(ctx.runtime), std::move(promotion));
    if (!link_runtime) {
        return "link promotion failed";
    }
    std::cout
        << "session slot " << ctx.slot << ": link runtime "
        << link_runtime->kind_name() << '\n';
    send_retroarch_netcmd(
        "SHOW_MSG Link runtime: peer instance pending",
        plan.control.retroarch_netcmd_port);
    ctx.runtime = std::move(link_runtime);
    return std::nullopt;
}

std::optional<std::string> handle_gb_link_relaunch(const SessionRelaunchContext& ctx) {
    auto& plan = ctx.plan;
    if (ctx.runtime == nullptr ||
        ctx.runtime->launch_config().standalone ||
        !plan.link.cable.consume_relaunch_request()) {
        return std::nullopt;
    }
#if defined(ARCHSTREAMER_DEBUG_GB_LINK)
    const auto link_core = plan.link.cable.pending_core_path();
    if (!link_core.has_value()) {
        return std::nullopt;
    }
    ctx.runtime->stop_emulator();
    auto& relaunch_config = ctx.runtime->launch_config();
    relaunch_config.core_path = *link_core;
    LinkCableBackend::write_dual_gb_core_options();
    apply_retroarch_override_and_env(
        relaunch_config,
        make_relaunch_override_params(
            std::max<RetroArchPort>(ctx.launch_plan.players, 2),
            relaunch_config.core_path,
            ctx),
        ctx.launch_env_request);
    apply_slot_child_environment(relaunch_config, ctx.audio_channel, ctx.gamepads);
    ctx.runtime->start_emulator();
    if (!wait_emulator_running(*ctx.runtime)) {
        return "link cable relaunch failed (RetroArch exited immediately)";
    }
    adopt_relaunched_emulator(ctx);
    send_retroarch_netcmd(
        "SHOW_MSG Link cable active — Cable Club",
        plan.control.retroarch_netcmd_port);
#else
    std::cerr
        << "session slot " << ctx.slot
        << ": link cable relaunch ignored (debug off)\n";
#endif
    return std::nullopt;
}

} // namespace

void SessionLinkRelaunch::request_gba_netplay(GbaNetplayRelaunchRequest request) {
    std::lock_guard lock(gba_netplay_mutex_);
    pending_gba_netplay_ = std::move(request);
}

std::optional<GbaNetplayRelaunchRequest> SessionLinkRelaunch::consume_gba_netplay() {
    std::lock_guard lock(gba_netplay_mutex_);
    if (!pending_gba_netplay_.has_value()) {
        return std::nullopt;
    }
    auto request = std::move(*pending_gba_netplay_);
    pending_gba_netplay_.reset();
    return request;
}

std::optional<std::string> SessionLinkRelaunch::poll(const SessionRelaunchContext& ctx) {
    if (auto reason = handle_pending_link_promotion(ctx); reason.has_value()) {
        return reason;
    }
    if (auto reason = handle_gb_link_relaunch(ctx); reason.has_value()) {
        return reason;
    }
    return handle_gba_netplay(ctx);
}

std::optional<std::string> SessionLinkRelaunch::handle_gba_netplay(const SessionRelaunchContext& ctx) {
    const auto gba = consume_gba_netplay();
    if (!gba.has_value()) {
        return std::nullopt;
    }
    if (ctx.runtime == nullptr || ctx.runtime->launch_config().standalone) {
        std::cerr
            << "session slot " << ctx.slot
            << ": GBA netplay ignored (standalone emulator)\n";
        return std::nullopt;
    }

    // Client connects after host has time to bind --host.
    if (!gba->is_host) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    }
    std::cout
        << "session slot " << ctx.slot << ": GBA netplay relaunch as "
        << (gba->is_host ? "host" : "client")
        << " port=" << gba->port
        << " core=" << gba->core_path << '\n';
    ctx.runtime->stop_emulator();
    auto& relaunch_config = ctx.runtime->launch_config();
    if (!gba->core_path.empty()) {
        relaunch_config.core_path = gba->core_path;
    }
    LinkCableBackend::apply_netplay_launch_args(
        relaunch_config.extra_args,
        gba->is_host,
        gba->port,
        gba->nick);
    apply_retroarch_override_and_env(
        relaunch_config,
        make_relaunch_override_params(
            ctx.launch_plan.players,
            relaunch_config.core_path,
            ctx),
        ctx.launch_env_request);
    apply_slot_child_environment(relaunch_config, ctx.audio_channel, ctx.gamepads);
    ctx.runtime->start_emulator();
    if (!wait_emulator_running(*ctx.runtime, 20)) {
        return "GBA netplay relaunch failed (RetroArch exited immediately)";
    }
    adopt_relaunched_emulator(ctx);
    send_retroarch_netcmd(
        gba->is_host
            ? "SHOW_MSG GBA cable host ready — Cable Club"
            : "SHOW_MSG GBA cable connected — Cable Club",
        ctx.plan.control.retroarch_netcmd_port);
    return std::nullopt;
}

} // namespace archstreamer
