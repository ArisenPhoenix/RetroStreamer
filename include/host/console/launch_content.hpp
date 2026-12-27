#pragma once

#include "host/catalog/game_catalog.hpp"
#include "host/emulators/retroarch_process.hpp"
#include "host/emulators/retroarch_resolve.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/input/pad_settings.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

struct SessionContentInfo {
    std::string active_display_name;
    std::filesystem::path catalog_content_path;
    std::string m3m_title_id;
    std::filesystem::path m3m_texture_pack;
    bool m3m_rom_has_several_games = false;
    std::vector<std::string> playlist_discs;
    std::string system_key;
};

struct SessionLaunchAssets {
    SaveProfile save_profile;
    RetroArchLaunchConfig launch_config;
    ResolvedRetroArch resolved_retroarch;
    SessionContentInfo content;
};

struct SwitchLaunchContent {
    std::string content_stem;
    std::string title_id;
    /** True when this catalog title has a .m3m (version/policy map). */
    bool uses_m3m_map = false;
    /** Optional texture pack from TEXTURE_PACK=. Empty when omitted. */
    std::filesystem::path texture_pack;
    /** The ROM holds several games; title_id says which one to start. */
    bool rom_has_several_games = false;
};

SessionContentInfo resolve_session_content_info(
    GameCatalog& catalog,
    const GameId& game_id);

SessionLaunchAssets prepare_session_launch_assets(
    const std::filesystem::path& save_root,
    PadSettings& pads,
    bool verbose,
    GameCatalog& catalog,
    const GameId& game_id,
    const std::string& save_username,
    std::string_view log_prefix = {});

void apply_session_content_launch_adjustments(
    PadSettings& pads,
    bool verbose,
    RetroArchLaunchConfig& launch_config,
    const SaveProfile& save_profile,
    const ResolvedRetroArch& resolved_retroarch,
    const SessionContentInfo& content,
    std::string_view log_prefix = {});

SwitchLaunchContent resolve_switch_launch_content(
    const SaveProfile& save_profile,
    const RetroArchLaunchConfig& launch_config,
    const SessionContentInfo& content);

} // namespace archstreamer
