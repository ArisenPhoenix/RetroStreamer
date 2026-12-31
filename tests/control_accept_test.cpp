// The lobby answers a status request on a fresh control connection without
// creating a session, and keeps listening. Links only archstreamer_lobby.
#include "common/serialization.hpp"
#include "host/lobby/control_accept.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>

using namespace archstreamer;

namespace {

void require(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

AcceptedControlHello accept_one(TcpListener& listener, const std::function<ActiveSessionInfo()>& info) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto accepted = try_accept_control_hello(listener, GameList{}, {}, info)) {
            return std::move(*accepted);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    throw std::runtime_error("no control connection arrived");
}

std::unique_ptr<TcpListener> open_listener(std::uint16_t& port) {
    for (port = 46100; port < 46200; ++port) {
        try {
            return std::make_unique<TcpListener>(port);
        } catch (const std::exception&) {
        }
    }
    throw std::runtime_error("no free test port");
}

} // namespace

template <typename Done>
bool within(std::chrono::milliseconds limit, Done done) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

/** One client that takes nothing of what it is sent, and one that says nothing. */
void nobody_waits_for_a_dead_client() {
    std::uint16_t port = 0;
    auto listener = open_listener(port);
    std::atomic<int> gave_up{0};
    std::atomic<int> joined{0};
    ControlHandshakes handshakes(
        *listener,
        [&](TcpStream stream, const std::function<bool()>& should_stop) {
            const auto first = stream.receive_packet(should_stop);
            if (first && std::holds_alternative<GameListRequest>(deserialize_packet(*first))) {
                try {
                    // More than any socket buffer holds.
                    stream.send_packet(ByteBuffer(64 * 1024 * 1024));
                } catch (const std::exception&) {
                    ++gave_up;
                }
                return AcceptedControlHello{};
            }
            if (first && std::holds_alternative<LobbyPresence>(deserialize_packet(*first))) {
                AcceptedControlHello through;
                through.presence = ControlClientConnection{ClientInfo{}, std::move(stream)};
                return through;
            }
            stream.send_packet(serialize_packet(ActiveSessionInfo{}));
            return AcceptedControlHello{};
        },
        std::chrono::milliseconds(300));
    std::atomic<bool> finished{false};
    std::thread host([&] {
        while (!finished) {
            joined += static_cast<int>(handshakes.poll().size());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    auto silent = TcpStream::connect_to("127.0.0.1", port);
    auto stuck = TcpStream::connect_to("127.0.0.1", port);
    stuck.send_packet(serialize_packet(GameListRequest{}));
    std::string problem;
    try {
        for (int i = 0; i < 3; ++i) {
            auto next = TcpStream::connect_to("127.0.0.1", port);
            next.send_packet(serialize_packet(ActiveSessionInfoRequest{}));
            require(within(std::chrono::milliseconds(250), [&] { return next.readable(); }), "a dead client must not keep others waiting");
        }
        auto player = TcpStream::connect_to("127.0.0.1", port);
        player.send_packet(serialize_packet(LobbyPresence{}));
        require(within(std::chrono::seconds(2), [&] { return joined == 1; }), "one that is through is handed over");
        require(within(std::chrono::seconds(3), [&] { return gave_up == 1; }), "a client that takes nothing is dropped");
    } catch (const std::exception& error) {
        problem = error.what();
    }
    finished = true;
    host.join();
    require(problem.empty(), problem.c_str());
    // Leaving here stops the one that is still waiting for the silent client.
}

void silence_has_a_limit() {
    std::uint16_t port = 0;
    auto listener = open_listener(port);
    auto client = TcpStream::connect_to("127.0.0.1", port);
    auto stream = listener->accept_for(std::chrono::seconds(2));
    require(stream.has_value(), "it connects");
    // Longer than the limit in all, but never silent for that long.
    std::thread talking([&] {
        client.send_packet(serialize_packet(GameListRequest{}));
        for (int i = 0; i < 6; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            client.send_packet(serialize_packet(ArtAssetRequest{"none", "box", {}}));
        }
    });
    const auto began = std::chrono::steady_clock::now();
    (void)talk_to_control_client(
        std::move(*stream), GameList{}, {}, {}, {}, false, [] { return false; }, std::chrono::milliseconds(300));
    const auto took = std::chrono::steady_clock::now() - began;
    talking.join();
    require(took > std::chrono::milliseconds(800), "each message gives it more time");
    require(took < std::chrono::seconds(3), "a silent client is let go");
}

int run_all();

int main() {
    try {
        nobody_waits_for_a_dead_client();
        silence_has_a_limit();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return run_all();
}

int run_all() {
    try {
        std::uint16_t port = 0;
        auto opened = open_listener(port);
        auto& listener = *opened;
        require(
            !try_accept_control_hello(listener, GameList{}, {}).has_value(),
            "an idle listener must not report a connection");

        auto client = TcpStream::connect_to("127.0.0.1", port);
        client.send_packet(serialize_packet(ActiveSessionInfoRequest{}));
        const auto accepted = accept_one(listener, [] {
            ActiveSessionInfo info;
            info.active = true;
            info.active_slots = 2;
            info.max_slots = 4;
            return info;
        });
        require(!accepted.client && !accepted.presence, "a status request must not join anything");

        const auto packet = client.receive_packet();
        require(packet.has_value(), "host closed without answering");
        const auto payload = deserialize_packet(*packet);
        const auto* info = std::get_if<ActiveSessionInfo>(&payload);
        require(info != nullptr, "expected ActiveSessionInfo");
        require(info->active && info->active_slots == 2 && info->max_slots == 4, "wrong session info");

        // Anything else before the catalog request is refused with an error.
        auto wrong = TcpStream::connect_to("127.0.0.1", port);
        wrong.send_packet(serialize_packet(LobbyPresence{}));
        const auto refused = accept_one(listener, {});
        require(!refused.client && !refused.presence, "an out-of-order packet must not join");
        const auto error = wrong.receive_packet();
        require(
            error && std::holds_alternative<ErrorPacket>(deserialize_packet(*error)),
            "expected an error for an out-of-order packet");
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    std::cout << "control accept: ok\n";
    return 0;
}
