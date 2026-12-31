#include "client/client_app.hpp"

#include "client/client_media_playback.hpp"
#include "client/controller_backend.hpp"
#include "client/input_sender.hpp"
#include "client/keyboard_poller.hpp"
#include "client/session_service.hpp"
#include "client/video_window_geometry.hpp"
#include "common/addresses.hpp"
#include "common/client_debug_log.hpp"
#include "common/link_capability.hpp"
#include "common/platform/default_platform.hpp"
#include "common/serialization.hpp"
#include "common/time.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace archstreamer {
namespace {

bool is_number(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    for (const auto character : value) {
        if (character < '0' || character > '9') {
            return false;
        }
    }
    return true;
}

bool same_controls(const ControllerState& a, const ControllerState& b) {
    return a.buttons == b.buttons &&
        a.left_x == b.left_x &&
        a.left_y == b.left_y &&
        a.right_x == b.right_x &&
        a.right_y == b.right_y &&
        a.left_trigger == b.left_trigger &&
        a.right_trigger == b.right_trigger;
}

std::string format_pad_state(const ControllerState& pad) {
    std::ostringstream out;
    out << "buttons=0x" << std::hex << pad.buttons << std::dec
        << " sticks=" << pad.left_x << ',' << pad.left_y
        << '/' << pad.right_x << ',' << pad.right_y
        << " triggers=" << pad.left_trigger << '/' << pad.right_trigger;
    return out.str();
}

bool handle_control_message(TcpStream& stream, const ClientAppCallbacks& callbacks, ClientRunResult& result) {
    if (!stream.readable()) {
        return true;
    }

    const auto payload = receive_client_control_payload(stream);
    if (const auto* ended = std::get_if<SessionEnded>(&payload); ended != nullptr) {
        result.ended_reason = ended->reason;
        if (callbacks.on_session_ended) {
            callbacks.on_session_ended(ended->reason);
        }
        return false;
    }
    if (const auto* error = std::get_if<ErrorPacket>(&payload); error != nullptr) {
        throw std::runtime_error("host ended session: " + error->message);
    }
    if (const auto* disc = std::get_if<DiscControlResponse>(&payload); disc != nullptr) {
        if (callbacks.disc_control) {
            callbacks.disc_control->set_response(*disc);
        }
        if (callbacks.on_status) {
            callbacks.on_status(
                disc->ok ? ("Disc control: " + disc->message)
                         : ("Disc control failed: " + disc->message));
        }
    }
    if (const auto* link = std::get_if<LinkResponse>(&payload); link != nullptr) {
        if (callbacks.link_control) {
            callbacks.link_control->set_response(*link);
        }
        if (callbacks.on_status) {
            callbacks.on_status(
                link->ok ? ("Link: " + link->message)
                         : ("Link failed: " + link->message));
        }
    }
    if (const auto* soft_keyboard = std::get_if<SoftKeyboardRequest>(&payload);
        soft_keyboard != nullptr) {
        if (callbacks.soft_keyboard) {
            callbacks.soft_keyboard->set_request(*soft_keyboard);
        }
        if (callbacks.on_status) {
            callbacks.on_status(
                "Host requested pad keyboard" +
                (soft_keyboard->prompt.empty()
                     ? std::string{}
                     : (": " + soft_keyboard->prompt)));
        }
    }
    if (const auto* screens = std::get_if<DsScreenLayout>(&payload); screens != nullptr) {
        if (callbacks.ds_touch) {
            callbacks.ds_touch->set_layout(*screens);
        }
    }
    // Mid-session MediaEndpoint after a quality cutover updates the video URI only.
    // Do not realign audio — Opus is still on the live timeline.
    if (const auto* endpoint = std::get_if<MediaEndpoint>(&payload); endpoint != nullptr) {
        result.media_endpoint = *endpoint;
        if (callbacks.on_status) {
            callbacks.on_status("Host media endpoint updated.");
        }
    }
    if (const auto* pending = std::get_if<MediaVideoPending>(&payload); pending != nullptr) {
        if (callbacks.video_cutover) {
            callbacks.video_cutover->set_pending(pending->video_uri);
        }
        if (callbacks.on_status) {
            callbacks.on_status("Host staging new video quality…");
        }
    }

    return true;
}

std::vector<std::string> device_ids(const std::vector<ControllerDevice>& devices) {
    std::vector<std::string> ids;
    for (const auto& device : devices) {
        ids.push_back(device.id);
    }
    return ids;
}

std::vector<ControllerInfo> controller_info(const std::vector<ControllerDevice>& devices) {
    std::vector<ControllerInfo> controllers;
    for (const auto& device : devices) {
        controllers.push_back(ControllerInfo{
            static_cast<LocalPlayerIndex>(controllers.size()),
            device.name,
            device.guid,
            device.vendor_id,
            device.product_id,
        });
    }
    return controllers;
}

ClientControllers find_controllers(const ClientAppConfig& config, const ClientAppCallbacks& callbacks) {
    ClientControllers controllers;
    if (config.filter.requested_players == 0) {
        return controllers;
    }
    controllers.backend = std::make_shared<ControllerBackend>();
    const auto devices = controllers.backend->list_devices();
    const auto chosen = choose_controllers(devices, config);
    for (const auto index : chosen) {
        controllers.selected.push_back(devices[index]);
    }
    // Opened now, so that pads coming and going until the game starts cannot swap them.
    controllers.backend->open_selected(device_ids(controllers.selected));
    if (callbacks.on_controllers) {
        callbacks.on_controllers(devices, chosen);
    }
    return controllers;
}

} // namespace

