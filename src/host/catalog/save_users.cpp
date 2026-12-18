#include "host/catalog/save_users.hpp"

#include "archstreamer/runtime_cadence/cadence.hpp"
#include "common/protocol.hpp"
#include "host/catalog/user_credentials.hpp"

#include <algorithm>
#include <stdexcept>
#include <system_error>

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
    if (!is_save_user_name(username)) {
        throw std::runtime_error("invalid username");
    }
    const auto path = save_root / username;
    if (!std::filesystem::exists(path)) {
        throw std::runtime_error("user not found");
    }
    std::error_code ec;
    const auto removed = std::filesystem::remove_all(path, ec);
    if (ec || removed == 0) {
        throw std::runtime_error("failed to delete user: " + ec.message());
    }
    auto store = cadence::make_runtime_store();
    if (store->ensure_ready()) {
        (void)store->delete_user(username);
    }
}

} // namespace archstreamer
