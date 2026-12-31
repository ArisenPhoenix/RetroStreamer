#include "host/catalog/user_credentials.hpp"

#include "archstreamer/runtime_cadence/cadence.hpp"
#include "common/serialization.hpp"
#include "host/catalog/save_users.hpp"
#include "host/emulators/save_profile.hpp"

#include <mutex>
#include <stdexcept>

namespace archstreamer {
namespace {

// Several clients can log in at once, and each login reads and writes the same files.
std::mutex credentials_mutex;

std::shared_ptr<cadence::RuntimeStore> cadence_store() {
    return cadence::make_runtime_store();
}

UserAuthResult to_host_result(cadence::UserAuthResult result) {
    switch (result) {
    case cadence::UserAuthResult::Ok:
        return UserAuthResult::Ok;
    case cadence::UserAuthResult::MustChange:
        return UserAuthResult::MustChange;
    case cadence::UserAuthResult::RejectedNewUser:
        return UserAuthResult::RejectedNewUser;
    case cadence::UserAuthResult::Unavailable:
    case cadence::UserAuthResult::Rejected:
    default:
        return UserAuthResult::Rejected;
    }
}

} // namespace

std::filesystem::path credentials_path(const std::filesystem::path& user_directory) {
    return user_directory / "credentials.json";
}

namespace {

void ensure_default_credentials(
    cadence::RuntimeStore& store,
    const std::filesystem::path& user_directory) {
    const auto username = user_directory.filename().string();
    const auto save_root = user_directory.parent_path();
    (void)cadence::ensure_default_user(store, username, username, save_root);
    // Mirror only if missing so we never clobber a real password with the default.
    if (!std::filesystem::exists(credentials_path(user_directory))) {
        (void)cadence::write_credentials_mirror(
            user_directory,
            DefaultUserPassword,
            true);
    }
}

} // namespace

void ensure_default_credentials(const std::filesystem::path& user_directory) {
    ensure_default_credentials(*cadence_store(), user_directory);
}

UserAuthResult verify_or_create_on_hello(
    const std::filesystem::path& save_root,
    const std::string& username,
    const std::string& password,
    bool allow_new_users) {
    std::lock_guard lock(credentials_mutex);
    return verify_or_create_on_hello(
        *cadence_store(), save_root, username, password, allow_new_users);
}

UserAuthResult verify_or_create_on_hello(
    cadence::RuntimeStore& store,
    const std::filesystem::path& save_root,
    const std::string& username,
    const std::string& password,
    bool allow_new_users) {
    if (!valid_username(username) || password.empty()) {
        return UserAuthResult::Rejected;
    }
    if (!is_save_user_name(username)) {
        return UserAuthResult::RejectedNewUser;
    }

    const auto root =
        save_root.empty() ? default_save_profile_root() : save_root;
    if (!store.ensure_ready()) {
        return UserAuthResult::Rejected;
    }
    (void)cadence::import_users_from_save_root(store, root);

    const auto user_directory = root / username;
    const bool in_store = store.find_user(username).has_value();
    const bool on_disk = cadence::is_user_profile(user_directory);

    if (!in_store && !on_disk && !allow_new_users) {
        return UserAuthResult::RejectedNewUser;
    }
    if (!in_store && on_disk) {
        // Disk profile survived but cadence missed the import — seed defaults then re-import.
        ensure_default_credentials(store, user_directory);
        (void)cadence::import_users_from_save_root(store, root);
    }

    const auto cadence_result = cadence::verify_or_create_user(
        store,
        username,
        password,
        username,
        allow_new_users,
        root);
    if (cadence_result == cadence::UserAuthResult::Ok ||
        cadence_result == cadence::UserAuthResult::MustChange) {
        if (!on_disk) {
            // Only now: a refused login must not leave a profile behind.
            prepare_save_profile(root, username);
        }
        const bool must_change = cadence_result == cadence::UserAuthResult::MustChange;
        (void)cadence::write_credentials_mirror(user_directory, password, must_change);
    }
    return to_host_result(cadence_result);
}

std::string user_auth_error(UserAuthResult result) {
    return result == UserAuthResult::RejectedNewUser
        ? "this host has no user with that name, and does not allow new users"
        : "incorrect password or invalid credentials";
}

ErrorPacket apply_password_change(
    const std::filesystem::path& save_root,
    const PasswordChange& change) {
    std::lock_guard lock(credentials_mutex);
    const auto root =
        save_root.empty() ? default_save_profile_root() : save_root;
    auto store = cadence_store();
    (void)cadence::import_users_from_save_root(*store, root);

    const auto error = cadence::change_user_password(
        *store,
        change.username,
        change.current_password,
        change.new_password);
    if (!error.empty()) {
        return ErrorPacket{error};
    }

    const auto user_directory = root / change.username;
    if (!std::filesystem::exists(user_directory)) {
        prepare_save_profile(root, change.username);
    }
    (void)cadence::write_credentials_mirror(
        user_directory,
        change.new_password,
        false);
    return ErrorPacket{"password updated"};
}

void authenticate_client_hello(
    TcpStream& stream,
    const std::filesystem::path& save_root,
    ClientHello& hello,
    bool allow_new_users,
    const std::function<bool()>& should_stop) {
    const auto result = verify_or_create_on_hello(
        save_root, hello.username, hello.password, allow_new_users);
    if (result == UserAuthResult::RejectedNewUser || result == UserAuthResult::Rejected) {
        throw std::runtime_error(user_auth_error(result));
    }
    if (result == UserAuthResult::Ok) {
        return;
    }

    stream.send_packet(serialize_packet(PasswordChangeRequired{}));

    const auto packet = stream.receive_packet(should_stop);
    if (!packet.has_value()) {
        throw std::runtime_error("disconnected while waiting for password change");
    }
    const auto payload = deserialize_packet(*packet);
    const auto* change = std::get_if<PasswordChange>(&payload);
    if (change == nullptr) {
        throw std::runtime_error("expected PasswordChange after PasswordChangeRequired");
    }
    if (change->username != hello.username) {
        throw std::runtime_error("password change username mismatch");
    }
    if (change->current_password != hello.password) {
        throw std::runtime_error("incorrect password");
    }

    const auto ack = apply_password_change(save_root, *change);
    if (ack.message != "password updated") {
        throw std::runtime_error(ack.message);
    }
    hello.password = change->new_password;
}

ErrorPacket acknowledge_password_change(
    const std::filesystem::path& save_root,
    const PasswordChange& change) {
    return apply_password_change(save_root, change);
}

} // namespace archstreamer
