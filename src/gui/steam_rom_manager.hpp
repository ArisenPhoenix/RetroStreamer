#pragma once

#include <QString>
#include <QStringList>

#include <filesystem>

namespace archstreamer::gui {

/** How to start Steam ROM Manager. program is empty when it was not found. */
struct SteamRomManager {
    QString program;
    QStringList arguments;
    /** Why there is none. */
    QString problem;
};

/**
 * @configured is the Paths tab override: when set, only that is used. Otherwise look at
 * ARCHSTREAMER_SRM_APPIMAGE, tools/srm under the Gaming root that holds @rom_root, the
 * steam-rom-manager command, the usual AppImage folders and Flatpak.
 */
SteamRomManager find_steam_rom_manager(
    const QString& configured,
    const std::filesystem::path& rom_root);

/** Start it on its own, so it outlives this window. False when it could not be started. */
bool launch_steam_rom_manager(const SteamRomManager& manager);

} // namespace archstreamer::gui
