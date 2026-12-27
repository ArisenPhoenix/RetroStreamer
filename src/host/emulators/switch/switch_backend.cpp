#include "host/emulators/switch/switch_backend.hpp"

#include "host/input/pad_plan.hpp"
#include "host/emulators/switch/ryujinx_game_cache.hpp"
#include "host/emulators/switch/switch_title_id.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <string>
#include <string_view>

namespace archstreamer {
namespace {

bool name_looks_like_ryujinx(std::string_view name) {
    std::string lower(name);
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return lower.find("ryujinx") != std::string::npos;
}

} // namespace

void SwitchBackend::after_exit(const SaveProfile& profile, std::string_view title_id) const {
    if (!title_id.empty()) {
        merge_ryujinx_game_cache_to_shared(
            profile.user_directory / "ryujinx" / "xdg-config" / "Ryujinx", title_id);
    }
}

void SwitchBackend::apply_common_prep(
    RetroArchLaunchConfig& launch_config,
    SwitchBackendPrepContext& ctx,
    SwitchBackendPrepResult& result) const {
    result.resolved_pads = std::move(ctx.resolved_pads);

    if (result.resolved_pads.empty()) {
        result.resolved_pads = find_archstreamer_sdl_pads(
            ctx.players,
            ctx.ignore_controller,
            ctx.verbose,
            ctx.product_id_base);
    }

    if (ctx.graphics_api == GraphicsApiPreference::OpenGL) {
        result.force_opengl = true;
    } else if (ctx.graphics_api == GraphicsApiPreference::Vulkan) {
        if (ctx.present.uses_virtualgl()) {
            std::cerr << "Warning: VirtualGL path cannot present Vulkan; using OpenGL.\n";
            result.force_opengl = true;
        } else {
            result.force_vulkan = true;
        }
    } else if (ctx.present.uses_virtualgl()) {
        result.force_opengl = true;
    } else if (ctx.present.uses_pipewire()) {
        result.force_vulkan = true;
    }

    launch_config.quiet_stdio = !ctx.verbose;
}

std::unique_ptr<SwitchBackend> make_switch_backend(
    const ResolvedStandaloneEmulator& runtime) {
    if (name_looks_like_ryujinx(runtime.display_name) ||
        name_looks_like_ryujinx(runtime.path.filename().string())) {
        return std::make_unique<RyujinxBackend>();
    }
    return std::make_unique<YuzuBackend>();
}

void log_switch_backend_prep(
    const SwitchBackend& backend,
    const EmulatorLaunchEnvRequest& env,
    const SwitchBackendPrepResult& prep,
    int resolution_scale,
    const std::optional<GpuTarget>& resolved_gpu,
    std::optional<int> slot_index) {
    (void)backend;
    if (env.plug.seat.has_value()) {
        log_pad_plan(*env.plug.seat, slot_index);
    }
    if (slot_index.has_value()) {
        if (prep.ryujinx_profile.has_value()) {
            std::cout
                << "session slot " << *slot_index << ": Ryujinx (ldn_mitm)"
                << " config=" << prep.ryujinx_profile->data_root
                << '\n';
        }
        return;
    }

    if (prep.ryujinx_profile.has_value()) {
        const auto& ryujinx_user = *prep.ryujinx_profile;
        std::cout
            << "Ryujinx (ldn_mitm) config: " << ryujinx_user.data_root
            << "\nRyujinx keys:            " << ryujinx_user.keys_directory
            << '\n';
        const int scale = std::clamp(resolution_scale, 1, 4);
        std::cout
            << "Ryujinx mode:       " << (prep.ryujinx_docked_mode ? "docked" : "handheld")
            << "\nRyujinx resolution: " << scale << "x native\n";
        return;
    }

    if (!prep.yuzu_profile.has_value()) {
        return;
    }
    const auto& yuzu_user = *prep.yuzu_profile;
    std::cout
        << "Yuzu renderer: "
        << (prep.force_opengl ? "OpenGL"
            : prep.force_vulkan ? "Vulkan" : "default");
    if (prep.yuzu_vulkan_device >= 0 && resolved_gpu.has_value()) {
        std::cout
            << " (vulkan_device=" << prep.yuzu_vulkan_device
            << " → " << resolved_gpu->name << ")";
    }
    std::cout << '\n';
    {
        const int scale = std::clamp(resolution_scale, 1, 6);
        std::cout << "Switch resolution: " << scale << "x native"
                  << " (resolution_setup=" << (scale + 1) << ")\n";
    }
    std::cout
        << "Yuzu user data: " << yuzu_user.xdg_data_home
        << "\nYuzu keys:      " << yuzu_user.keys_directory << '\n';
}

} // namespace archstreamer
