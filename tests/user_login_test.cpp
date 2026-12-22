// Who counts as a user of this host: a typo must not become one, neither through the
// login nor because something left a folder with that name in the save root.
#include "archstreamer/runtime_cadence/file_store.hpp"
#include "archstreamer/runtime_cadence/user_auth.hpp"
#include "host/admin/user_controls_db.hpp"
#include "host/catalog/save_users.hpp"
#include "host/catalog/user_credentials.hpp"
#include "host/emulators/save_profile.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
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
    require(fs::is_directory(user_template_directory() / "saves"), "there is a template");
    require(!fs::exists(host.saves / "template"), "which is not among the users");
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

void test_old_template(const fs::path& root) {
    const auto write = [](const fs::path& path, const std::string& text) {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << text;
    };
    const auto read = [](const fs::path& path) {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    Host host(root);
    fs::remove_all(user_template_directory());
    write(host.saves / "template" / "saves" / "start.srm", "customized");
    write(host.saves / "old" / "saves" / "start.srm", "own");
    cadence::UserRecord registered;
    registered.username = "template";
    require(host.store.upsert_user(registered), "registered by an older version");

    require(host.login("eve", "secret", true) == UserAuthResult::Ok, "a new user");
    require(!fs::exists(host.saves / "template"), "the old template is moved");
    require(read(user_template_directory() / "saves" / "start.srm") == "customized", "as it was");
    require(read(host.saves / "eve" / "saves" / "start.srm") == "customized", "and used for the new user");
    require(read(host.saves / "old" / "saves" / "start.srm") == "own", "other users keep their files");
    require(!host.knows("template"), "it is no longer registered");
    require(host.login("eve", "secret") == UserAuthResult::Ok && !host.knows("template"), "and stays that way");

    // Another save root, or an older version that ran in between, has one too.
    write(host.saves / "template" / "saves" / "start.srm", "another");
    adopt_old_user_template(host.saves);
    require(read(user_template_directory() / "saves" / "start.srm") == "customized", "the first one stays");
    require(read(host.saves / "template" / "saves" / "start.srm") == "another", "and the other is not lost");
    require(host.login("eve", "secret") == UserAuthResult::Ok && !host.knows("template"), "nor is it a user");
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

// "ann bob-" for ann with a folder and bob without one.
std::string listed(Host& host) {
    std::string out;
    for (const auto& user : list_host_users(host.store, host.saves)) {
        out += (out.empty() ? "" : " ") + user.username + (user.has_folder ? "" : "-");
    }
    return out;
}

std::string removal_error(cadence::RuntimeStore& store, const fs::path& saves, const std::string& name) {
    try {
        delete_save_user(store, saves, name);
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

void test_listing_and_removing(const fs::path& root) {
    Host host(root);
    for (const char* name : {"cleo", "ann", "bob"}) {
        require(host.login(name, "secret", true) == UserAuthResult::Ok, name);
    }
    cadence::UserRecord leftover;
    leftover.username = "template";
    require(host.store.upsert_user(leftover), "a template registered by an older version");
    fs::remove_all(host.saves / "bob");
    fs::create_directories(host.saves / "stray");
    require(listed(host) == "ann bob- cleo stray", "folders and registrations: " + listed(host));

    require(removal_error(host.store, host.saves, "bob").empty(), "a user without a folder can be removed");
    require(!host.knows("bob"), "and is no longer registered");
    require(removal_error(host.store, host.saves, "stray").empty(), "so can a folder without a user");
    require(removal_error(host.store, host.saves, "cleo").empty(), "and a user with both");
    require(!host.knows("cleo") && !fs::exists(host.saves / "cleo"), "which removes both");
    require(host.login("cleo", "secret") == UserAuthResult::RejectedNewUser, "so they cannot log in");
    require(removal_error(host.store, host.saves, "nobody") == "user not found", "a missing user");
    require(listed(host) == "ann", "ann is left: " + listed(host));

    // A file where the store wants its directory.
    std::ofstream(root / "blocked") << "x";
    cadence::FileRuntimeStore unavailable(root / "blocked" / "store");
    require(!removal_error(unavailable, host.saves, "ann").empty(), "not without the user database");
    require(fs::is_directory(host.saves / "ann" / "saves"), "and nothing is deleted then");
    const auto folders = list_host_users(unavailable, host.saves);
    require(folders.size() == 1 && folders[0].username == "ann", "the folders are still listed");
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
        test_old_template(root / "template");
        test_older_profiles(root / "older");
        test_controls_do_not_create_users(root / "controls");
        test_listing_and_removing(root / "listing");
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
