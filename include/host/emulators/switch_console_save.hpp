#pragma once

#include "host/emulators/save_profile.hpp"

#include <filesystem>
#include <string_view>

namespace archstreamer {

/**
 * Saves that a Switch game files under the console instead of a player account.
 *
 * Ryujinx keeps them in <user>/ryujinx/…/bis/user/save/<id>/, next to the account
 * saves. The copy that belongs to a catalog entry is
 *   <user>/switch/saves/<content_stem>/console/
 * They can hold folders and files that only fit each other, so a copy is always
 * the whole tree: it replaces the previous one or, on failure, leaves it alone.
 */
std::filesystem::path switch_console_save_directory(
    const SaveProfile& profile,
    std::string_view content_stem);

/**
 * Make the live console save the one of content_stem.
 * Progress that is only in the live save is copied to the entry it belongs to
 * first. A live save no entry owns yet goes to content_stem. Whatever is replaced
 * stays in <user>/switch/saves/.prelaunch/<content_stem>/console-replaced/.
 */
void sync_switch_console_save_for_launch(
    const SaveProfile& profile,
    std::string_view content_stem,
    std::string_view title_id);

/** Copy the live console save back to content_stem after its session. */
void sync_switch_console_save_after_exit(
    const SaveProfile& profile,
    std::string_view content_stem,
    std::string_view title_id);

} // namespace archstreamer
