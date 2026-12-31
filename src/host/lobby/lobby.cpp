#include "host/lobby/lobby.hpp"

#include "host/user/controls_db_sync.hpp"
#include "host/admin/host_runner_process.hpp"
#include "host/video/capture_launch_environment.hpp"
#include "host/admin/save_active_sessions.hpp"
#include "host/session/lobby.hpp"
#include "host/catalog/user_credentials.hpp"
#include "common/serialization.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace archstreamer {

Lobby::Lobby(Config config)
    : config_(std::move(config)) {
    if (!config_.host_config.control_port.has_value()) {
        throw std::runtime_error("Lobby requires --control-port");
    }
    if (config_.catalog == nullptr) {
        throw std::runtime_error("Lobby requires GameCatalog");
    }
    if (config_.streaming_audio == nullptr) {
        throw std::runtime_error("Lobby requires StreamingAudioSink");
    }
    if (!config_.host_config.input_port.has_value()) {
        config_.host_config.input_port = 45454;
    }
    art_root_ = config_.host_config.game.art_root.empty()
        ? (config_.host_config.game.rom_root.parent_path() / "Art")
        : config_.host_config.game.art_root;

    SessionManager::Config session_cfg;
    session_cfg.host_config = config_.host_config;
    session_cfg.catalog = config_.catalog;
    session_cfg.game_list = config_.game_list;
    session_cfg.hub = &hub_;
    session_cfg.input_demux = &demux_;
    session_cfg.streaming_audio = config_.streaming_audio;
    session_cfg.bridge_device = config_.bridge_device;
    session_cfg.should_stop = config_.should_stop;
    session_cfg.max_slots = max_slots();
    session_manager_ = std::make_unique<SessionManager>(std::move(session_cfg));
}

Lobby::~Lobby() {
    request_stop();
    join();
}

std::uint8_t Lobby::max_slots() const {
    return clamp_max_session_slots(config_.host_config.clients);
}

void Lobby::prepare_runtime() {
    const auto slots = max_slots();
    config_.streaming_audio->prune_unused(static_cast<int>(slots), /*keep_legacy=*/false);
    if (!other_host_runner_alive()) {
        std::error_code ec;
        const auto active_dir = active_save_sessions_directory(config_.host_config.save_root);
        if (std::filesystem::is_directory(active_dir, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(active_dir, ec)) {
                const auto name = entry.path().filename().string();
                if (name.rfind("slot-", 0) == 0 && entry.path().extension() == ".json") {
                    std::filesystem::remove(entry.path(), ec);
                } else if (name.rfind("connected-", 0) == 0) {
                    std::filesystem::remove(entry.path(), ec);
                }
            }
        }
    } else {
        std::cout
            << "Keeping shared .archstreamer_active markers "
               "(another host_runner is already running).\n";
    }

    std::cout
        << "[archstreamer-startup] lobby-ready control-port="
        << *config_.host_config.control_port
        << " input-port=" << *config_.host_config.input_port
        << " max-slots=" << static_cast<int>(slots) << '\n'
        << "Lobby on TCP " << *config_.host_config.control_port
        << " (max slots " << static_cast<int>(slots)
        << ", UDP input " << *config_.host_config.input_port << ").\n"
        << "Buckets: connected / multiplayer / sessions via SessionManager.\n"
        << "Links owned by Lobby (HostSessionHub); sessions tracked by session_id.\n";

    network_receiver_ = std::make_unique<NetworkInputReceiver>(
        *config_.host_config.input_port,
        demux_);
    network_receiver_->start();
    listener_ = std::make_unique<TcpListener>(*config_.host_config.control_port);
}

void Lobby::shutdown_runtime() {
    if (session_manager_ != nullptr) {
        session_manager_->request_stop_all();
        session_manager_->join_all();
    }
    if (network_receiver_ != nullptr) {
        network_receiver_->stop();
        network_receiver_.reset();
    }
    listener_.reset();
    if (config_.streaming_audio != nullptr) {
        config_.streaming_audio->restore_default_sink();
    }
    cleanup_x11_capture_runtime_dir();
}

void Lobby::start() {
    if (started_.exchange(true)) {
        return;
    }
    stop_requested_.store(false);
    prepare_runtime();
    worker_ = std::thread([this] { thread_main(); });
}

