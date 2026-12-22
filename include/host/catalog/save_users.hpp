#pragma once

#include "host/emulators/save_profile.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

namespace cadence {
class RuntimeStore;
}

/** False for names that are invalid or reserved ("template", which older versions kept in the save root). */
bool is_save_user_name(std::string_view username);

/** Usernames with a directory under save_root (excludes template). */
std::vector<std::string> list_save_users(const std::filesystem::path& save_root);

struct HostUser {
    std::string username;
    /** False for a registered user whose folder is gone or was never made. */
    bool has_folder = false;
};

/**
 * Everyone with a directory under save_root or a registration, sorted by name.
 * Only the directories when the user database is not available.
 */
std::vector<HostUser> list_host_users(const std::filesystem::path& save_root);
std::vector<HostUser> list_host_users(
    cadence::RuntimeStore& store,
    const std::filesystem::path& save_root);

/** Create profile dirs + default credentials (password archstreamer, must_change). */
SaveProfile create_save_user(
    const std::filesystem::path& save_root,
    const std::string& username);

/**
 * Delete the user's directory, if there is one, and their registration.
 * Throws if missing/invalid/template, and before deleting anything when the user
 * database is not available: a user left registered could still log in.
 */
void delete_save_user(
    const std::filesystem::path& save_root,
    const std::string& username);
void delete_save_user(
    cadence::RuntimeStore& store,
    const std::filesystem::path& save_root,
    const std::string& username);

} // namespace archstreamer
