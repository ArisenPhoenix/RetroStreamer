#include "host/admin/host_admin.hpp"

#include "host/catalog/save_manager.hpp"
#include "host/emulators/libretro_core_registry.hpp"
#include "host/emulators/ps2_memcard.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/emulators/standalone_emulator.hpp"
#include "host/gpu/gpu_select.hpp"

namespace archstreamer {

HostGpuChoices list_host_gpus() {
    const auto devices = list_render_gpus();
    HostGpuChoices choices;
    int render_capable = 0;
    for (const auto& device : devices) {
        choices.gpus.push_back({device.id, device.name, device.memory_mib});
        if (device.nvidia_index >= 0 || device.id.rfind("mesa:", 0) == 0) {
            ++render_capable;
        }
    }
    choices.can_split_render = render_capable >= 2;
    if (!devices.empty()) {
        const auto preferred = preferred_render_gpu(devices);
        choices.auto_id = preferred.id;
        choices.auto_name = preferred.name;
    }
    return choices;
}

SwitchRuntimeStatus switch_runtime_status() {
    SwitchRuntimeStatus status;
    if (ryujinx_runtime_available()) {
        status.kind = SwitchRuntimeStatus::Kind::Ryujinx;
        if (const auto ryujinx = resolve_ryujinx(); ryujinx.has_value()) {
            status.path = ryujinx->path;
        }
    } else if (yuzu_runtime_available()) {
        status.kind = SwitchRuntimeStatus::Kind::Yuzu;
        status.unavailable_reason = ryujinx_unavailable_message();
    } else {
        status.unavailable_reason = switch_runtime_unavailable_message();
    }
    return status;
}

GameCatalog scan_host_catalog(
    const std::filesystem::path& rom_root,
    const std::filesystem::path& meta_root,
    std::vector<CatalogScanIssue>* issues_out) {
    return scan_game_catalog(
        rom_root, LibretroCoreRegistry::ubuntu_defaults(), meta_root, issues_out);
}

std::filesystem::path default_host_save_root() {
    return default_save_profile_root();
}

void load_ps2_save_sizes(const std::filesystem::path& save_root) {
    ps2_memcard_prewarm(list_ps2_memcard_images(save_root));
}

bool ps2_save_sizes_loaded() {
    return ps2_memcard_scan_complete();
}

} // namespace archstreamer
