#include "host/lobby/control_accept.hpp"

#include "common/art_transfer.hpp"
#include "common/client_logs.hpp"
#include "common/serialization.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/user_credentials.hpp"
#include "host/session/lobby.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace archstreamer {
namespace {

void send_user_catalog_blocks(
    TcpStream& stream,
    std::string_view username,
    std::uint64_t client_blocks_revision) {
    CatalogUserBlocks blocks;
    try {
        GameMetaStore store;
        if (store.ready()) {
            blocks = store.catalog_user_blocks_for(username, client_blocks_revision);
        }
    } catch (...) {
    }
    stream.send_packet(serialize_packet(blocks));
}

/** For one wait: @p should_stop, or @p limit from now. */
std::function<bool()> for_one_wait(const std::function<bool()>& should_stop, std::chrono::milliseconds limit) {
    if (!should_stop) {
        return {};
    }
    return [&should_stop, until = std::chrono::steady_clock::now() + limit] {
        return should_stop() || std::chrono::steady_clock::now() > until;
    };
}

} // namespace

std::optional<AcceptedControlHello> try_accept_control_hello(
    TcpListener& listener,
    const GameList& game_list,
    const std::filesystem::path& art_root,
    const std::function<ActiveSessionInfo()>& active_info_fn,
    const std::filesystem::path& save_root,
    bool allow_new_users) {
    auto stream = listener.accept_for(std::chrono::milliseconds(0));
    if (!stream.has_value()) {
        return std::nullopt;
    }
    return talk_to_control_client(
        std::move(*stream), game_list, art_root, active_info_fn, save_root, allow_new_users, {});
}

AcceptedControlHello talk_to_control_client(
    TcpStream stream,
    const GameList& game_list,
    const std::filesystem::path& art_root,
    const std::function<ActiveSessionInfo()>& active_info_fn,
    const std::filesystem::path& save_root,
    bool allow_new_users,
    const std::function<bool()>& should_stop,
    std::chrono::milliseconds silence_limit) {
    std::cout << "Accepted control connection.\n";
    try {
        const auto first_payload = receive_control_payload(stream, for_one_wait(should_stop, silence_limit));
        if (std::holds_alternative<ActiveSessionInfoRequest>(first_payload)) {
            ActiveSessionInfo info{};
            if (active_info_fn) {
                info = active_info_fn();
            }
            stream.send_packet(serialize_packet(info));
            return AcceptedControlHello{};
        }
        const auto& resolved_art = art_root;
        if (const auto* art_request = std::get_if<ArtAssetRequest>(&first_payload);
            art_request != nullptr) {
            stream.send_packet(serialize_packet(load_art_asset_response(
                resolved_art,
                art_request->asset_key,
                art_request->role,
                art_request->cached_sha256)));
            return AcceptedControlHello{};
        }
        if (const auto* log_bundle = std::get_if<ClientLogBundle>(&first_payload);
            log_bundle != nullptr) {
            stream.send_packet(serialize_packet(acknowledge_client_log_bundle(*log_bundle)));
            return AcceptedControlHello{};
        }
        if (const auto* password_change = std::get_if<PasswordChange>(&first_payload);
            password_change != nullptr) {
            stream.send_packet(serialize_packet(
                acknowledge_password_change(save_root, *password_change)));
            return AcceptedControlHello{};
        }
        if (std::holds_alternative<ControlsDbPull>(first_payload)
            || std::holds_alternative<ControlsDbPush>(first_payload)) {
            if (std::holds_alternative<ControlsDbPull>(first_payload)) {
                ControlsDbResponse response;
                response.username = std::get<ControlsDbPull>(first_payload).username;
                response.found = false;
                stream.send_packet(serialize_packet(response));
            } else {
                ControlsDbAck ack;
                ack.username = std::get<ControlsDbPush>(first_payload).username;
                ack.ok = false;
                ack.message = "connect with LobbyPresence or join a session first";
                stream.send_packet(serialize_packet(ack));
            }
            return AcceptedControlHello{};
        }
        const auto* game_list_request = std::get_if<GameListRequest>(&first_payload);
        if (game_list_request == nullptr) {
            const auto got = static_cast<int>(std::visit(
                [](const auto& payload) { return packet_type_for(payload); },
                first_payload));
            throw std::runtime_error(
                "expected GameListRequest from control client (got packet type " +
                std::to_string(got) + ")");
        }
        stream.send_packet(serialize_packet(catalog_delta_for_request(game_list, *game_list_request)));

        auto next_payload = std::optional<PacketPayload>{};
        while (true) {
            const auto packet = stream.receive_packet(for_one_wait(should_stop, silence_limit));
            if (!packet.has_value()) {
                return AcceptedControlHello{};
            }
            auto payload = deserialize_packet(*packet);
            if (const auto* art_request = std::get_if<ArtAssetRequest>(&payload);
                art_request != nullptr) {
                stream.send_packet(serialize_packet(load_art_asset_response(
                    resolved_art,
                    art_request->asset_key,
                    art_request->role,
                    art_request->cached_sha256)));
                continue;
            }
            next_payload = std::move(payload);
            break;
        }
        if (!next_payload.has_value()) {
            return AcceptedControlHello{};
        }

        if (const auto* presence = std::get_if<LobbyPresence>(&*next_payload); presence != nullptr) {
            if (!valid_username(presence->username)) {
                throw std::runtime_error("lobby presence supplied an invalid username");
            }
            // Auth without creating a save profile / session — MustChange is still Connected.
            const auto auth = verify_or_create_on_hello(
                save_root,
                presence->username,
                presence->password,
                allow_new_users);
            if (auth != UserAuthResult::Ok && auth != UserAuthResult::MustChange) {
                throw std::runtime_error(user_auth_error(auth));
            }
            // Per-user blocks (hash-matched); shared catalog offerings stay complete.
            send_user_catalog_blocks(
                stream,
                presence->username,
                presence->client_blocks_revision);
            AcceptedControlHello accepted;
            auto info = ClientInfo{};
            info.client_id = UnassignedClientId;
            info.username = presence->username;
            accepted.presence = ControlClientConnection{
                std::move(info),
                std::move(stream),
            };
            return accepted;
        }

        const auto* hello = std::get_if<ClientHello>(&*next_payload);
        if (hello == nullptr) {
            throw std::runtime_error("expected ClientHello or LobbyPresence from control client");
        }
        auto authenticated_hello = *hello;
        if (!valid_username(authenticated_hello.username)) {
            throw std::runtime_error("control client supplied an invalid username");
        }
        authenticate_client_hello(
            stream, save_root, authenticated_hello, allow_new_users, for_one_wait(should_stop, silence_limit));
        if (!valid_player_count(authenticated_hello.requested_players)) {
            throw std::runtime_error("control client requested too many players");
        }
        if (authenticated_hello.controllers.size() > authenticated_hello.requested_players) {
            throw std::runtime_error("control client supplied controller metadata for unrequested players");
        }
        if (!authenticated_hello.selected_game_id.has_value()) {
            throw std::runtime_error("control client did not select a game");
        }
        send_user_catalog_blocks(
            stream,
            authenticated_hello.username,
            authenticated_hello.client_blocks_revision);

        AcceptedControlHello accepted;
        accepted.client = AuthenticatedSessionRequest{
            std::move(authenticated_hello),
            std::move(stream),
        };
        return accepted;
    } catch (const std::exception& error) {
        try {
            stream.send_packet(serialize_packet(ErrorPacket{error.what()}));
        } catch (const std::exception&) {
        }
        // In one piece: several of these can run at once.
        std::cerr << std::string("Rejected control client: ") + error.what() + "\n";
        return AcceptedControlHello{};
    }
}

