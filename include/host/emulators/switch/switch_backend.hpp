#pragma once

#include "host/gpu/gpu_settings.hpp"
#include "host/contracts/gpu.hpp"
#include "host/contracts/launch.hpp"
#include "host/input/pad_plan.hpp"
#include "host/emulators/retroarch_process.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/emulators/standalone_emulator.hpp"
#include "host/input/virtual_joypad_resolve.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/** Inputs for Switch standalone session preparation (Ryujinx or Yuzu). */
struct SwitchBackendPrepContext {
    const SaveProfile& save_profile;
    std::size_t players = 1;
    bool verbose = false;
    std::uint16_t product_id_base = 0;
    std::string ignore_controller;
    GraphicsApiPreference graphics_api = GraphicsApiPreference::Auto;
    PresentTarget present;
    int resolution_scale = 1;
    bool prefer_handheld_mode = false;
    std::optional<GpuTarget> resolved_gpu;
    /** Caller-resolved Ryujinx profile name (Steam persona or session hello). */
    std::string profile_display_name;
    std::vector<ArchStreamerSdlPad> resolved_pads;
    /** Concurrent session slot (0/1/…) for LDN netns IP assignment. */
    std::size_t slot_index = 0;
    /** Catalog game_id — keys DLC/<System>/<game_id_leaf>/ for Switch addons. */
    std::string game_id;
    /** Catalog ROM stem (e.g. "Pokemon Shield") — keys save leaf; NSP matching. */
    std::string content_stem;
    /** Nintendo application title id when known (0100…). */
    std::string title_id;
    /** True when this catalog title has a .m3m (version/policy map). */
    bool uses_m3m_map = false;
    /** Optional .m3m TEXTURE_PACK path. Empty when the key is omitted. */
    std::filesystem::path texture_pack;
    /** The ROM holds several games; title_id says which one to start. */
    bool rom_has_several_games = false;
};

struct SwitchBackendPrepResult {
    bool force_opengl = false;
    bool force_vulkan = false;
    int yuzu_vulkan_device = -1;
    std::size_t synced_title_count = 0;
    bool ryujinx_docked_mode = true;
    std::optional<RyujinxUserProfile> ryujinx_profile;
    std::optional<YuzuUserProfile> yuzu_profile;
    std::vector<ArchStreamerSdlPad> resolved_pads;
    std::optional<PadPlan> pad_plan;
};

/**
 * Virtual Switch emulator backend (Ryujinx / Yuzu). Owns prepare, env-profile
 * assignment, soft-keyboard capability, and post-exit save sync.
 */
class SwitchBackend {
public:
    virtual ~SwitchBackend() = default;

    virtual const char* name() const = 0;

    /**
     * Prepare profiles/controls/args for launch. Assumes launch_config.core_path
     * is already set by resolve_switch_runtime. Sets standalone_args_before_content
     * and quiet_stdio; runs pre-launch save sync.
     */
    virtual SwitchBackendPrepResult prepare(
        RetroArchLaunchConfig& launch_config,
        SwitchBackendPrepContext ctx) = 0;

    /** Merge console profile env and seat onto the launch request. */
    virtual void assign_launch_env_profile(
        EmulatorLaunchEnvRequest& env,
        SwitchBackendPrepResult& prep) const = 0;

    /** Backend-optional pad OSK; Ryujinx returns true. */
    virtual bool enable_soft_keyboard() const { return false; }

    /**
     * Pull in-session Switch saves into the catalog stem leaf after exit.
     * Uses content_stem/title_id from the last prepare when available.
     */
    virtual std::vector<std::string> post_exit_sync(
        const SaveProfile& profile,
        std::string_view content_stem = {},
        std::string_view title_id = {},
        bool uses_m3m_map = false) const;

protected:
    /** Shared pad discovery, graphics-API forcing, and quiet_stdio. */
    void apply_common_prep(
        RetroArchLaunchConfig& launch_config,
        SwitchBackendPrepContext& ctx,
        SwitchBackendPrepResult& result) const;

    void finish_prep_save_sync(
        const SwitchBackendPrepContext& ctx,
        SwitchBackendPrepResult& result) const;
};

class RyujinxBackend final : public SwitchBackend {
public:
    const char* name() const override { return "Ryujinx"; }
    SwitchBackendPrepResult prepare(
        RetroArchLaunchConfig& launch_config,
        SwitchBackendPrepContext ctx) override;
    void assign_launch_env_profile(
        EmulatorLaunchEnvRequest& env,
        SwitchBackendPrepResult& prep) const override;
    bool enable_soft_keyboard() const override { return true; }
};

class YuzuBackend final : public SwitchBackend {
public:
    const char* name() const override { return "Yuzu"; }
    SwitchBackendPrepResult prepare(
        RetroArchLaunchConfig& launch_config,
        SwitchBackendPrepContext ctx) override;
    void assign_launch_env_profile(
        EmulatorLaunchEnvRequest& env,
        SwitchBackendPrepResult& prep) const override;
};

/** Prefer runtime.display_name; falls back to path filename. */
std::unique_ptr<SwitchBackend> make_switch_backend(
    const ResolvedStandaloneEmulator& runtime);

/**
 * Log prep outcome after assign_launch_env_profile.
 * Direct path: detailed Ryujinx/Yuzu lines. Lobby: slot-prefixed compact lines.
 */
void log_switch_backend_prep(
    const SwitchBackend& backend,
    const EmulatorLaunchEnvRequest& env,
    const SwitchBackendPrepResult& prep,
    int resolution_scale,
    const std::optional<GpuTarget>& resolved_gpu = std::nullopt,
    std::optional<int> slot_index = std::nullopt);

} // namespace archstreamer
