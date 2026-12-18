#include "host/emulators/linux_process_snapshot.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

namespace archstreamer {
namespace {

std::string read_cmdline(const std::filesystem::path& proc_dir) {
    std::ifstream in(proc_dir / "cmdline", std::ios::binary);
    if (!in) {
        return {};
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::replace(raw.begin(), raw.end(), '\0', ' ');
    return raw;
}

bool read_stat_ids(const std::filesystem::path& proc_dir, pid_t& ppid, pid_t& pgid) {
    std::ifstream in(proc_dir / "stat");
    if (!in) {
        return false;
    }
    std::string line;
    std::getline(in, line);
    // comm (field 2) is parenthesized and may contain spaces; parse after the last ')'.
    const auto close = line.rfind(')');
    if (close == std::string::npos) {
        return false;
    }
    // Remaining fields: state ppid pgrp ...
    char state = 0;
    int parsed_ppid = 0;
    int parsed_pgid = 0;
    if (std::sscanf(line.c_str() + close + 1, " %c %d %d", &state, &parsed_ppid, &parsed_pgid) != 3) {
        return false;
    }
    ppid = parsed_ppid;
    pgid = parsed_pgid;
    return true;
}

std::string read_exe_name(const std::filesystem::path& proc_dir) {
    std::error_code ec;
    const auto target = std::filesystem::read_symlink(proc_dir / "exe", ec);
    if (ec) {
        return {};
    }
    return std::string(strip_deleted_suffix(target.filename().string()));
}

} // namespace

std::string_view strip_deleted_suffix(std::string_view name) {
    // After a rebuild, /proc/<pid>/exe often ends with " (deleted)".
    constexpr std::string_view kDeleted = " (deleted)";
    if (name.size() > kDeleted.size() &&
        name.substr(name.size() - kDeleted.size()) == kDeleted) {
        name.remove_suffix(kDeleted.size());
    }
    return name;
}

bool is_host_runner(const ProcEntry& entry) {
    const auto exe = strip_deleted_suffix(entry.exe_name);
    if (exe == "host_runner" || exe == "host_runner.exe") {
        return true;
    }
    // argv0 / flatpak-spawn wrappers still mention the binary name.
    const auto first = entry.cmdline.substr(0, entry.cmdline.find(' '));
    const auto base = std::filesystem::path(first).filename().string();
    return strip_deleted_suffix(base) == "host_runner" ||
        strip_deleted_suffix(base) == "host_runner.exe";
}

bool any_other_live_host(const std::vector<ProcEntry>& entries, pid_t self) {
    return std::any_of(entries.begin(), entries.end(), [self](const ProcEntry& entry) {
        return entry.pid != self && is_host_runner(entry);
    });
}

std::vector<ProcEntry> snapshot_processes() {
    std::vector<ProcEntry> entries;
    std::error_code ec;
    for (const auto& dir : std::filesystem::directory_iterator("/proc", ec)) {
        if (ec) {
            break;
        }
        const auto name = dir.path().filename().string();
        if (name.empty() || !std::all_of(name.begin(), name.end(), ::isdigit)) {
            continue;
        }
        ProcEntry entry;
        entry.pid = static_cast<pid_t>(std::stol(name));
        if (!read_stat_ids(dir.path(), entry.ppid, entry.pgid)) {
            continue;
        }
        entry.cmdline = read_cmdline(dir.path());
        entry.exe_name = read_exe_name(dir.path());
        entries.push_back(std::move(entry));
    }
    return entries;
}

} // namespace archstreamer