void Lobby::request_stop() {
    stop_requested_.store(true);
}

void Lobby::join() {
    if (worker_.joinable()) {
        worker_.join();
    }
    if (started_.exchange(false)) {
        shutdown_runtime();
        std::cout << "Host stopped.\n";
    }
}

void Lobby::enqueue_command(LobbyCommand command) {
    std::lock_guard lock(mutex_);
    pending_commands_.push_back(std::move(command));
}

std::vector<LobbyCommand> Lobby::drain_commands() {
    std::lock_guard lock(mutex_);
    std::vector<LobbyCommand> out;
    out.swap(pending_commands_);
    return out;
}

void Lobby::apply_to_sessions() {
    auto commands = drain_commands();
    if (!commands.empty()) {
        session_manager_->apply_commands(std::move(commands));
    }
    session_manager_->reap_finished();
}

int Lobby::run_until_stop() {
    start();
    while (!(config_.should_stop && config_.should_stop()) && !stop_requested_.load()) {
        apply_to_sessions();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    request_stop();
    join();
    return 0;
}

LobbyStatusSnapshot Lobby::status_snapshot() const {
    LobbyStatusSnapshot snap;
    {
        std::lock_guard lock(mutex_);
        for (const auto& client : connected_) {
            LobbyClientSnapshot row;
            row.info = client.info;
            row.bucket = LobbyClientBucket::Connected;
            snap.connected.push_back(std::move(row));
        }
        for (const auto& client : multiplayer_) {
            LobbyClientSnapshot row;
            row.info = client.info;
            row.bucket = LobbyClientBucket::Multiplayer;
            row.session_id = client.session_id;
            row.reconnect_deadline = client.reconnect_deadline;
            snap.multiplayer.push_back(std::move(row));
        }
    }
    snap.sessions = session_manager_->statuses();
    for (const auto& session : snap.sessions) {
        if (session.mode != GameSessionMode::SinglePlayer) {
            continue;
        }
        LobbyClientSnapshot row;
        row.bucket = LobbyClientBucket::SinglePlayerSession;
        row.session_id = session.session_id;
        row.info.username = session.save_username;
        snap.singleplayer_sessions.push_back(std::move(row));
    }
    if (hub_.link_cable().active()) {
        snap.active_link_count = 1;
    }
    return snap;
}

void Lobby::publish_connected(const ControlClientConnection& client) const {
    publish_connected_client(
        config_.host_config.save_root,
        make_connected_client_presence(client.info, -1, {}, "catalog", false));
}

void Lobby::erase_connected_at(std::size_t index) {
    if (index >= connected_.size()) {
        return;
    }
    clear_connected_client(
        config_.host_config.save_root,
        connected_[index].info.client_id,
        -1);
    connected_.erase(connected_.begin() + static_cast<std::ptrdiff_t>(index));
}

void Lobby::poll_connected_bucket() {
    std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < connected_.size();) {
        auto& client = connected_[i];
        if (auto reason = take_connected_client_disconnect_request(
                config_.host_config.save_root, client.info.client_id, -1);
            reason.has_value()) {
            std::cerr
                << "Lobby connected " << static_cast<int>(client.info.client_id)
                << " (" << client.info.username << ") kicked: " << *reason << '\n';
            try {
                client.stream = TcpStream{};
            } catch (const std::exception&) {
            }
            erase_connected_at(i);
            continue;
        }
        if (!client.stream.open() || client.stream.peer_closed()) {
            std::cout
                << "Lobby connected " << static_cast<int>(client.info.client_id)
                << " (" << client.info.username << ") disconnected.\n";
            erase_connected_at(i);
            continue;
        }
        publish_connected(client);
        try {
            while (client.stream.readable()) {
                // The rest of a packet follows its start, unless the client is gone.
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                const auto packet = client.stream.receive_packet(
                    [until] { return std::chrono::steady_clock::now() > until; });
                if (!packet.has_value()) {
                    erase_connected_at(i);
                    goto next_connected;
                }
                auto payload = deserialize_packet(*packet);
                if (std::holds_alternative<ControlsDbPull>(payload)
                    || std::holds_alternative<ControlsDbPush>(payload)) {
                    auto reply = handle_controls_db_packet(
                        config_.host_config.save_root, client.info.username, payload);
                    if (!reply.empty()) {
                        client.stream.send_packet(reply);
                    }
                }
            }
        } catch (const std::exception&) {
            erase_connected_at(i);
            continue;
        }
        ++i;
    next_connected:
        continue;
    }
}

