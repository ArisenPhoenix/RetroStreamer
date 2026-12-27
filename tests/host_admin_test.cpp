// What the GUI uses to configure and watch a host it runs as another process.
// Links only archstreamer_admin.
#include "host/admin/host_admin.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/admin/host_runner_process.hpp"
#include "host/admin/save_active_sessions.hpp"
#include "host/admin/user_controls_db.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace archstreamer;

namespace {

void require(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

void test_arguments() {
    HostAppConfig config;
    config.control_port = 46001;
    config.session_mode = GameSessionMode::Multiplayer;
    config.gpu.encode_gpu = "test:7";
    const auto args = host_app_config_to_argv(config);
    const auto has = [&args](const std::string& flag, const std::string& value) {
        const auto it = std::find(args.begin(), args.end(), flag);
        return it != args.end() && it + 1 != args.end() && *(it + 1) == value;
    };
    require(has("--control-port", "46001"), "control port argument");
    require(has("--mode", "multiplayer"), "mode argument");
    require(has("--gpu", "test:7"), "gpu argument");
}

void test_profile_controls(const std::filesystem::path& save_root) {
    const auto path = user_controls_db_path_for(save_root, "tester");
    UserControlsRow row;
    row.username = "tester";
    row.kind = std::string(kControlsKindButtonMap);
    row.document_json = "{}";
    std::filesystem::create_directories(path.parent_path());
    require(upsert_user_controls_row(path, row), "save controls");
    const auto found = find_user_controls_row(path, "tester", kControlsKindButtonMap);
    require(found.has_value() && found->document_json == "{}", "read controls back");
}

void test_stop_request(const std::filesystem::path& save_root) {
    request_active_session_stop(save_root, 2, "kicked");
    require(take_active_session_stop_request(save_root, 2) == "kicked", "stop request arrives");
    require(!take_active_session_stop_request(save_root, 2), "stop request is taken once");
}

void test_active_save_row() {
    const auto row = [](const std::string& name) {
        SaveGameEntry entry;
        entry.username = "tester";
        entry.system_key = "switch";
        entry.game_key = "switch:" + name;
        entry.display_name = name;
        entry.primary_path = std::filesystem::path("saves") / name;
        return entry;
    };
    ActiveSaveSession active;
    active.username = "tester";
    active.system_key = "switch";
    active.display_name = "Town";
    active.content_path = "Town.xci";
    require(!best_active_game_key({row("Racer")}, active),
            "the only save of a system is not taken for the running game");
    require(best_active_game_key({row("Racer"), row("Town")}, active) == "switch:Town",
            "the save of the running game is found");
}

#ifdef __linux__
void test_host_process() {
    // This binary again, under the name a host_runner would have.
    const pid_t child = fork();
    require(child >= 0, "fork");
    if (child == 0) {
        execl("/proc/self/exe", "host_runner", "--control-port", "46002", "--gpu", "test:7",
              static_cast<char*>(nullptr));
        _exit(127);
    }
    HostRunnerProcess found;
    for (int i = 0; i < 200 && found.pid == 0; ++i) {
        for (const auto& proc : list_host_runner_processes()) {
            if (proc.pid == child) {
                found = proc;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool alive = host_runner_alive(child);
    request_host_runner_stop(child);
    int status = 0;
    waitpid(child, &status, 0);
    require(found.pid == child, "host_runner is listed");
    require(found.control_port == 46002 && found.gpu == "test:7", "its arguments are read");
    require(alive, "it is alive before the stop request");
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "the stop request is a SIGTERM");
    require(!host_runner_alive(child), "it is gone afterwards");
}
#endif

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[0]) == "host_runner") {
        std::this_thread::sleep_for(std::chrono::seconds(20));
        return 0;
    }
    const auto root = std::filesystem::temp_directory_path() /
        ("archstreamer-host-admin-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        std::filesystem::create_directories(root / "home");
#ifdef __linux__
        ::setenv("HOME", (root / "home").c_str(), 1); // Its own game list, not the user's.
        ::setenv("XDG_RUNTIME_DIR", (root / "run").c_str(), 1);
#endif
        test_arguments();
        test_profile_controls(root);
        test_stop_request(root);
        test_active_save_row();
        require(!default_host_save_root().empty(), "default save root");
        const auto gpus = list_host_gpus();
        require(gpus.gpus.empty() == gpus.auto_id.empty(), "auto names a GPU when there is one");
#ifdef __linux__
        test_host_process();
#endif
        std::cout << "host admin tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    return result;
}
