#pragma once

#include <string>

namespace archstreamer {

/**
 * Last-resort cleanup for emulator trees left behind when a previous host
 * process died without running SessionRuntime / HostRetroArchProcess destructors
 * (crash, kill -9, etc.).
 *
 * Normal session teardown must stop processes via SessionRuntime ownership —
 * do not use this as the primary policy. Call once at host start before any
 * new session launches.
 *
 * If another host_runner is already alive, this is a no-op so a second GUI/host
 * cannot tear down someone else's session (including after a rebuild where
 * /proc/<pid>/exe shows "host_runner (deleted)").
 *
 * Orphans keep feeding their old archstreamer-<slot> sink, mixing that game's
 * audio under the next session. Trees still owned by a live host are left alone.
 *
 * Returns the number of orphan roots that were terminated.
 */
int reap_orphaned_emulator_processes();

/**
 * Track tokens injected as ARCHSTREAMER_SLOT_TOKEN by PosixRetroArchProcess.
 * Used so mid-lobby cleanup can kill abandoned trees without touching live slots.
 */
void register_emulator_session_token(const std::string& token);
void unregister_emulator_session_token(const std::string& token);
[[nodiscard]] bool any_registered_emulator_session_token();

/**
 * Kill processes whose environ still carries ARCHSTREAMER_SLOT_TOKEN but the
 * token is no longer registered (failed stop / AppImage re-exec leftovers).
 * Safe while this host_runner has live sessions. Returns roots terminated.
 */
int reap_stale_emulator_session_tokens();

/**
 * Unlink leftover gamescope X reservation lock files (`/tmp/.Xn-lock`, n>=1)
 * that have no matching `/tmp/.X11-unix/Xn` socket.
 *
 * The gamescope wrapper creates those locks without a filesystem socket so
 * nested Xwayland lands on `:20`. SIGKILL of the helper skips atexit, so the
 * files linger and the next session can fail to open a capture display.
 * Skipped while any `ARCHSTREAMER_SLOT_TOKEN` process is still alive so a
 * sibling slot keeps its reservations. No-op on Windows.
 */
void release_stale_x11_reservation_locks();

} // namespace archstreamer