void Lobby::handle_presence(ControlClientConnection client) {
    std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < connected_.size();) {
        if (connected_[i].info.username == client.info.username) {
            erase_connected_at(i);
            continue;
        }
        ++i;
    }
    client.info.client_id = hub_.allocate_client_id();
    try {
        client.stream.send_packet(serialize_packet(LobbyPresenceAck{client.info.client_id}));
    } catch (const std::exception& error) {
        std::cerr
            << "Failed to ack lobby presence for " << client.info.username
            << ": " << error.what() << '\n';
        return;
    }
    std::cout
        << "Lobby connected " << static_cast<int>(client.info.client_id)
        << " username=" << client.info.username << " (catalog)\n";
    publish_connected(client);
    connected_.push_back(std::move(client));
}

void Lobby::handle_hello(TcpStream stream, ClientHello hello) {
    {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < connected_.size();) {
            if (connected_[i].info.username == hello.username) {
                erase_connected_at(i);
                continue;
            }
            ++i;
        }
    }

    bool handed_off = false;
    bool gathering = false;
    try {
        if (hello.requested_players > 0) {
            if (auto* slot = hub_.slot_for_reconnect(hello, stream.peer_address()); slot != nullptr) {
                LobbyCommand command;
                command.kind = LobbyCommand::Kind::EnqueueJoin;
                command.session_id = slot->session_id();
                command.join = PendingSessionJoin{
                    AuthenticatedSessionRequest{
                        std::move(hello),
                        std::move(stream),
                    },
                    true,
                };
                enqueue_command(std::move(command));
                handed_off = true;
                return;
            }
        }

        if (hello.requested_players == 0) {
            if (auto* slot = hub_.slot_for_late_viewer(hello); slot != nullptr) {
                LobbyCommand command;
                command.kind = LobbyCommand::Kind::EnqueueJoin;
                command.session_id = slot->session_id();
                command.join = PendingSessionJoin{
                    AuthenticatedSessionRequest{
                        std::move(hello),
                        std::move(stream),
                    },
                    false,
                };
                enqueue_command(std::move(command));
                handed_off = true;
                return;
            }
            throw std::runtime_error(
                "no active session matches that game for late viewer join");
        }

        // Not a reconnect, so a live seat under this name belongs to another device.
        if (hub_.username_seated(hello.username, GameId{})) {
            throw std::runtime_error(
                hello.username + " is already playing on another device; "
                "join with a different user");
        }

        if (hello.session_mode == GameSessionMode::Multiplayer) {
            // A game already running for this title takes the player into a free seat.
            if (auto* slot = hub_.slot_for_late_player(hello); slot != nullptr) {
                LobbyCommand command;
                command.kind = LobbyCommand::Kind::EnqueueJoin;
                command.session_id = slot->session_id();
                command.join = PendingSessionJoin{
                    AuthenticatedSessionRequest{
                        std::move(hello),
                        std::move(stream),
                    },
                    false,
                };
                enqueue_command(std::move(command));
                handed_off = true;
                return;
            }
            if (hello.selected_game_id.has_value() &&
                hub_.multiplayer_slot_for_game(*hello.selected_game_id) != nullptr) {
                throw std::runtime_error("this Multiplayer game is full");
            }
            // One shared-emulator Multiplayer game at a time; Singleplayer slots may run beside it.
            if (hub_.has_multiplayer_slot()) {
                throw std::runtime_error(
                    "another Multiplayer game is already running; only one runs at a time");
            }
            if (session_manager_->live_count() >= max_slots()) {
                throw std::runtime_error(
                    "host is at max concurrent sessions (raise Max clients / --clients)");
            }
            gathering = true;
            auto first = make_session_client(hub_.allocate_client_id(), hello, std::move(stream));
            {
                std::lock_guard lock(mutex_);
                MultiplayerClient waiting;
                waiting.info = first.info;
                waiting.hello = first.hello;
                multiplayer_.push_back(std::move(waiting));
            }
            handed_off = true;
            auto plan = gather_session_clients(
                *listener_,
                max_slots(),
                config_.game_list,
                std::chrono::seconds(config_.host_config.session_timeout_seconds),
                std::nullopt,
                [this] {
                    return stop_requested_.load() ||
                        (config_.should_stop && config_.should_stop());
                },
                art_root_,
                std::move(first),
                config_.host_config.save_root,
                config_.host_config.allow_new_users,
                [this](TcpStream diverted_stream, ClientHello diverted_hello) {
                    handle_hello(std::move(diverted_stream), std::move(diverted_hello));
                },
                [this] { return active_session_info(); });
            {
                std::lock_guard lock(mutex_);
                multiplayer_.clear();
            }
            LobbyCommand command;
            command.kind = LobbyCommand::Kind::StartSession;
            command.session_id = SessionManager::make_session_id();
            command.plan = std::move(plan);
            enqueue_command(std::move(command));
            return;
        }

        if (session_manager_->live_count() >= max_slots()) {
            throw std::runtime_error(
                "host is at max concurrent sessions "
                "(raise Max clients / --clients)");
        }

        auto plan = make_singleplayer_session_plan(
            hub_.allocate_client_id(),
            std::move(hello),
            std::move(stream),
            config_.game_list,
            config_.host_config.save_root);
        handed_off = true;
        LobbyCommand command;
        command.kind = LobbyCommand::Kind::StartSession;
        command.session_id = SessionManager::make_session_id();
        command.plan = std::move(plan);
        enqueue_command(std::move(command));
    } catch (const std::exception& error) {
        if (!handed_off) {
            try {
                stream.send_packet(serialize_packet(ErrorPacket{error.what()}));
            } catch (const std::exception&) {
            }
        }
        // A Singleplayer hello diverted from a Multiplayer wait comes through here too;
        // only the call that is gathering owns the waiting list.
        if (gathering) {
            std::lock_guard lock(mutex_);
            multiplayer_.clear();
        }
        std::cerr << "Rejected session start: " << error.what() << '\n';
    }
}

