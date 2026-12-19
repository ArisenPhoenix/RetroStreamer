// Who counts as a user of this host: a typo must not become one, neither through the
// login nor because something left a folder with that name in the save root.
#include "archstreamer/runtime_cadence/file_store.hpp"
#include "archstreamer/runtime_cadence/user_auth.hpp"
#include "host/admin/user_controls_db.hpp"
#include "host/catalog/user_credentials.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include <unistd.h>

using namespace archstreamer;
namespace fs = std::filesystem;

namespace {

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

struct Host {
    fs::path saves;
    cadence::FileRuntimeStore store;

    explicit Host(const fs::path& root) : saves(root / "saves"), store(root / "store") {
        fs::create_directories(saves);
    }
    UserAuthResult login(const std::string& name, const std::string& password, bool allow_new = false) {
        return verify_or_create_on_hello(store, saves, name, password, allow_new);
    }
    bool knows(const std::string& name) { return store.find_user(name).has_value(); }
};

void test_unknown_names(const fs::path& root) {
    Host host(root);
    require(host.login("ann", "secret", true) == UserAuthResult::Ok, "new users allowed: ann is created");
    require(host.login("ann", "secret") == UserAuthResult::Ok, "ann may return");
    require(host.login("ann", "wrong") == UserAuthResult::Rejected, "but not with a wrong password");

    require(host.login("Ann", "secret") == UserAuthResult::RejectedNewUser, "another spelling is another name");
    require(!host.knows("Ann") && !fs::exists(host.saves / "Ann"), "and leaves nothing behind");

    // What saving the controls of a mistyped name used to leave behind.
    fs::create_directories(host.saves / "anne");
    std::ofstream(host.saves / "anne" / "controls.sqlite") << "x";
    require(host.login("anne", std::string(DefaultUserPassword)) == UserAuthResult::RejectedNewUser, "a stray folder is no user");
    require(host.login("ann", "secret") == UserAuthResult::Ok, "another login");
    require(!host.knows("anne"), "does not make it one either");

    // Ann's profile brought the template with it.
    require(fs::is_directory(host.saves / "template"), "there is a template");
    require(!host.knows("template"), "which is no user");
    require(host.login("template", std::string(DefaultUserPassword)) == UserAuthResult::RejectedNewUser, "and cannot log in");
    require(host.login("template", "secret", true) == UserAuthResult::RejectedNewUser, "nor become one");

    // Someone deleted Ann's folder. Only Ann herself gets a new one.
    fs::remove_all(host.saves / "ann");
    require(host.login("ann", "wrong") == UserAuthResult::Rejected, "still a wrong password");
    require(!fs::exists(host.saves / "ann"), "a refused login creates no folder");
    require(host.login("ann", "secret") == UserAuthResult::Ok, "ann is still registered");
    require(fs::is_directory(host.saves / "ann" / "saves"), "and gets a folder again");

    require(host.login("anne", "secret", true) == UserAuthResult::Ok, "new users allowed: the name is free");
}

void test_older_profiles(const fs::path& root) {
    Host host(root);
    fs::create_directories(host.saves / "bob" / "saves");
    require(host.login("bob", "wrong") == UserAuthResult::Rejected, "a profile without credentials is a user");
    require(host.login("bob", std::string(DefaultUserPassword)) == UserAuthResult::MustChange, "with the default password");
}

void test_controls_do_not_create_users(const fs::path& root) {
    Host host(root);
    UserControlsRow row;
    row.username = "typo";
    row.kind = std::string(kControlsKindButtonMap);
    row.document_json = "{}";
    require(!upsert_user_controls_row(user_controls_db_path_for(host.saves, "typo"), row), "no profile to save in");
    require(!fs::exists(host.saves / "typo"), "and none is created");
}

void test_messages() {
    const auto unknown = user_auth_error(UserAuthResult::RejectedNewUser);
    require(unknown.find("new users") != std::string::npos, "says that new users are not allowed");
    require(unknown != user_auth_error(UserAuthResult::Rejected), "unlike a wrong password");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() / ("archstreamer-user-login-test-" + std::to_string(::getpid()));
    fs::create_directories(root / "home");
    ::setenv("HOME", (root / "home").c_str(), 1);
    ::setenv("XDG_RUNTIME_DIR", (root / "home").c_str(), 1);
    int result = 0;
    try {
        test_unknown_names(root / "unknown");
        test_older_profiles(root / "older");
        test_controls_do_not_create_users(root / "controls");
        test_messages();
        std::cout << "user login: ok\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ignored;
    fs::remove_all(root, ignored);
    return result;
}
