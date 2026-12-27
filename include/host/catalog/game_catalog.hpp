#pragma once

#include "common/protocol.hpp"
#include "host/emulators/retroarch_process.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace archstreamer {

struct HostedGame {
    GameInfo info;
    std::filesystem::path core_path;
    std::filesystem::path content_path;
    std::vector<std::string> retroarch_args;
    // Basenames of .m3u members (multi-disc); empty for single-file games.
    std::vector<std::string> playlist_members;
    // When true, launch core_path as a standalone emulator (e.g. Yuzu AppImage)
    // instead of RetroArch -L <core>.
    bool standalone_emulator = false;
    std::vector<std::string> standalone_args_before_content;
    /**
     * Optional .m3m resolution map (hosted content_path is the .m3m).
     * When set, launch uses m3m_rom_path; Switch save linking uses m3m_title_id.
     */
    std::filesystem::path m3m_rom_path;
    std::string m3m_title_id;
    std::string m3m_patch_title_id;
    std::string m3m_base;
    /** Optional TEXTURE_PACK from the .m3m. Empty when the key is omitted. */
    std::filesystem::path m3m_texture_pack;
    /** The ROM holds several games; m3m_title_id says which one to start. */
    bool m3m_rom_has_several_games = false;
};

class GameCatalog {
public:
    void set_games(std::vector<HostedGame> games);
    void add_game(HostedGame game);
    GameList list() const;
    GameList delta_since(std::uint64_t client_catalog_revision) const;
    std::optional<GameInfo> find(const GameId& game_id) const;
    std::optional<std::reference_wrapper<const HostedGame>> find_hosted(const GameId& game_id) const;
    bool contains(const GameId& game_id) const;

    RetroArchLaunchConfig launch_config_for(
        const GameId& game_id,
        std::filesystem::path retroarch_path = "/usr/bin/retroarch") const;

private:
    std::vector<HostedGame> games_;
};

} // namespace archstreamer
