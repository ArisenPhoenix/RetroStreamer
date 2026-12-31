#pragma once

#include "common/protocol.hpp"
#include "host/session/types.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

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

/**
 * Runs each new control connection on a thread of its own, up to the ClientHello or
 * LobbyPresence. A client fetching art, choosing a password or gone silent then keeps
 * nobody else waiting. Use from one thread; the host's state is only touched by it.
 */
class ControlHandshakes {
public:
    /** How long a client may take nothing of what it is sent. */
    static constexpr std::chrono::milliseconds SendTimeout{15'000};
    /** Does the talking. Has to give up when its second argument says so. */
    using Talk = std::function<AcceptedControlHello(TcpStream, const std::function<bool()>& should_stop)>;

    ControlHandshakes(
        TcpListener& listener,
        Talk talk,
        std::chrono::milliseconds send_timeout = SendTimeout);
    ~ControlHandshakes();
    ControlHandshakes(const ControlHandshakes&) = delete;
    ControlHandshakes& operator=(const ControlHandshakes&) = delete;

    /** Takes in who is waiting, and returns those that are through. Does not block. */
    std::vector<AcceptedControlHello> poll();

private:
    struct Running {
        std::thread thread;
        std::atomic<bool> done{false};
        AcceptedControlHello result;
    };
    /** The rest wait to be accepted. */
    static constexpr std::size_t MaxRunning = 32;

    TcpListener& listener_;
    Talk talk_;
    std::chrono::milliseconds send_timeout_;
    std::atomic<bool> stop_{false};
    std::vector<std::unique_ptr<Running>> running_;
};

/** How long a client may stay silent, which includes a person choosing a password. */
inline constexpr std::chrono::milliseconds ControlSilenceLimit{300'000};

/**
 * The host's side of one new control connection. Refusals are told to the client.
 * Without @p should_stop it waits for the client for as long as it takes.
 */
AcceptedControlHello talk_to_control_client(
    TcpStream stream,
    const GameList& game_list,
    const std::filesystem::path& art_root,
    const std::function<ActiveSessionInfo()>& active_info_fn,
    const std::filesystem::path& save_root,
    bool allow_new_users,
    const std::function<bool()>& should_stop,
    std::chrono::milliseconds silence_limit = ControlSilenceLimit);

} // namespace archstreamer
