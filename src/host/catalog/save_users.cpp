#include "host/catalog/save_users.hpp"

#include "archstreamer/runtime_cadence/cadence.hpp"
#include "common/protocol.hpp"
#include "host/catalog/user_credentials.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace archstreamer {

bool is_save_user_name(std::string_view username) {
    return username != "template" && valid_username(username);
}

std::vector<std::string> list_save_users(const std::filesystem::path& save_root) {
    std::vector<std::string> users;
    std::error_code ec;
    if (!std::filesystem::is_directory(save_root, ec)) {
        return users;
    }
    for (const auto& entry : std::filesystem::directory_iterator(save_root, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto name = entry.path().filename().string();
        if (!is_save_user_name(name)) {
            continue;
        }
        users.push_back(name);
    }
    std::sort(users.begin(), users.end());
    return users;
}

std::vector<HostUser> list_host_users(const std::filesystem::path& save_root) {
    return list_host_users(*cadence::make_runtime_store(), save_root);
}

std::vector<HostUser> list_host_users(
    cadence::RuntimeStore& store,
    const std::filesystem::path& save_root) {
    std::map<std::string, bool> has_folder;
    for (auto& name : list_save_users(save_root)) {
        has_folder.emplace(std::move(name), true);
    }
    if (store.ensure_ready()) {
        for (auto& user : store.list_users()) {
            if (is_save_user_name(user.username)) {
                has_folder.emplace(std::move(user.username), false);
            }
        }
    }
    std::vector<HostUser> users;
    users.reserve(has_folder.size());
    for (const auto& [name, folder] : has_folder) {
        users.push_back({name, folder});
    }
    return users;
}

SaveProfile create_save_user(
    const std::filesystem::path& save_root,
    const std::string& username) {
    if (!is_save_user_name(username)) {
        throw std::runtime_error("invalid username");
    }
    if (std::filesystem::exists(save_root / username)) {
        throw std::runtime_error("user already exists");
    }
    auto profile = prepare_save_profile(save_root, username);
    ensure_default_credentials(profile.user_directory);
    return profile;
}

void delete_save_user(
    const std::filesystem::path& save_root,
    const std::string& username) {
    delete_save_user(*cadence::make_runtime_store(), save_root, username);
}

void delete_save_user(
    cadence::RuntimeStore& store,
    const std::filesystem::path& save_root,
    const std::string& username) {
    if (!is_save_user_name(username)) {
        throw std::runtime_error("invalid username");
    }
    if (!store.ensure_ready()) {
        throw std::runtime_error("the user database is not available; nothing was deleted");
    }
    const auto path = save_root / username;
    const bool has_folder = std::filesystem::exists(path);
    if (!has_folder && !store.find_user(username).has_value()) {
        throw std::runtime_error("user not found");
    }
    if (has_folder) {
        std::error_code ec;
        const auto removed = std::filesystem::remove_all(path, ec);
        if (ec || removed == 0) {
            throw std::runtime_error("failed to delete user: " + ec.message());
        }
    }
    if (!store.delete_user(username)) {
        throw std::runtime_error("the save data is deleted, but the user is still registered");
    }
}

} // namespace archstreamer
