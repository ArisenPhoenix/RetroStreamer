#pragma once

#include "common/protocol.hpp"
#include "host/session/types.hpp"

#include <filesystem>
#include <functional>
#include <optional>

namespace archstreamer {

/**
 * Accept one control connection (non-blocking). Handles ActiveSessionInfo / art / catalog.
 * On ClientHello, returns the hello + stream for the caller to route (new SP / multi / late join).
 * On LobbyPresence, returns presence credentials + stream for the catalog Connected hold.
 */
struct AcceptedControlHello {
    std::optional<AuthenticatedSessionRequest> client;
    std::optional<ControlClientConnection> presence;
};

std::optional<AcceptedControlHello> try_accept_control_hello(
    TcpListener& listener,
    const GameList& game_list,
    const std::filesystem::path& art_root,
    const std::function<ActiveSessionInfo()>& active_info_fn = {},
    const std::filesystem::path& save_root = {},
    bool allow_new_users = false);

} // namespace archstreamer
