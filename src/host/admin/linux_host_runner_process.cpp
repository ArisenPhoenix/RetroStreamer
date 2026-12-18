#include "host/admin/host_runner_process.hpp"

#include "host/emulators/linux_process_snapshot.hpp"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>
#include <string_view>
#include <utility>

#include <signal.h>
#include <unistd.h>

namespace archstreamer {
namespace {

bool is_gui_process(const ProcEntry& entry) {
    const auto exe = strip_deleted_suffix(entry.exe_name);
    if (exe == "archstreamer_gui" || exe == "archstreamer_gui.exe") {
        return true;
    }
    const auto first = entry.cmdline.substr(0, entry.cmdline.find(' '));
    const auto base = std::filesystem::path(first).filename().string();
    return strip_deleted_suffix(base) == "archstreamer_gui" ||
        strip_deleted_suffix(base) == "archstreamer_gui.exe";
}

/** Value following `flag` in a snapshot cmdline, or empty when absent. */
std::string cmdline_value(const std::string& cmdline, std::string_view flag) {
    // read_cmdline() joins argv with spaces; ports and GPU ids never contain one.
    std::istringstream in(cmdline);
    std::string token;
    while (in >> token) {
        if (token == flag) {
            std::string value;
            return (in >> value) ? value : std::string{};
        }
    }
    return {};
}

int live_gui_owner_from_cmdline(
    const std::string& cmdline,
    const std::map<pid_t, const ProcEntry*>& by_pid) {
    const auto owner = cmdline_value(cmdline, "--owner-gui-pid");
    if (owner.empty()) {
        return 0;
    }
    char* end = nullptr;
    const auto parsed = std::strtol(owner.c_str(), &end, 10);
    if (end == owner.c_str() || parsed <= 1) {
        return 0;
    }
    const auto it = by_pid.find(static_cast<pid_t>(parsed));
    if (it == by_pid.end() || !is_gui_process(*it->second)) {
        return 0;
    }
    return static_cast<int>(it->second->pid);
}

int cmdline_port_value(const std::string& cmdline, std::string_view flag) {
    const auto value = cmdline_value(cmdline, flag);
    if (value.empty()) {
        return 0;
    }
    char* end = nullptr;
    const auto parsed = std::strtol(value.c_str(), &end, 10);
    if (end != value.c_str() && parsed > 0 && parsed <= 65535) {
        return static_cast<int>(parsed);
    }
    return 0;
}

} // namespace

bool other_host_runner_alive() {
    return any_other_live_host(snapshot_processes(), getpid());
}

std::vector<HostRunnerProcess> list_host_runner_processes(int ignore_pid) {
    const auto self = getpid();
    const auto entries = snapshot_processes();
    std::map<pid_t, const ProcEntry*> by_pid;
    for (const auto& entry : entries) {
        by_pid.emplace(entry.pid, &entry);
    }

    // Bounded walk: /proc is a snapshot, so PID reuse could otherwise cycle.
    const auto gui_ancestor_of = [&by_pid](pid_t pid) -> int {
        for (int depth = 0; depth < 64 && pid > 1; ++depth) {
            const auto it = by_pid.find(pid);
            if (it == by_pid.end()) {
                return 0;
            }
            if (is_gui_process(*it->second)) {
                return static_cast<int>(it->second->pid);
            }
            pid = it->second->ppid;
        }
        return 0;
    };

    std::vector<HostRunnerProcess> found;
    for (const auto& entry : entries) {
        if (entry.pid == self || entry.pid == ignore_pid || !is_host_runner(entry)) {
            continue;
        }
        HostRunnerProcess proc;
        proc.pid = static_cast<int>(entry.pid);
        proc.owner_gui_pid = live_gui_owner_from_cmdline(entry.cmdline, by_pid);
        if (proc.owner_gui_pid == 0) {
            proc.owner_gui_pid = gui_ancestor_of(entry.ppid);
        }
        proc.owner_gui_exited = proc.owner_gui_pid == 0 &&
            cmdline_port_value(entry.cmdline, "--owner-gui-pid") > 0;
        proc.control_port = cmdline_port_value(entry.cmdline, "--control-port");
        proc.input_port = cmdline_port_value(entry.cmdline, "--input-port");
        proc.gpu = cmdline_value(entry.cmdline, "--gpu");
        found.push_back(std::move(proc));
    }
    return found;
}

bool host_runner_alive(int pid) {
    return pid > 1 && kill(static_cast<pid_t>(pid), 0) == 0;
}

void request_host_runner_stop(int pid) {
    if (pid > 1) {
        kill(static_cast<pid_t>(pid), SIGTERM);
    }
}

void kill_host_runner(int pid) {
    if (pid > 1) {
        kill(static_cast<pid_t>(pid), SIGKILL);
    }
}

} // namespace archstreamer