ActiveSessionInfo Lobby::active_session_info() const {
    ActiveSessionInfo info;
    const auto live = session_manager_->live_count();
    info.active = live > 0;
    info.video_enabled = config_.host_config.media.video.enabled;
    info.audio_enabled = config_.host_config.media.audio.enabled;
    info.active_slots = static_cast<std::uint8_t>(live);
    info.max_slots = max_slots();
    if (info.active) {
        for (const auto& session : session_manager_->statuses()) {
            if (session.finished) {
                continue;
            }
            info.selected_game_id = session.game_id;
            info.session_mode = session.mode;
            info.player_count = session.seated_players;
            break;
        }
    }
    return info;
}

void Lobby::accept_waiting(ControlHandshakes& handshakes) {
    for (auto& accepted : handshakes.poll()) {
        try {
            if (accepted.presence.has_value()) {
                handle_presence(std::move(*accepted.presence));
            } else if (accepted.client.has_value()) {
                handle_hello(
                    std::move(accepted.client->stream),
                    std::move(accepted.client->hello));
            }
        } catch (const std::exception& error) {
            std::cerr << "Host lobby error (staying up): " << error.what() << '\n';
        }
    }
}

void Lobby::thread_main() {
    // Its threads end before the listener and the sessions they ask about.
    ControlHandshakes handshakes(
        *listener_,
        [this](TcpStream stream, const std::function<bool()>& should_stop) {
            return talk_to_control_client(
                std::move(stream),
                config_.game_list,
                art_root_,
                [this] { return active_session_info(); },
                config_.host_config.save_root,
                config_.host_config.allow_new_users,
                should_stop);
        });
    while (!stop_requested_.load() &&
           !(config_.should_stop && config_.should_stop())) {
        try {
            poll_connected_bucket();
            accept_waiting(handshakes);
        } catch (const std::exception& error) {
            if (stop_requested_.load() ||
                (config_.should_stop && config_.should_stop())) {
                break;
            }
            std::cerr << "Host lobby error (staying up): " << error.what() << '\n';
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

} // namespace archstreamer
