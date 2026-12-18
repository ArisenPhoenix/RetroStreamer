// Regression: with two concurrent session slots, each slot's emulator inherited
// every grabbed virtual pad in host_runner, not just its own. Both RetroArch
// processes then read the same open file description, splitting its events, so
// a player's button releases were eaten by the sibling slot and inputs "stuck".
// Pads are now scoped to the gamepad bus that created them, and held fds are
// close-on-exec in the host so only the emulator they are handed to keeps them.
#include "host/contracts/launch.hpp"
#include "host/virtual/linux_uinput_isolation.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace archstreamer;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

std::string env_value(const ProcessEnvironment& env, const std::string& key) {
    for (const auto& [name, value] : env.entries) {
        if (name == key) {
            return value;
        }
    }
    return {};
}

bool has_env(const ProcessEnvironment& env, const std::string& key) {
    for (const auto& [name, value] : env.entries) {
        if (name == key) {
            return true;
        }
    }
    return false;
}

bool is_cloexec(int fd) {
    const int flags = fcntl(fd, F_GETFD);
    return flags >= 0 && (flags & FD_CLOEXEC) != 0;
}

void test_slots_only_get_their_own_pads() {
    const int slot0_bus = 0;
    const int slot1_bus = 0;
    const int idle_bus = 0;
    const std::string slot0_path = "/dev/input/event-test-slot0";
    const std::string slot1_path = "/dev/input/event-test-slot1";

    const int slot0_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int slot1_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    check(slot0_fd >= 0 && slot1_fd >= 0, "open /dev/null stand-in pad fds");

    register_isolated_pad_node(IsolatedPadNode{slot0_path, slot0_fd, &slot0_bus});
    register_isolated_pad_node(IsolatedPadNode{slot1_path, slot1_fd, &slot1_bus});

    const auto slot0_nodes = isolated_pad_nodes(&slot0_bus);
    check(slot0_nodes.size() == 1 && slot0_nodes.front().path == slot0_path,
          "slot 0 lists only its own pad");

    ProcessEnvironment slot0_env;
    contribute_isolated_pad_environment(slot0_env, &slot0_bus);
    const auto slot0_spec = env_value(slot0_env, "ARCHSTREAMER_PAD_ACCESS");
    check(slot0_spec == slot0_path + "=" + std::to_string(slot0_fd),
          "slot 0 pad access is its own pad only (got \"" + slot0_spec + "\")");
    check(slot0_spec.find(slot1_path) == std::string::npos,
          "slot 0 emulator does not inherit slot 1's pad");

    ProcessEnvironment slot1_env;
    contribute_isolated_pad_environment(slot1_env, &slot1_bus);
    const auto slot1_spec = env_value(slot1_env, "ARCHSTREAMER_PAD_ACCESS");
    check(slot1_spec == slot1_path + "=" + std::to_string(slot1_fd),
          "slot 1 pad access is its own pad only (got \"" + slot1_spec + "\")");

    ProcessEnvironment idle_env;
    contribute_isolated_pad_environment(idle_env, &idle_bus);
    check(!has_env(idle_env, "ARCHSTREAMER_PAD_ACCESS") && !has_env(idle_env, "LD_PRELOAD"),
          "a bus with no pads contributes nothing");

    clear_isolated_pad_nodes_for_paths({slot0_path, slot1_path});
    check(isolated_pad_nodes(&slot0_bus).empty() && isolated_pad_nodes(&slot1_bus).empty(),
          "cleared pads leave the registry");
}

void test_held_pad_is_cloexec_in_host() {
    // /dev/null is not an evdev node: EVIOCGRAB fails with ENOTTY and is skipped.
    const int fd = hold_input_node_for_session("/dev/null");
    check(fd >= 0, "hold_input_node_for_session opens the node");
    if (fd >= 0) {
        check(is_cloexec(fd), "held pad fd is close-on-exec in the host process");
        close(fd);
    }
}

void test_emulator_child_still_inherits_its_pad() {
    const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    check(fd >= 0, "open /dev/null stand-in pad fd");
    if (fd < 0) {
        return;
    }
    const std::string spec = "/dev/input/event-test-child=" + std::to_string(fd);

    const pid_t child = fork();
    if (child == 0) {
        setenv("ARCHSTREAMER_PAD_ACCESS", spec.c_str(), 1);
        unsetenv("ARCHSTREAMER_PAD_ACCESS_SO");
        apply_isolated_pads_in_child();
        // Compacted to fd 3 with close-on-exec cleared; it must survive exec.
        execl("/bin/sh", "sh", "-c", "[ -r /dev/fd/3 ]", static_cast<char*>(nullptr));
        _exit(127);
    }
    check(child > 0, "fork emulator stand-in");
    if (child > 0) {
        int status = 0;
        waitpid(child, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "emulator child keeps its close-on-exec pad fd across exec");
    }
    close(fd);
}

} // namespace

int main() {
    test_slots_only_get_their_own_pads();
    test_held_pad_is_cloexec_in_host();
    test_emulator_child_still_inherits_its_pad();
    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "pad_isolation: ok\n";
    return 0;
}
