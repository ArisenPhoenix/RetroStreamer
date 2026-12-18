#include "host/emulators/emulator_orphan_reaper.hpp"

#include "host/emulators/linux_process_snapshot.hpp"
#include "host/emulators/standalone_emulator.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <signal.h>
#include <unistd.h>

namespace archstreamer {
namespace {

constexpr const char* kSessionTokenEnv = "ARCHSTREAMER_SLOT_TOKEN";

std::mutex g_live_tokens_mutex;
std::set<std::string> g_live_tokens;

bool name_matches_owner(std::string_view name) {
    name = strip_deleted_suffix(name);
    return name == "host_runner" || name == "host_runner.exe" ||
        name == "archstreamer_gui" || name == "archstreamer_gui.exe";
}

// Binaries that own emulator trees. A tree whose ancestry reaches one of these
// is still supervised, so it must never be reaped.
bool is_owner_process(const ProcEntry& entry) {
    if (name_matches_owner(entry.exe_name)) {
        return true;
    }
    // Fall back to argv0 when /proc/exe is unreadable or a linker wrapper.
    if (entry.cmdline.empty()) {
        return false;
    }
    const auto first = entry.cmdline.substr(0, entry.cmdline.find(' '));
    return name_matches_owner(std::filesystem::path(first).filename().string());
}

bool has_live_owner_ancestor(
    pid_t pid,
    const std::map<pid_t, const ProcEntry*>& by_pid) {
    // Bound the walk: /proc is a snapshot and PID reuse could otherwise cycle.
    for (int depth = 0; depth < 64; ++depth) {
        const auto it = by_pid.find(pid);
        if (it == by_pid.end()) {
            return false;
        }
        if (is_owner_process(*it->second)) {
            return true;
        }
        pid = it->second->ppid;
        if (pid <= 1) {
            return false;
        }
    }
    return false;
}

bool process_group_has_owner(
    pid_t pgid,
    const std::vector<ProcEntry>& entries,
    const std::map<pid_t, const ProcEntry*>& by_pid) {
    for (const auto& entry : entries) {
        if (entry.pgid != pgid) {
            continue;
        }
        if (is_owner_process(entry) || has_live_owner_ancestor(entry.ppid, by_pid)) {
            return true;
        }
    }
    return false;
}

void collect_descendants(
    pid_t root,
    const std::map<pid_t, std::vector<pid_t>>& children,
    std::set<pid_t>& out) {
    if (!out.insert(root).second) {
        return;
    }
    const auto it = children.find(root);
    if (it == children.end()) {
        return;
    }
    for (const pid_t child : it->second) {
        collect_descendants(child, children, out);
    }
}

bool any_alive(const std::set<pid_t>& pids) {
    return std::any_of(pids.begin(), pids.end(), [](pid_t pid) {
        return kill(pid, 0) == 0;
    });
}

std::string read_environ_token(const std::filesystem::path& environ_path) {
    std::ifstream in(environ_path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string prefix = std::string(kSessionTokenEnv) + "=";
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto end = raw.find('\0', pos);
        const auto entry = raw.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        if (entry.size() > prefix.size() && entry.compare(0, prefix.size(), prefix) == 0) {
            return entry.substr(prefix.size());
        }
        if (end == std::string::npos) {
            break;
        }
        pos = end + 1;
    }
    return {};
}

} // namespace

int reap_orphaned_emulator_processes() {
    const auto data_root = default_archstreamer_data_root().string();
    if (data_root.empty()) {
        return 0;
    }

    const auto entries = snapshot_processes();
    const pid_t self = getpid();
    const pid_t self_group = getpgid(0);

    // Another host is already supervising sessions (e.g. a second GUI was started
    // while a child is still playing). Never touch their trees.
    if (any_other_live_host(entries, self)) {
        std::cout
            << "Skipping orphan emulator reap: another host_runner is already running.\n";
        return 0;
    }

    std::map<pid_t, const ProcEntry*> by_pid;
    std::map<pid_t, std::vector<pid_t>> children;
    for (const auto& entry : entries) {
        by_pid.emplace(entry.pid, &entry);
        children[entry.ppid].push_back(entry.pid);
    }

    std::vector<const ProcEntry*> orphan_roots;
    for (const auto& entry : entries) {
        if (entry.pid <= 1 || entry.pid == self || entry.pgid == self_group) {
            continue;
        }
        if (is_owner_process(entry)) {
            continue;
        }
        // Cadence sidecar --db lives under the data root; it is not an emulator.
        const auto helper = strip_deleted_suffix(entry.exe_name);
        if (helper == "archstreamer_cadence" ||
            entry.cmdline.find("archstreamer_cadence") != std::string::npos) {
            continue;
        }
        // Managed gamescope / Ryujinx / Yuzu / RetroArch all reference the
        // ArchStreamer data root on their command line.
        if (entry.cmdline.find(data_root) == std::string::npos) {
            continue;
        }
        // Only reap roots: a matching child is covered by its parent's subtree.
        if (by_pid.count(entry.ppid) != 0 &&
            by_pid.at(entry.ppid)->cmdline.find(data_root) != std::string::npos) {
            continue;
        }
        if (has_live_owner_ancestor(entry.ppid, by_pid)) {
            continue;
        }
        // AppImage / nested runtimes may re-parent to init while still sharing a
        // process group with a host-owned gamescope wrapper.
        if (process_group_has_owner(entry.pgid, entries, by_pid)) {
            continue;
        }
        orphan_roots.push_back(&entry);
    }

    if (orphan_roots.empty()) {
        return 0;
    }

    std::set<pid_t> doomed;
    for (const auto* root : orphan_roots) {
        collect_descendants(root->pid, children, doomed);
    }
    doomed.erase(self);
    doomed.erase(self_group);
    doomed.erase(0);
    doomed.erase(1);

    for (const auto* root : orphan_roots) {
        std::cout << "Reaping orphaned emulator tree (pid " << root->pid
                  << ", no live host): " << root->cmdline << '\n';
    }

    std::set<pid_t> groups;
    for (const pid_t pid : doomed) {
        const auto it = by_pid.find(pid);
        groups.insert(it != by_pid.end() ? it->second->pgid : pid);
    }
    groups.erase(self_group);

    for (const pid_t group : groups) {
        kill(-group, SIGTERM);
    }
    for (const pid_t pid : doomed) {
        kill(pid, SIGTERM);
    }

    for (int i = 0; i < 40 && any_alive(doomed); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (any_alive(doomed)) {
        for (const pid_t group : groups) {
            kill(-group, SIGKILL);
        }
        for (const pid_t pid : doomed) {
            kill(pid, SIGKILL);
        }
    }

    return static_cast<int>(orphan_roots.size());
}

void register_emulator_session_token(const std::string& token) {
    if (token.empty()) {
        return;
    }
    std::lock_guard lock(g_live_tokens_mutex);
    g_live_tokens.insert(token);
}

void unregister_emulator_session_token(const std::string& token) {
    if (token.empty()) {
        return;
    }
    std::lock_guard lock(g_live_tokens_mutex);
    g_live_tokens.erase(token);
}

bool any_registered_emulator_session_token() {
    std::lock_guard lock(g_live_tokens_mutex);
    return !g_live_tokens.empty();
}

int reap_stale_emulator_session_tokens() {
    std::set<std::string> live;
    {
        std::lock_guard lock(g_live_tokens_mutex);
        live = g_live_tokens;
    }

    const auto entries = snapshot_processes();
    const pid_t self = getpid();
    std::map<pid_t, const ProcEntry*> by_pid;
    std::map<pid_t, std::vector<pid_t>> children;
    for (const auto& entry : entries) {
        by_pid.emplace(entry.pid, &entry);
        children[entry.ppid].push_back(entry.pid);
    }

    std::set<pid_t> doomed;
    std::set<std::string> stale_tokens;
    for (const auto& entry : entries) {
        if (entry.pid <= 1 || entry.pid == self) {
            continue;
        }
        const auto token = read_environ_token(
            std::filesystem::path("/proc") / std::to_string(entry.pid) / "environ");
        if (token.empty() || live.count(token) != 0) {
            continue;
        }
        // Still attached to a live host owner? Leave it (registration race).
        if (has_live_owner_ancestor(entry.ppid, by_pid) || is_owner_process(entry)) {
            continue;
        }
        stale_tokens.insert(token);
        collect_descendants(entry.pid, children, doomed);
    }
    doomed.erase(self);
    doomed.erase(0);
    doomed.erase(1);
    if (doomed.empty()) {
        return 0;
    }

    for (const auto& token : stale_tokens) {
        std::cout << "Reaping stale emulator session token=" << token << '\n';
    }
    for (const pid_t pid : doomed) {
        kill(pid, SIGTERM);
    }
    for (int i = 0; i < 40 && any_alive(doomed); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (any_alive(doomed)) {
        for (const pid_t pid : doomed) {
            kill(pid, SIGKILL);
        }
    }
    return static_cast<int>(stale_tokens.size());
}

void release_stale_x11_reservation_locks() {
    if (any_registered_emulator_session_token()) {
        return;
    }
    int removed = 0;
    std::error_code error;
    for (int n = 1; n < 256; ++n) {
        const auto suffix = std::to_string(n);
        if (std::filesystem::exists("/tmp/.X11-unix/X" + suffix, error)) {
            continue;
        }
        const auto lock = "/tmp/.X" + suffix + "-lock";
        if (!std::filesystem::exists(lock, error)) {
            continue;
        }
        if (std::filesystem::remove(lock, error) && !error) {
            ++removed;
        }
    }
    if (removed > 0) {
        std::cout
            << "Cleared " << removed
            << " stale gamescope X reservation lock(s)\n";
    }
}

} // namespace archstreamer
