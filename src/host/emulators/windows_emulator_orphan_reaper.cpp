#include "host/emulators/emulator_orphan_reaper.hpp"

namespace archstreamer {

// Windows hosts launch Yuzu directly without gamescope/setsid session trees, and
// WindowsRetroArchProcess uses job-object teardown, so there is nothing to reap.
int reap_orphaned_emulator_processes() {
    return 0;
}

void register_emulator_session_token(const std::string&) {}

void unregister_emulator_session_token(const std::string&) {}

bool any_registered_emulator_session_token() {
    return false;
}

int reap_stale_emulator_session_tokens() {
    return 0;
}

void release_stale_x11_reservation_locks() {}

} // namespace archstreamer
