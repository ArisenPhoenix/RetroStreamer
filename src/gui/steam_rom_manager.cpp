#include "steam_rom_manager.hpp"

#include "common/catalog_paths.hpp"
#include "gui_util.hpp"
#include "paths_panel.hpp"

#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

namespace archstreamer::gui {
namespace {

constexpr const char* kFlatpakId = "com.steamgriddb.steam-rom-manager";

bool can_run(const QString& path) {
    const QFileInfo file(path);
    return file.isFile() && file.isExecutable();
}

/** The newest Steam ROM Manager AppImage in a folder, whatever version is in its name. */
QString appimage_in(const QString& folder) {
    // Matching ignores case.
    const auto found = QDir(folder).entryInfoList(
        {QStringLiteral("steam*rom*manager*.appimage")}, QDir::Files | QDir::Executable, QDir::Time);
    return found.isEmpty() ? QString{} : found.front().absoluteFilePath();
}

QString find_program(const std::filesystem::path& rom_root) {
    if (const auto path = expand_user_path(qEnvironmentVariable("ARCHSTREAMER_SRM_APPIMAGE")); can_run(path)) {
        return path;
    }
    const auto home = QDir::homePath();
    if (!rom_root.empty()) {
        // <Gaming>/ROMS/Games -> <Gaming>/tools/srm, where install_srm.py puts it.
        const auto gaming = rom_root.lexically_normal().parent_path().parent_path();
        if (const auto path = appimage_in(QString::fromStdString((gaming / RelSrmDir).string()));
            !path.isEmpty()) {
            return path;
        }
    }
    const auto command = QStringLiteral("steam-rom-manager");
    if (const auto path = QStandardPaths::findExecutable(command); !path.isEmpty()) {
        return path;
    }
    // A desktop launcher may leave this out of PATH.
    if (const auto path = home + QStringLiteral("/.local/bin/") + command; can_run(path)) {
        return path;
    }
    for (const auto* folder : {"/Applications", "/AppImages", "/.local/bin", "/Downloads"}) {
        if (const auto path = appimage_in(home + QLatin1String(folder)); !path.isEmpty()) {
            return path;
        }
    }
    return {};
}

} // namespace

SteamRomManager find_steam_rom_manager(
    const QString& configured,
    const std::filesystem::path& rom_root) {
    SteamRomManager manager;
    if (const auto path = expand_user_path(configured); !path.isEmpty()) {
        if (!can_run(path)) {
            manager.problem = QFileInfo::exists(path)
                ? QStringLiteral("%1 is not a program that can be run. Check it on the Paths tab.").arg(path)
                : QStringLiteral("There is nothing at %1. Check it on the Paths tab.").arg(path);
            return manager;
        }
        manager.program = path;
    } else {
        manager.program = find_program(rom_root);
    }
    if (!manager.program.isEmpty()) {
        // Its AppImage has no working Electron sandbox; scripts/launch_srm.py does the same.
        manager.arguments << QStringLiteral("--no-sandbox");
        return manager;
    }
    for (const auto& root : {QStringLiteral("/var/lib/flatpak"),
                             QDir::homePath() + QStringLiteral("/.local/share/flatpak")}) {
        if (QFileInfo::exists(root + QStringLiteral("/app/") + QLatin1String(kFlatpakId))) {
            manager.program = QStringLiteral("flatpak");
            manager.arguments = {QStringLiteral("run"), QLatin1String(kFlatpakId)};
            return manager;
        }
    }
    manager.problem = QStringLiteral(
        "Steam ROM Manager was not found. If you have it, set where it is on the Paths tab.");
    return manager;
}

bool launch_steam_rom_manager(const SteamRomManager& manager) {
    if (manager.program.isEmpty()) {
        return false;
    }
    if (running_inside_flatpak()) {
        return QProcess::startDetached(
            QStringLiteral("flatpak-spawn"),
            QStringList{QStringLiteral("--host"), manager.program} + manager.arguments);
    }
    return QProcess::startDetached(manager.program, manager.arguments, QDir::homePath());
}

} // namespace archstreamer::gui
