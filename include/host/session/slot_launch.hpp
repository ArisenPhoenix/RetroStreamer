#pragma once

#include "common/protocol.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/admin/save_active_sessions.hpp"
#include "host/audio/audio_channel.hpp"
#include "host/contracts/launch.hpp"
#include "host/db/cadence_resource_lease.hpp"
#include "host/emulators/retroarch_process.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/hardware/default_host_platform.hpp"
#include "host/input/virtual_keyboard.hpp"
#include "host/session/emulator_backend.hpp"
#include "host/session/launch_types.hpp"
#include "host/session/types.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace archstreamer {

/** Display number out of a `:N` string; 99 when unparseable. */
int parse_virtual_display_number(const std::string& virtual_display);

/** Set virtual pad product ids from a cadence-claimed base. */
void apply_product_id_base(std::vector<VirtualGamepadIdentity>& identities, std::uint16_t base);

/** True when audio comes from one of our own sinks, so the slot gets its own. */
bool should_use_slot_streaming_sink(const std::string& audio_source);

/** Clears the advertised live save profile when the session ends, however it ends. */
struct ActiveSaveSessionGuard {
    std::filesystem::path root;
    int slot = -1;

    ~ActiveSaveSessionGuard() {
        if (slot >= 0 && !root.empty()) {
            clear_active_save_session(root, slot);
        }
    }
};

struct SlotLaunchEnvironment {
    SessionLaunchEnvironment session;
    std::string xtest_display;
};

SlotLaunchEnvironment prepare_slot_launch_environment(
    HostAppConfig& config,
    RetroArchLaunchConfig& launch_config,
    int slot,
    bool host_plays_locally,
    const SessionId& session_id,
    CadenceResourceLease& lease);

/**
 * Add the slot's audio identity and held pads to the emulator environment.
 * Needed before every start: building the launch env replaces the old one.
 */
void apply_slot_child_environment(
    RetroArchLaunchConfig& launch_config,
    const SessionAudioChannel* audio_channel,
    const HostVirtualGamepadBus* gamepads);

struct SlotBackendPrepareRequest {
    int slot = 0;
    SessionPlan& plan;
    SessionBackendPrepareContext& backend;
    VirtualKeyboard* keyboard = nullptr;
};

/** Prepare the emulator backend; on failure tell the clients why, then rethrow. */
void prepare_slot_backend(const SlotBackendPrepareRequest& req);

void print_session_info(
    int slot,
    const HostLaunchPlan& launch_plan,
    const RetroArchLaunchConfig& launch_config,
    const HostAppConfig& config,
    const SaveProfile& save_profile);

/** List a seated client as connected in the host's Users browser. */
void publish_slot_client_presence(
    const std::filesystem::path& save_root,
    int slot,
    ClientId client_id,
    const ClientHello& hello,
    const SessionPlan& plan);

} // namespace archstreamer
