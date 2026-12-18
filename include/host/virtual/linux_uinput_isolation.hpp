#pragma once

#include "host/contracts/launch.hpp"

#include <string>
#include <utility>
#include <vector>

namespace archstreamer {

/**
 * Event/js nodes the session process holds for children it spawns.
 *
 * `owner` is the gamepad bus that created the pad (one per session slot). The
 * registry is process-wide, so concurrent slots share it; the owner keeps each
 * slot's emulator from inheriting a sibling slot's grabbed pad (two emulators
 * reading one open file description split its events, dropping releases).
 */
struct IsolatedPadNode {
    std::string path;
    int fd = -1;
    const void* owner = nullptr;
};

/** Remember a pad node opened by this process (the session / host instance). */
void register_isolated_pad_node(IsolatedPadNode node);

/** Drop nodes whose backing device is gone (after uinput destroy). */
void clear_isolated_pad_nodes_for_paths(const std::vector<std::string>& paths);

/** Nodes registered by `owner` only. */
std::vector<IsolatedPadNode> isolated_pad_nodes(const void* owner);

/** Sibling of host_runner: libarchstreamer_pad_access.so */
std::string pad_access_library_path();

/**
 * Env for an emulator child: `owner`'s inherited pad fds + LD_PRELOAD so the
 * child reuses this process's open nodes instead of opening the host /dev/input
 * leak. Pads registered by other owners (sibling slots) are never included.
 */
void contribute_isolated_pad_environment(ProcessEnvironment& env, const void* owner);

/**
 * In the emulator child after fork: keep only stdio + pad fds, compact them,
 * and point ARCHSTREAMER_PAD_ACCESS at the compact fds.
 */
void apply_isolated_pads_in_child();

/** sysfs → /dev/input/eventN and jsN for a uinput write fd. */
std::vector<std::string> input_dev_nodes_for_uinput(int uinput_fd);

/**
 * Open a pad node after udev has granted access and EVIOCGRAB event devices so
 * desktop GLFW/SDL clients get no events. The fd is close-on-exec: only the
 * emulator child it is handed to (apply_isolated_pads_in_child) keeps it.
 */
int hold_input_node_for_session(const std::string& path);

/**
 * Stop the seat/desktop from handing this node to every process of the user.
 * Existing open fds (this process, already-running emulator) keep working.
 */
bool hide_input_node_from_desktop(const std::string& path);

} // namespace archstreamer