std::optional<GameId> select_game_id(const GameList& list, const std::optional<std::string>& selector) {
    if (!selector.has_value()) {
        if (list.games.empty()) {
            return std::nullopt;
        }
        return list.games.front().id;
    }
    if (selector->empty()) {
        return std::nullopt;
    }
    if (is_number(*selector)) {
        const auto index = static_cast<std::size_t>(std::stoul(*selector));
        if (index >= list.games.size()) {
            throw std::runtime_error("game index is out of range");
        }
        return list.games[index].id;
    }

    for (const auto& game : list.games) {
        if (game.id == *selector) {
            return game.id;
        }
    }
    throw std::runtime_error("game id was not found in the host game list");
}

bool contains_game_id(const GameList& list, const GameId& game_id) {
    for (const auto& game : list.games) {
        if (game.id == game_id) {
            return true;
        }
    }

    return false;
}

std::vector<std::size_t> choose_controllers(
    const std::vector<ControllerDevice>& devices,
    const ClientAppConfig& config) {
    const std::size_t players = config.filter.requested_players;
    std::vector<std::size_t> chosen;
    if (!config.selected_controllers.empty()) {
        for (const auto& wanted : config.selected_controllers) {
            const auto found = std::find_if(devices.begin(), devices.end(), [&](const auto& device) {
                return device.path == wanted.path && device.guid == wanted.guid;
            });
            if (found == devices.end()) {
                throw std::runtime_error(
                    "controller is no longer connected: " + wanted.name + "; refresh controllers and select again");
            }
            chosen.push_back(static_cast<std::size_t>(found - devices.begin()));
        }
    } else if (!config.controller_indexes.empty()) {
        chosen = config.controller_indexes;
        for (const auto index : chosen) {
            if (index >= devices.size()) {
                throw std::runtime_error("controller index is out of range");
            }
        }
    } else if (config.auto_select_controller && players == 1 && devices.size() == 1) {
        chosen.push_back(0);
    }
    if (chosen.size() < players) {
        throw std::runtime_error(
            "select " + std::to_string(players) + " controller(s) before joining as a player (" +
            std::to_string(devices.size()) + " connected)");
    }
    chosen.resize(players);
    return chosen;
}

std::vector<ControllerDevice> ClientApp::list_controllers() const {
    ControllerBackend backend;
    return backend.list_devices();
}

ActiveSessionInfo ClientApp::active_session_info(const std::string& host, std::uint16_t control_port) const {
    return ClientSessionService(host, control_port).active_session_info();
}

ClientCatalogView ClientApp::fetch_catalog(
    const ClientAppConfig& config,
    const ClientAppCallbacks& callbacks) const {
    ClientSessionService session_service(config.host, config.control_port);
    auto pending_session = session_service.begin();
    // Host blocks in receive_packet after GameList until Hello / LobbyPresence / close.
    // Finish or drop that handshake before art so the accept loop can serve other clients.
    std::string login_error;
    const bool want_presence =
        valid_username(config.username) && !config.password.empty();
    if (want_presence) {
        try {
            session_service.apply_authenticated_catalog_filter(
                pending_session, config.username, config.password);
        } catch (const std::exception& error) {
            pending_session.stream = TcpStream{};
            login_error = error.what();
        }
    } else {
        pending_session.stream = TcpStream{};
    }
    session_service.sync_catalog_art(pending_session);
    auto filtered_catalog = filter_games(pending_session.game_list, config.filter);
    if (callbacks.on_catalog) {
        callbacks.on_catalog(pending_session.game_list, filtered_catalog);
    }

    return ClientCatalogView{
        std::move(pending_session.game_list),
        std::move(filtered_catalog),
        std::move(pending_session.art_cache_root),
        std::move(login_error),
    };
}

ClientSessionDraft ClientApp::begin_session(
    const ClientAppConfig& config,
    const ClientAppCallbacks& callbacks,
    const std::function<bool()>& should_stop) const {
    // Before connecting: a slow controller would otherwise leave the host waiting for our
    // hello, and it serves no other new connection until that arrives.
    auto controllers = find_controllers(config, callbacks);
    if (should_stop && should_stop()) {
        throw std::runtime_error("client stopped");
    }
    ClientSessionService session_service(config.host, config.control_port);
    // Join socket: GameList then ClientHello only. LobbyPresence on this socket would
    // park the connection in the host presence list and discard the Hello. Art was
    // already fetched on Connect via separate sockets.
    auto pending_session = session_service.begin(should_stop);
    auto filtered_catalog = filter_games(pending_session.game_list, config.filter);
    if (callbacks.on_catalog) {
        callbacks.on_catalog(pending_session.game_list, filtered_catalog);
    }

    return ClientSessionDraft{
        std::move(pending_session),
        std::move(filtered_catalog),
        std::move(controllers),
    };
}

