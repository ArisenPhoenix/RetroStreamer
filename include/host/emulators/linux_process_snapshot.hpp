#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <sys/types.h>

namespace archstreamer {

/** One process as /proc described it when the snapshot was taken. */
struct ProcEntry {
    pid_t pid = 0;
    pid_t ppid = 0;
    pid_t pgid = 0;
    std::string cmdline;
    std::string exe_name;
};

std::vector<ProcEntry> snapshot_processes();

/** Drops the " (deleted)" that /proc/<pid>/exe gains after a rebuild. */
std::string_view strip_deleted_suffix(std::string_view name);

bool is_host_runner(const ProcEntry& entry);

/** True when a host_runner other than `self` is in the snapshot. */
bool any_other_live_host(const std::vector<ProcEntry>& entries, pid_t self);

} // namespace archstreamer
