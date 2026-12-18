// The lobby answers a status request on a fresh control connection without
// creating a session, and keeps listening. Links only archstreamer_lobby.
#include "common/serialization.hpp"
#include "host/lobby/control_accept.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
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

int main() {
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
