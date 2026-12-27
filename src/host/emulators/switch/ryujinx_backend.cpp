#include "host/emulators/switch/switch_backend.hpp"

#include "host/input/pad_plan.hpp"
#include "host/emulators/standalone_emulator.hpp"
#include "host/emulators/switch/ldn_net_isolation.hpp"
#include "host/emulators/switch/ryujinx_game_cache.hpp"
#include "host/emulators/switch/switch_content_format.hpp"
#include "host/emulators/switch/switch_title_id.hpp"

#include <stdexcept>

namespace archstreamer {

SwitchBackendPrepResult RyujinxBackend::prepare(
    RetroArchLaunchConfig& launch_config,
    SwitchBackendPrepContext ctx) {
    // Ryujinx only opens NSP/XCI; a .nsz hangs it on a dialog before the game loads.
    if (const auto unsupported =
            ryujinx_unsupported_content_message(launch_config.content_path, ctx.uses_m3m_map)) {
        throw std::runtime_error(*unsupported);
    }

    SwitchBackendPrepResult result;
    apply_common_prep(launch_config, ctx, result);
    result.ryujinx_docked_mode = !ctx.prefer_handheld_mode;

#if !defined(_WIN32)
    // Dual same-host LDN: isolate each Ryujinx in a firejail netns on asldnbr0.
    auto ldn_prefix = ldn_firejail_command_prefix(ctx.slot_index);
    if (!ldn_prefix.empty()) {
        launch_config.network_namespace_prefix = std::move(ldn_prefix);
    }
    const auto lan_iface = ldn_guest_interface_name();
#else
    const std::string lan_iface;
#endif

    auto ryujinx_user = prepare_ryujinx_user_profile(
        ctx.save_profile,
        /*enable_ldn_mitm=*/true,
        ctx.resolution_scale,
        !ctx.prefer_handheld_mode,
        ctx.profile_display_name,
        lan_iface,
        ctx.game_id,
        ctx.content_stem,
        ctx.title_id,
        ctx.texture_pack);
    auto pad_plan = resolve_exclusive_pad_plan(
        ctx.players,
        ctx.verbose,
        ctx.product_id_base,
        result.resolved_pads,
        ctx.ignore_controller);
    result.resolved_pads = pad_plan.pads;
    result.pad_plan = pad_plan;
    // exclusive_filter is the own-pad keep list (diagnostics); launch IGNORE comes from
    // pad_plan.ignore_devices via apply_pad_plan.
    configure_ryujinx_archstreamer_controls(
        ryujinx_user, pad_plan.pads, pad_plan.exclusive_filter);
    result.ryujinx_profile = std::move(ryujinx_user);
    launch_config.standalone_args_before_content = {"--fullscreen"};
    if (ctx.rom_has_several_games) {
        // Without it Ryujinx starts the first game on the cartridge.
        launch_config.standalone_args_before_content.insert(
            launch_config.standalone_args_before_content.end(),
            {"-i", normalize_switch_title_id(ctx.title_id)});
    }

    if (!ctx.title_id.empty()) {
        seed_ryujinx_game_cache_from_shared(result.ryujinx_profile->data_root, ctx.title_id);
    }
    return result;
}

void RyujinxBackend::assign_launch_env_profile(
    EmulatorLaunchEnvRequest& env,
    SwitchBackendPrepResult& prep) const {
    if (prep.ryujinx_profile.has_value()) {
        env.profile_env.merge_pairs(ryujinx_launch_environment(*prep.ryujinx_profile));
    }
    if (prep.pad_plan.has_value()) {
        env.plug.seat = std::move(prep.pad_plan);
    }
}

} // namespace archstreamer