ControlHandshakes::ControlHandshakes(
    TcpListener& listener,
    Talk talk,
    std::chrono::milliseconds send_timeout)
    : listener_(listener), talk_(std::move(talk)), send_timeout_(send_timeout) {
}

ControlHandshakes::~ControlHandshakes() {
    stop_ = true;
    for (const auto& one : running_) {
        one->thread.join();
    }
}

std::vector<AcceptedControlHello> ControlHandshakes::poll() {
    std::vector<AcceptedControlHello> through;
    for (auto one = running_.begin(); one != running_.end();) {
        if (!(*one)->done) {
            ++one;
            continue;
        }
        (*one)->thread.join();
        if (auto& client = (*one)->result.client; client.has_value()) {
            // A player's connection may pause for longer, such as while changing networks.
            client->stream.set_send_timeout(std::chrono::milliseconds(0));
        }
        if ((*one)->result.client.has_value() || (*one)->result.presence.has_value()) {
            through.push_back(std::move((*one)->result));
        }
        one = running_.erase(one);
    }

    while (running_.size() < MaxRunning) {
        auto stream = listener_.accept_for(std::chrono::milliseconds(0));
        if (!stream.has_value()) {
            break;
        }
        stream->set_send_timeout(send_timeout_);
        auto next = std::make_unique<Running>();
        next->thread = std::thread([this, one = next.get(), stream = std::move(*stream)]() mutable {
            try {
                one->result = talk_(std::move(stream), [this] { return stop_.load(); });
            } catch (const std::exception& error) {
                std::cerr << std::string("Control connection ended: ") + error.what() + "\n";
            }
            one->done = true;
        });
        running_.push_back(std::move(next));
    }
    return through;
}

} // namespace archstreamer