ClientRunResult ClientApp::join_session(
    ClientSessionDraft draft,
    const ClientAppConfig& config,
    const std::function<bool()>& should_stop,
    const ClientAppCallbacks& callbacks) const {
    if (!valid_username(config.username)) {
        throw std::runtime_error("username must be 1-64 characters and contain only letters, numbers, underscores, or hyphens");
    }
    if (!valid_player_count(config.filter.requested_players)) {
        throw std::runtime_error(
            "requested players must be 0 to " + std::to_string(MaxPlayersPerClient));
    }
    if (config.role == ClientParticipantRole::Viewer && config.filter.requested_players != 0) {
        throw std::runtime_error("viewer clients cannot request player seats");
    }

    ClientRunResult result;
    result.full_catalog = draft.pending_session.game_list;
    result.filtered_catalog = draft.filtered_catalog;

    result.selected_game_id = select_game_id(result.filtered_catalog, config.game_selector);
    if (result.selected_game_id.has_value() && !contains_game_id(result.full_catalog, *result.selected_game_id)) {
        throw std::runtime_error("selected game is not in the host game list");
    }
    if (!result.selected_game_id.has_value() && result.filtered_catalog.games.empty()) {
        throw std::runtime_error("no games match the selected filters");
    }

    const auto hello_base = draft.pending_session.session.make_hello(
        config.username,
        config.display_name.empty() ? config.username : config.display_name,
        result.selected_game_id,
        config.session_mode,
        config.filter.requested_players,
        controller_info(draft.controllers.selected),
        config.wants_video,
        config.wants_audio,
        config.password);
    auto hello = hello_base;
    hello.display_layout = config.display_layout;
    ClientSessionService session_service(config.host, config.control_port);
    if (callbacks.on_status) {
        callbacks.on_status("Waiting for the host to accept the join and start the session; multiplayer may require more players.");
    }
    auto joined_session = session_service.finish_join(
        std::move(draft.pending_session),
        hello,
        callbacks.on_password_change_required,
        should_stop);
    auto& session = joined_session.session;

    result.client_id = session.client_id();
    result.seats = session.seats();
    result.ready = joined_session.ready;
    if (callbacks.on_connected && result.client_id.has_value()) {
        callbacks.on_connected(ClientConnectionInfo{
            *result.client_id,
            config.username,
            config.role,
            config.session_mode,
            result.selected_game_id,
        });
    }
    if (callbacks.on_seat_assignment) {
        callbacks.on_seat_assignment(result.seats);
    }
    if (callbacks.on_session_ready) {
        callbacks.on_session_ready(result.ready);
    }

    const auto start = session_service.wait_for_starting(joined_session.stream, should_stop);
    result.starting = start.starting;
    result.media_endpoint = start.media_endpoint;

    auto media_receiver = ClientMediaPlayback{};
    auto video_cutover = callbacks.video_cutover;
    if (!video_cutover) {
        video_cutover = std::make_shared<MediaVideoCutoverBridge>();
    }
    std::uint64_t video_embed_serial = 0;
    // Ensure control-message handling can queue staging URIs for this session.
    ClientAppCallbacks session_callbacks = callbacks;
    session_callbacks.video_cutover = video_cutover;
    const bool expect_video =
        config.wants_video &&
        result.media_endpoint.has_value() &&
        !result.media_endpoint->video_uri.empty();
    const bool expect_audio =
        config.wants_audio &&
        result.media_endpoint.has_value() &&
        !result.media_endpoint->audio_uri.empty();
    if (expect_video || expect_audio) {
        if (callbacks.on_media_endpoint) {
            callbacks.on_media_endpoint(*result.media_endpoint);
        }
        const auto endpoint = MediaEndpoint{
            expect_video ? result.media_endpoint->video_uri : "",
            expect_audio ? result.media_endpoint->audio_uri : "",
        };
        const auto strategy = config.synced_av
            ? ClientMediaPlayback::Strategy::Synced
            : ClientMediaPlayback::Strategy::Legacy;
        media_receiver.connect(
            endpoint,
            strategy,
            config.video_embed_xid,
            config.video_embed);
        if (config.video_embed) {
            int w = 0;
            int h = 0;
            if (config.video_embed->take_size(w, h, video_embed_serial)) {
                media_receiver.apply_video_overlay_geometry(w, h);
            }
        }
        if (config.synced_av && callbacks.on_status) {
            callbacks.on_status("Using synced A/V pipeline (shared GStreamer clock).");
        }
        if (config.video_embed_xid != 0 && callbacks.on_status) {
            callbacks.on_status("Video embedding into ArchStreamer window.");
        }
        if (callbacks.on_status) {
            if (!media_receiver.video_pipeline_info().empty()) {
                callbacks.on_status("Video pipeline: " + media_receiver.video_pipeline_info());
            }
            if (!media_receiver.audio_pipeline_info().empty()) {
                callbacks.on_status("Audio pipeline: " + media_receiver.audio_pipeline_info());
            }
            if (expect_video) {
                const auto port = video_port_from_endpoint(*result.media_endpoint);
                callbacks.on_status(
                    "If no video window appears, open UDP " + std::to_string(port) +
                    "+ on THIS client (firewalld/ufw). Control/input can work while media is blocked.");
            }
        }
    }
    if (callbacks.on_session_starting) {
        callbacks.on_session_starting(result.starting);
    }
    if (callbacks.disc_control) {
        std::lock_guard lock(callbacks.disc_control->mutex);
        callbacks.disc_control->session_active = true;
        callbacks.disc_control->active_game_id = result.selected_game_id.value_or(GameId{});
        callbacks.disc_control->disc_labels.clear();
        for (const auto& game : result.full_catalog.games) {
            if (result.selected_game_id.has_value() && game.id == *result.selected_game_id) {
                callbacks.disc_control->disc_labels = game.playlist_discs;
                break;
            }
        }
    }
    if (callbacks.link_control) {
        std::lock_guard lock(callbacks.link_control->mutex);
        callbacks.link_control->session_active = true;
        callbacks.link_control->active_game_id = result.selected_game_id.value_or(GameId{});
        callbacks.link_control->system_key.clear();
        callbacks.link_control->link_capable = false;
        for (const auto& game : result.full_catalog.games) {
            if (result.selected_game_id.has_value() && game.id == *result.selected_game_id) {
                callbacks.link_control->system_key = game.system_key;
                callbacks.link_control->link_capable = system_supports_link(game.system_key);
                break;
            }
        }
    }
    if (callbacks.controller_map_prefs) {
        std::string system_key;
        for (const auto& game : result.full_catalog.games) {
            if (result.selected_game_id.has_value() && game.id == *result.selected_game_id) {
                system_key = game.system_key;
                break;
            }
        }
        const auto family = controller_map_family_from_system_key(system_key);
        callbacks.controller_map_prefs->set_active_family(family);
        if (callbacks.on_status) {
            std::string message = "Controller mapping: ";
            message += controller_map_family_title(family);
            if (!system_key.empty()) {
                message += " (system ";
                message += system_key;
                message += ")";
            }
            callbacks.on_status(message);
        }
        if (callbacks.on_controller_map_family) {
            callbacks.on_controller_map_family(family);
        }
    }
    if (callbacks.emulator_control) {
        callbacks.emulator_control->reset();
    }

    // Declared before the input thread, which reads the pads through it.
    const auto controller_backend = std::move(draft.controllers.backend);
    auto input_sender = std::optional<InputSender>{};
    auto input_socket = std::optional<UdpSocket>{};
    std::atomic<bool> input_stop{false};
    std::thread input_thread;
    // Unwinding past a joinable std::thread calls std::terminate. The session loop below
    // throws whenever the host drops mid-session, so the join cannot live only on the
    // normal exit path. Declared after the thread so it runs before the thread's dtor,
    // and before the backend/sender/socket the thread holds references to.
    struct JoinInputThread {
        std::atomic<bool>& stop;
        std::thread& thread;
        ~JoinInputThread() {
            stop.store(true, std::memory_order_relaxed);
            if (thread.joinable()) {
                thread.join();
            }
        }
    } join_input_thread{input_stop, input_thread};
    const bool want_pads =
        config.input_port.has_value() &&
        config.filter.requested_players > 0 &&
        result.client_id.has_value();
    const auto keyboard_enabled = [&config, live = callbacks.send_keyboard] {
        return live != nullptr ? live->load(std::memory_order_relaxed) : config.send_keyboard;
    };
    // Viewers request 0 pads but still need remoted keyboard (Space=FF hold; P→EmulatorControl).
    const bool can_send_keyboard =
        config.input_port.has_value() &&
        (config.send_keyboard || callbacks.send_keyboard != nullptr) &&
        result.client_id.has_value();
    const bool want_keyboard = can_send_keyboard && keyboard_enabled();
    const bool want_touch =
        config.input_port.has_value() &&
        callbacks.ds_touch != nullptr &&
        result.client_id.has_value();
    if (want_pads || can_send_keyboard || want_touch) {
        input_sender.emplace(*result.client_id, session.udp_session_token());
        input_socket.emplace();
        // Build the poller on the session worker thread so status lands in the GUI log
        // (the input thread must not touch Qt widgets).
        std::unique_ptr<KeyboardPoller> keyboard_poller;
        if (want_keyboard) {
            keyboard_poller = std::make_unique<KeyboardPoller>();
            if (callbacks.on_status) {
                callbacks.on_status(keyboard_poller->backend_status());
            }
        }
        if (want_pads && callbacks.on_input_streaming_started) {
            callbacks.on_input_streaming_started(config.host, *config.input_port);
        } else if ((want_keyboard || want_touch) && callbacks.on_status) {
            callbacks.on_status(
                "Sending remoted " +
                std::string(want_keyboard && want_touch
                                ? "keyboard+touch"
                                : (want_touch ? "touch" : "keyboard")) +
                " to " + config.host + ":" + std::to_string(*config.input_port));
        }

        // Dedicated thread: media/TCP work on the session loop must not stall pads.
        // ~250 Hz keepalive + triple-send on edges (fresh timestamps) for Wi‑Fi loss.
        input_thread = std::thread([
            &input_stop,
            &controller_backend,
            &input_sender,
            &input_socket,
            &config,
            want_pads,
            can_send_keyboard,
            keyboard_enabled,
            controller_map_prefs = callbacks.controller_map_prefs,
            emulator_control = callbacks.emulator_control,
            soft_keyboard = callbacks.soft_keyboard,
            ds_touch = callbacks.ds_touch,
            keyboard_poller = std::move(keyboard_poller)
        ]() mutable {
            std::array<ControllerState, MaxPlayersPerClient> last_sent{};
            std::array<bool, MaxPlayersPerClient> have_last_sent{};
            KeyboardState last_keys{};
            bool have_last_keys = false;
            bool prev_p_down = false;
            bool prev_f_down = false;
            bool ff_latched = false;
            bool ff_held_stable = false;
            int ff_hold_ticks = 0;
            bool keyboard_pad_active_sent = false;
            int keyboard_release_ticks = 0;
            std::array<ControllerMapApplyState, MaxPlayersPerClient> map_apply_states{};
            constexpr auto kInputTick = std::chrono::milliseconds(4);
            constexpr int kChangeCopies = 3;
            constexpr int kKeyboardReleaseTicks = 50;
            while (!input_stop.load(std::memory_order_relaxed)) {
                const auto tick_start = std::chrono::steady_clock::now();
                ControllerMapProfile map_profile{};
                if (controller_map_prefs) {
                    map_profile = controller_map_prefs->snapshot_active();
                }
                bool any_ff_held = false;
                bool any_screen_swap = false;
                KeyboardState keyboard_wire{};
                bool have_keyboard_sample = false;
                std::uint32_t keyboard_pad_buttons = 0;
                const bool send_keyboard = can_send_keyboard && keyboard_enabled();
                if (send_keyboard && !keyboard_poller) {
                    keyboard_poller = std::make_unique<KeyboardPoller>();
                } else if (!send_keyboard && keyboard_poller) {
                    // Switched off: the F key cannot end its fast-forward any more, and
                    // keys that are down now would stay down on the host.
                    keyboard_poller.reset();
                    prev_p_down = false;
                    prev_f_down = false;
                    ff_latched = false;
                    keyboard_release_ticks = kKeyboardReleaseTicks;
                }
                if (send_keyboard) {
                    keyboard_release_ticks = 0;
                } else if (keyboard_release_ticks > 0) {
                    --keyboard_release_ticks;
                    have_keyboard_sample = true;
                }
                if (keyboard_poller) {
                    if (const auto keys = keyboard_poller->poll(); keys.has_value()) {
                        keyboard_wire = *keys;
                        have_keyboard_sample = true;
                        const bool osk_open =
                            soft_keyboard != nullptr && soft_keyboard->is_dialog_open();
                        if (osk_open) {
                            keyboard_wire.keys = 0;
                            prev_p_down = false;
                            prev_f_down = false;
                        } else {
                            const bool p_down = key_down(keyboard_wire, KeyP);
                            if (p_down && !prev_p_down && emulator_control) {
                                emulator_control->toggle_pause();
                            }
                            prev_p_down = p_down;

                            const bool f_down = key_down(keyboard_wire, KeyF);
                            if (f_down && !prev_f_down) {
                                ff_latched = !ff_latched;
                            }
                            prev_f_down = f_down;

                            if (key_down(keyboard_wire, KeySpace)) {
                                any_ff_held = true;
                            }
                            if (key_down(keyboard_wire, KeyEnter)) {
                                keyboard_pad_buttons |= ButtonA;
                            }
                            if (key_down(keyboard_wire, KeyShift)) {
                                keyboard_pad_buttons |= ButtonB;
                            }
                            if (key_down(keyboard_wire, KeyUp)) {
                                keyboard_pad_buttons |= ButtonDpadUp;
                            }
                            if (key_down(keyboard_wire, KeyDown)) {
                                keyboard_pad_buttons |= ButtonDpadDown;
                            }
                            if (key_down(keyboard_wire, KeyLeft)) {
                                keyboard_pad_buttons |= ButtonDpadLeft;
                            }
                            if (key_down(keyboard_wire, KeyRight)) {
                                keyboard_pad_buttons |= ButtonDpadRight;
                            }
                            keyboard_wire.keys &= ~(
                                static_cast<std::uint32_t>(KeySpace) |
                                static_cast<std::uint32_t>(KeyUp) |
                                static_cast<std::uint32_t>(KeyDown) |
                                static_cast<std::uint32_t>(KeyLeft) |
                                static_cast<std::uint32_t>(KeyRight) |
                                static_cast<std::uint32_t>(KeyEnter) |
                                static_cast<std::uint32_t>(KeyP) |
                                static_cast<std::uint32_t>(KeyF) |
                                static_cast<std::uint32_t>(KeyShift));
                        }
                    }
                }
                any_ff_held = any_ff_held || ff_latched;
                if (want_pads) {
                    for (LocalPlayerIndex player = 0; player < config.filter.requested_players; ++player) {
                        auto state = std::optional<ControllerState>{};
                        if (controller_backend != nullptr) {
                            state = controller_backend->poll(player);
                        }
                        const bool use_keyboard_pad =
                            player == 0 && (keyboard_pad_buttons != 0 || keyboard_pad_active_sent);
                        if (!state.has_value() && !use_keyboard_pad) {
                            continue;
                        }
                        auto combined = state.value_or(ControllerState{});
                        if (player == 0) {
                            combined.buttons |= keyboard_pad_buttons;
                        }
                        const bool changed =
                            !have_last_sent[player] || !same_controls(last_sent[player], combined);
                        // Always send each tick so lost button-down edges recover quickly.
                        const int copies = changed ? kChangeCopies : 1;
                        ControllerMapApplyExtras map_extras{};
                        auto mapped = apply_controller_button_map(
                            combined,
                            map_profile,
                            map_apply_states[player],
                            map_extras);
                        any_ff_held = any_ff_held || map_extras.fast_forward_held;
                        any_screen_swap = any_screen_swap || map_extras.screen_swap_edge;
                        if (changed) {
                            client_debug_log_ctrl(
                                "pad P" + std::to_string(player + 1) + " → " +
                                format_pad_state(mapped));
                        }
                        for (int copy = 0; copy < copies; ++copy) {
                            auto sample = mapped;
                            // Distinct timestamps so host ordering accepts each UDP copy.
                            sample.timestamp_us =
                                archstreamer::steady_timestamp_us() + static_cast<std::uint64_t>(copy);
                            if (copy > 0) {
                                sample.sequence = mapped.sequence + static_cast<std::uint32_t>(copy);
                            }
                            const auto packet = input_sender->make_input(player, sample);
                            try {
                                input_socket->send_to(
                                    serialize_packet(packet),
                                    config.host,
                                    *config.input_port);
                            } catch (...) {
                                // Transient send failures should not kill the session loop.
                            }
                        }
                        last_sent[player] = combined;
                        have_last_sent[player] = true;
                    }
                    keyboard_pad_active_sent = keyboard_pad_buttons != 0;
                }
                if (emulator_control) {
                    // Hold the last stable FF for ~48ms so a noisy keymap cannot
                    // spam Ryujinx F1 VSync taps (3-state cycle desyncs, F won't off).
                    if (any_ff_held == ff_held_stable) {
                        ff_hold_ticks = 0;
                    } else if (++ff_hold_ticks >= 12) {
                        ff_held_stable = any_ff_held;
                        ff_hold_ticks = 0;
                    }
                    emulator_control->set_fast_forward_held(ff_held_stable);
                    if (any_screen_swap) {
                        emulator_control->request_screen_swap();
                    }
                }

                if (have_keyboard_sample) {
                    const bool changed = !have_last_keys || !same_keys(last_keys, keyboard_wire);
                    const int copies = changed ? kChangeCopies : 1;
                    if (changed) {
                        std::ostringstream hex;
                        hex << std::hex << keyboard_wire.keys;
                        client_debug_log_ctrl("keyboard keys=0x" + hex.str());
                    }
                    for (int copy = 0; copy < copies; ++copy) {
                        auto sample = keyboard_wire;
                        sample.timestamp_us =
                            archstreamer::steady_timestamp_us() + static_cast<std::uint64_t>(copy);
                        if (copy > 0) {
                            sample.sequence = keyboard_wire.sequence + static_cast<std::uint32_t>(copy);
                        }
                        const auto packet = input_sender->make_keyboard(0, sample);
                        try {
                            input_socket->send_to(
                                serialize_packet(packet),
                                config.host,
                                *config.input_port);
                        } catch (...) {
                        }
                    }
                    last_keys = keyboard_wire;
                    have_last_keys = true;
                }

                if (ds_touch) {
                    // Drain the whole queue so press+release in one tick both go out.
                    while (const auto touch = ds_touch->take_sample()) {
                        try {
                            const auto packet = input_sender->make_touch(
                                0, touch->norm_x, touch->norm_y, touch->pressed);
                            input_socket->send_to(
                                serialize_packet(packet),
                                config.host,
                                *config.input_port);
                        } catch (...) {
                        }
                    }
                }

                const auto elapsed = std::chrono::steady_clock::now() - tick_start;
                if (elapsed < kInputTick) {
                    std::this_thread::sleep_for(kInputTick - elapsed);
                }
            }
        });
    } else if (callbacks.on_waiting_without_input) {
        callbacks.on_waiting_without_input();
    }

    std::uint32_t heartbeat_sequence = 0;
    std::uint64_t last_decoded_frames = 0;
    bool video_was_running = false;
    auto next_heartbeat = std::chrono::steady_clock::now();
    auto media_watch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto media_watch_armed = static_cast<bool>(media_receiver);
    // Cooldown so host ladder hints / rapid Resync clicks do not restart in a loop.
    auto next_resync_allowed = std::chrono::steady_clock::now();
    int zero_frame_streak = 0;
    bool audio_realign_after_video_stall = false;
    // Retry guard: a failed swap must not respin every loop iteration.
    std::string attempted_video_switch;
    while (!should_stop()) {
        if (!handle_control_message(joined_session.stream, session_callbacks, result)) {
            break;
        }
        if (const auto pending = video_cutover->take_pending(); pending.has_value()) {
            if (media_receiver.begin_video_pending(*pending)) {
                client_debug_log_video("staging cutover uri=" + *pending);
                if (session_callbacks.on_status) {
                    session_callbacks.on_status("Warming staged video quality…");
                }
            } else if (session_callbacks.on_status) {
                client_debug_log_video("staging cutover failed to open");
                session_callbacks.on_status("Failed to open staged video path.");
            }
        }
        if (const auto ready_uri = media_receiver.poll_video_cutover(); ready_uri.has_value()) {
            try {
                joined_session.stream.send_packet(serialize_packet(MediaVideoReady{*ready_uri}));
                if (session_callbacks.on_status) {
                    session_callbacks.on_status("Staged video ready; telling host to drop old encode.");
                }
            } catch (const std::exception& error) {
                if (session_callbacks.on_status) {
                    session_callbacks.on_status(
                        std::string("Failed to ACK video cutover: ") + error.what());
                }
            }
        }
        // Legacy already displays the staging port before ACK. MediaEndpoint is
        // bookkeeping + promote (adopt warm process / Synced reconnect). The host
        // may have already killed the old encode by the time this arrives.
        if (result.media_endpoint.has_value() && media_receiver &&
            !result.media_endpoint->video_uri.empty() &&
            result.media_endpoint->video_uri != media_receiver.endpoint().video_uri &&
            result.media_endpoint->video_uri != attempted_video_switch) {
            attempted_video_switch = result.media_endpoint->video_uri;
            if (media_receiver.switch_video(attempted_video_switch)) {
                client_debug_log_video("promoted staged uri=" + attempted_video_switch);
                if (session_callbacks.on_status) {
                    session_callbacks.on_status("Promoted staged video quality.");
                }
            } else if (session_callbacks.on_status) {
                client_debug_log_video("promote staged failed uri=" + attempted_video_switch);
                session_callbacks.on_status("Failed to promote staged video quality.");
            }
        }
        if (callbacks.disc_control) {
            if (const auto request = callbacks.disc_control->take_pending(); request.has_value()) {
                try {
                    joined_session.stream.send_packet(serialize_packet(*request));
                } catch (const std::exception& error) {
                    if (callbacks.on_status) {
                        callbacks.on_status(std::string("Failed to send disc request: ") + error.what());
                    }
                }
            }
        }
        if (callbacks.link_control) {
            if (const auto request = callbacks.link_control->take_pending(); request.has_value()) {
                try {
                    joined_session.stream.send_packet(serialize_packet(*request));
                } catch (const std::exception& error) {
                    if (callbacks.on_status) {
                        callbacks.on_status(std::string("Failed to send link request: ") + error.what());
                    }
                }
            }
        }
        if (callbacks.soft_keyboard) {
            if (const auto response = callbacks.soft_keyboard->take_response(); response.has_value()) {
                try {
                    joined_session.stream.send_packet(serialize_packet(*response));
                } catch (const std::exception& error) {
                    if (callbacks.on_status) {
                        callbacks.on_status(
                            std::string("Failed to send soft keyboard response: ") + error.what());
                    }
                }
            }
        }
        if (callbacks.emulator_control && result.client_id.has_value()) {
            if (const auto control =
                    callbacks.emulator_control->take_pending(*result.client_id);
                control.has_value()) {
                try {
                    joined_session.stream.send_packet(serialize_packet(*control));
                } catch (const std::exception& error) {
                    if (callbacks.on_status) {
                        callbacks.on_status(
                            std::string("Failed to send emulator control: ") + error.what());
                    }
                }
            }
        }
        if (joined_session.stream.peer_closed()) {
            result.host_disconnected = true;
            client_debug_log_conn("host disconnected (control socket closed)");
            if (callbacks.on_host_disconnected) {
                callbacks.on_host_disconnected();
            }
            break;
        }

        if (expect_video && media_receiver) {
            if (media_receiver.video_running()) {
                video_was_running = true;
            } else if (video_was_running) {
                // Closing the sink window (or a mid-session pipeline crash) stops gst-launch.
                // Tear media down immediately so a leftover audio process cannot keep playing.
                media_receiver.disconnect();
                result.ended_reason = "video window closed";
                if (callbacks.on_session_ended) {
                    callbacks.on_session_ended(*result.ended_reason);
                }
                break;
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (media_receiver) {
            if (config.video_embed) {
                int w = 0;
                int h = 0;
                if (config.video_embed->take_size(w, h, video_embed_serial)) {
                    media_receiver.apply_video_overlay_geometry(w, h);
                }
                if (config.video_embed->take_expose()) {
                    media_receiver.expose_video_overlay();
                }
            }
            if (media_receiver.poll() && callbacks.on_status) {
                callbacks.on_status("Audio output rebound.");
            }
        }
        if (controller_backend != nullptr) {
            if (auto hotplug = controller_backend->take_hotplug_status();
                hotplug.has_value() && callbacks.on_status) {
                callbacks.on_status(*hotplug);
            }
        }
        const bool want_resync =
            callbacks.media_resync && callbacks.media_resync->take();
        if (want_resync && media_receiver.has_endpoint() && now >= next_resync_allowed) {
            // Legacy: restart audio only so it meets the current video edge.
            // Synced: full pipeline restart (single process).
            if (media_receiver.resync_audio()) {
                next_resync_allowed = now + std::chrono::seconds(15);
                zero_frame_streak = 0;
                audio_realign_after_video_stall = false;
                last_decoded_frames = media_receiver.decoded_frame_count();
                client_debug_log_audio("manual / requested realign to video");
                if (callbacks.on_status) {
                    callbacks.on_status("Realigned audio to video.");
                }
            }
        }
        if (media_watch_armed && now >= media_watch_deadline) {
            media_watch_armed = false;
            if (expect_video && media_receiver && !media_receiver.video_running()) {
                if (callbacks.on_status) {
                    callbacks.on_status("Video receiver died — check GStreamer plugins / display sink.");
                }
            } else if (expect_audio && media_receiver && !media_receiver.audio_running()) {
                if (callbacks.on_status) {
                    callbacks.on_status("Audio receiver died — check GStreamer Opus/Pulse plugins.");
                }
            } else if (expect_video && media_receiver && !media_receiver.video_frames_seen()) {
                if (callbacks.on_status) {
                    callbacks.on_status(
                        "Video receiver is up but no decoded frames yet. "
                        "Usually RTP video datagrams are dropped on Wi‑Fi/VPN (host now uses mtu=1200), "
                        "or the host capture display has no picture. See gst-video-receiver.log in cache.");
                }
            } else if (callbacks.on_status) {
                callbacks.on_status("Media receivers still running; decoded video frames are flowing.");
            }
        }
        if (now >= next_heartbeat && result.client_id.has_value()) {
            std::uint16_t frames_delta = 0;
            std::uint16_t loss_permille = 0;
            if (expect_video && media_receiver) {
                const auto frames = media_receiver.decoded_frame_count();
                const auto delta = frames >= last_decoded_frames ? frames - last_decoded_frames : 0;
                last_decoded_frames = frames;
                frames_delta = static_cast<std::uint16_t>(std::min<std::uint64_t>(delta, 65535));
                // Only invent loss when the receiver is actually dead. A zero-frame
                // second is reported via frames_decoded_delta for host hysteresis;
                // mapping it to 500‰ made Auto treat every decode hiccup as 50% loss.
                if (!media_receiver.video_running()) {
                    loss_permille = 1000;
                }

                // Video stall while audio keeps free-running → audio gets ahead.
                // When frames return, restart audio only so it meets the live video edge.
                if (media_receiver.video_running() && media_receiver.audio_running() &&
                    media_receiver.has_endpoint()) {
                    if (frames_delta == 0) {
                        if (last_decoded_frames > 0) {
                            ++zero_frame_streak;
                            if (zero_frame_streak >= 3) {
                                audio_realign_after_video_stall = true;
                            }
                        }
                    } else {
                        if (audio_realign_after_video_stall && now >= next_resync_allowed) {
                            if (media_receiver.resync_audio()) {
                                next_resync_allowed = now + std::chrono::seconds(15);
                                last_decoded_frames = media_receiver.decoded_frame_count();
                                client_debug_log_audio(
                                    "restarted after video stall (lip-sync realign)");
                                if (callbacks.on_status) {
                                    callbacks.on_status(
                                        "Video recovered; restarted audio to match (lip-sync).");
                                }
                            }
                        }
                        zero_frame_streak = 0;
                        audio_realign_after_video_stall = false;
                    }
                }
                client_debug_log_video(
                    "heartbeat frames_delta=" + std::to_string(frames_delta) +
                    " decoded=" + std::to_string(last_decoded_frames) +
                    " zero_streak=" + std::to_string(zero_frame_streak) +
                    " video_running=" +
                    std::string(media_receiver.video_running() ? "1" : "0") +
                    " audio_running=" +
                    std::string(media_receiver.audio_running() ? "1" : "0"));
                if (client_debug_log_flags().audio.load(std::memory_order_relaxed) &&
                    !media_receiver.audio_running()) {
                    client_debug_log_audio("receiver not running");
                }
            }
            auto wanted_tier = config.wanted_tier;
            auto wanted_size = config.wanted_size;
            auto wanted_bitrate = config.wanted_bitrate;
            auto max_bitrate_kbps = config.max_bitrate_kbps;
            auto show_framecount = config.show_framecount;
            auto display_layout = config.display_layout;
            if (callbacks.heartbeat_prefs) {
                callbacks.heartbeat_prefs->snapshot(
                    wanted_tier,
                    wanted_size,
                    wanted_bitrate,
                    max_bitrate_kbps,
                    show_framecount,
                    display_layout);
            }
            if (wanted_size == MediaStreamSize::Auto) {
                const int display_h = primary_display_height();
                wanted_size = display_h > 0
                    ? media_stream_size_for_display_height(display_h)
                    : MediaStreamSize::P720;
            }
            joined_session.stream.send_packet(serialize_packet(ViewerHeartbeat{
                *result.client_id,
                heartbeat_sequence++,
                loss_permille,
                frames_delta,
                wanted_tier,
                max_bitrate_kbps,
                show_framecount,
                wanted_size,
                display_layout,
                MediaStreamFeel::LowLatency,
                wanted_bitrate,
            }));
            next_heartbeat = now + std::chrono::seconds(1);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Tell the host this was intentional (Stop / video close). Unexpected TCP drops
    // omit this packet so the host keeps seats for the reconnect window.
    const bool keep_seat = callbacks.keep_seat && callbacks.keep_seat->load();
    if (!result.host_disconnected && result.client_id.has_value() && !keep_seat) {
        const bool host_ended_session =
            result.ended_reason.has_value() &&
            *result.ended_reason != "video window closed";
        if (!host_ended_session) {
            const auto reason = result.ended_reason.value_or("client stopped");
            try {
                joined_session.stream.send_packet(serialize_packet(ClientSessionLeave{
                    *result.client_id,
                    reason,
                }));
            } catch (const std::exception& error) {
                if (callbacks.on_status) {
                    callbacks.on_status(
                        std::string("Failed to send session leave: ") + error.what());
                }
            }
        }
    }

    input_stop.store(true, std::memory_order_relaxed);
    // Stop video before joining input — GUI may be blocked in join() and must not
    // leave an X/appsink pipeline running against a soon-to-be-destroyed window.
    if (media_receiver) {
        media_receiver.disconnect();
    }
    if (input_thread.joinable()) {
        input_thread.join();
    }
    if (callbacks.disc_control) {
        std::lock_guard lock(callbacks.disc_control->mutex);
        callbacks.disc_control->session_active = false;
    }
    if (callbacks.link_control) {
        std::lock_guard lock(callbacks.link_control->mutex);
        callbacks.link_control->session_active = false;
        callbacks.link_control->link_capable = false;
    }

    return result;
}

ClientRunResult ClientApp::run_session(
    const ClientAppConfig& config,
    const std::function<bool()>& should_stop,
    const ClientAppCallbacks& callbacks) const {
    auto draft = begin_session(config, callbacks, should_stop);
    return join_session(std::move(draft), config, should_stop, callbacks);
}

} // namespace archstreamer
