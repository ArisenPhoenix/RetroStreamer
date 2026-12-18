#pragma once

#include "host/emulators/save_profile.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/** False for names that are invalid or reserved ("template"). */
bool is_save_user_name(std::string_view username);

/** Usernames with a directory under save_root (excludes template). */
std::vector<std::string> list_save_users(const std::filesystem::path& save_root);

/** Create profile dirs + default credentials (password archstreamer, must_change). */
SaveProfile create_save_user(
    const std::filesystem::path& save_root,
    const std::string& username);

/** Delete the entire user directory. Throws if missing/invalid/template. */
void delete_save_user(
    const std::filesystem::path& save_root,
    const std::string& username);

} // namespace archstreamer
