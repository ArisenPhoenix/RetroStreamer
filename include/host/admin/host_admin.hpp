#pragma once

#include "host/catalog/game_catalog.hpp"
#include "host/catalog/game_catalog_scanner.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace archstreamer {

/** A GPU the user can pick, reduced to what a settings page shows. */
struct HostGpuChoice {
    /** Value for --gpu, e.g. "nvidia:0". */
    std::string id;
    std::string name;
    std::uint64_t memory_mib = 0;
};

struct HostGpuChoices {
    std::vector<HostGpuChoice> gpus;
    /** What "auto" resolves to; both empty when `gpus` is. */
    std::string auto_id;
    std::string auto_name;
    /** True when games can render on a different card than the encoder uses. */
    bool can_split_render = false;
};

/** Enumerates the machine's GPUs. Slow: it runs vendor tools. May throw. */
HostGpuChoices list_host_gpus();

/** Which Switch emulator a host on this machine would use. */
struct SwitchRuntimeStatus {
    enum class Kind { None, Yuzu, Ryujinx };

    Kind kind = Kind::None;
    /** Ryujinx only; empty when it is installed but could not be resolved. */
    std::filesystem::path path;
    /** Why Ryujinx (Kind::Yuzu) or any emulator (Kind::None) is missing. */
    std::string unavailable_reason;
};

SwitchRuntimeStatus switch_runtime_status();

/** Scans with the same emulator cores host_runner uses. See scan_game_catalog(). */
GameCatalog scan_host_catalog(
    const std::filesystem::path& rom_root,
    const std::filesystem::path& meta_root,
    std::vector<CatalogScanIssue>* issues_out = nullptr);

/** Where host_runner keeps saves when no --save-root is given. */
std::filesystem::path default_host_save_root();

/**
 * Reads every user's PS2 memory cards so list_save_games() can report sizes.
 * Takes seconds, so call it from a worker thread. Only the first call does work.
 */
void load_ps2_save_sizes(const std::filesystem::path& save_root);

/** True once load_ps2_save_sizes() has finished. */
bool ps2_save_sizes_loaded();

} // namespace archstreamer
