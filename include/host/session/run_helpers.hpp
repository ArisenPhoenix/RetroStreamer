#pragma once

#include "host/contracts/present.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/host_launch_planner.hpp"
#include "host/contracts/media.hpp"
#include "host/video/media_server.hpp"
#include "host/contracts/client_info.hpp"
#include "host/audio/audio_channel.hpp"
#include "host/session/runtime.hpp"
#include "host/audio/streaming_audio_sink.hpp"
#include "host/input/virtual_gamepad.hpp"
#include "host/input/virtual_keyboard.hpp"

#include <chrono>
#include <memory>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

class InputRouter;
class LocalControllerBridge;
class VirtualTouchscreen;
struct SessionBackendState;

/** Soft-fail keyboard plug: retry on virtual Xvfb/Xephyr; single try on host.
 *  Gamescope: deferred — call plug_gamescope_virtual_keyboard_after_start once
 *  nested Xwayland exists (after emulator/gamescope launch).
 */
bool plug_virtual_keyboard_with_retry(
    VirtualKeyboard& keyboard,
    const PresentTarget& present,
    std::string_view log_prefix = {});

/**
 * Discover gamescope nested Xwayland and plug remoted Space/F8 XTest there.
 * Retries briefly while gamescope comes up. Prefer emulator/gamescope process
 * DISPLAY over the host desktop. No-op if already plugged.
 */
bool plug_gamescope_virtual_keyboard_after_start(
    VirtualKeyboard& keyboard,
    const std::string& preferred_display,
    std::optional<int> emulator_pid = std::nullopt,
    std::string_view log_prefix = {});

struct SessionMediaCaptureContext {
    PresentTarget present;
    int nvenc_cuda_device_id = -1;
};

struct SessionMediaStreamContext {
    const MediaPlanConfig& media_config;
    const std::vector<MediaDestination>& destinations;
    std::vector<MediaClientStream>& streams;
};

struct HostMediaStartRequest {
    HostAppConfig& config;
    SessionMediaCaptureContext capture;
    SessionMediaStreamContext stream;
};

/**
 * normalize_audio_backend + make_host_media_server(MediaConfig) + start when A/V enabled.
 * Returns nullptr when neither audio nor video is requested.
 */
std::unique_ptr<MediaServer> start_host_media_server_if_needed(
    const HostMediaStartRequest& req);

/** Returns the session's touchscreen, or null when its system has none. */
std::shared_ptr<VirtualTouchscreen> configure_session_input_router(
    InputRouter& input_router,
    VirtualKeyboard& keyboard,
    const HostLaunchPlan& launch_plan,
    const SessionBackendState& backends,
    const std::vector<ClientInfo>& clients = {});

enum class EmulatorStartFailDetail {
    Brief,
    DirectCli,
};

/** Wait settle_attempts × 50ms; true if emulator is still running. */
bool wait_emulator_running(SessionRuntime& runtime, int settle_attempts = 10);

/** Decode wait-status style codes (plain exit, or 128+signal) for session logs. */
std::string format_emulator_exit_summary(int code);

void start_emulator_and_verify(
    SessionRuntime& runtime,
    EmulatorStartFailDetail fail_detail);

/**
 * Run start_video, which throws when no picture comes. firejail sometimes dies while
 * it checks that the session's address is free; then the emulator is started again.
 */
void start_video_or_relaunch(SessionRuntime& runtime, const std::function<void()>& start_video);

/**
 * Deferred gamescope video latch, 500ms audio re-park, optional A-pulse.
 * Prefer audio_channel (exact-id park). Legacy: audio + audio_slot_index.
 */
void post_emulator_start_warmup(
    MediaServer* media,
    HostAppConfig& config,
    std::vector<MediaClientStream>& streams,
    SessionRuntime& runtime,
    StreamingAudioSink* audio,
    std::optional<int> audio_slot_index,
    VirtualGamepadBus& pads,
    RetroArchPort players,
    VirtualKeyboard* keyboard = nullptr,
    const PresentTarget& present = {},
    const std::string& preferred_display = {},
    std::string_view log_prefix = {},
    SessionAudioChannel* audio_channel = nullptr);

/** Shared park for concurrent slots (mutex) or direct global park. */
void park_session_game_audio(
    StreamingAudioSink* audio,
    std::optional<int> audio_slot_index = std::nullopt);

/** Exact application.id park for an owned concurrent-session channel. */
void park_session_game_audio(SessionAudioChannel* channel);

/** Windows: drop tracked emulator PID for park targeting. Linux: no-op. */
void untrack_session_audio(
    StreamingAudioSink* audio,
    std::optional<int> audio_slot_index = std::nullopt);

/**
 * Per-session loop cadence: local bridge poll, periodic audio park, sleep.
 * Owns the park deadline; call tick() once per loop iteration.
 * When audio_channel is set, park uses that channel only (concurrent path).
 */
class SessionLoopCadence {
public:
    SessionLoopCadence(
        LocalControllerBridge* bridge,
        InputRouter* router,
        StreamingAudioSink* audio,
        std::optional<int> audio_slot_index,
        bool audio_enabled,
        SessionAudioChannel* audio_channel = nullptr);

    void tick();

private:
    LocalControllerBridge* bridge_ = nullptr;
    InputRouter* router_ = nullptr;
    StreamingAudioSink* audio_ = nullptr;
    std::optional<int> audio_slot_index_;
    SessionAudioChannel* audio_channel_ = nullptr;
    bool audio_enabled_ = false;
    std::chrono::steady_clock::time_point next_audio_park_{};
};

void stop_session_runtime(
    std::unique_ptr<SessionRuntime>& runtime,
    bool reset = false);

void unplug_session_keyboard(VirtualKeyboard* keyboard);

void stop_session_media(std::unique_ptr<MediaServer>& media);

} // namespace archstreamer
