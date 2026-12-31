// Joining and connecting from the client's side: which controllers are used, that
// they are settled before the host is contacted, that a refused login is reported, and
// that the keyboard can be switched on and off during a session.
#include "client/client_app.hpp"
#include "client/remoted_keyboard_source.hpp"
#include "common/platform/default_platform.hpp"
#include "common/serialization.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <unistd.h>

using namespace archstreamer;

namespace {

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

ControllerDevice pad(const std::string& id, const std::string& path) {
    ControllerDevice device;
    device.id = id;
    device.name = "Pad " + path;
    device.guid = "same-model";
    device.path = path;
    return device;
}

std::string refusal(const std::vector<ControllerDevice>& devices, const ClientAppConfig& config) {
    try {
        (void)choose_controllers(devices, config);
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

void test_choosing_controllers() {
    using Indexes = std::vector<std::size_t>;
    const auto a = pad("0", "/dev/a");
    const auto b = pad("1", "/dev/b");
    ClientAppConfig config;
    config.filter.requested_players = 1;

    require(!refusal({a}, config).empty(), "nothing is taken unless asked to");
    config.auto_select_controller = true;
    require(choose_controllers({a}, config) == Indexes{0}, "the only pad is taken");
    require(!refusal({}, config).empty(), "no pad");
    require(!refusal({a, b}, config).empty(), "two pads: the user has to say which");

    config.selected_controllers = {b};
    require(choose_controllers({a, b}, config) == Indexes{1}, "the selected pad is used");
    require(choose_controllers({b, a}, config) == Indexes{0}, "also when the order changed");
    require(refusal({a}, config).find("no longer connected") != std::string::npos, "the selected pad is gone");

    config.filter.requested_players = 2;
    require(!refusal({a, b}, config).empty(), "two players need two pads");
    config.selected_controllers = {b, a};
    require(choose_controllers({a, b}, config) == Indexes{1, 0}, "in player order");
    config.filter.requested_players = 1;
    require(choose_controllers({a, b}, config) == Indexes{1}, "no more pads than players");

    ClientAppConfig by_index;
    by_index.filter.requested_players = 1;
    by_index.controller_indexes = {1};
    require(choose_controllers({a, b}, by_index) == Indexes{1}, "command line index");
    by_index.controller_indexes = {2};
    require(!refusal({a, b}, by_index).empty(), "index out of range");
}

std::unique_ptr<TcpListener> listen_somewhere(std::uint16_t& port) {
    for (port = 47300; port < 47400; ++port) {
        try {
            return std::make_unique<TcpListener>(port);
        } catch (const std::exception&) {
        }
    }
    throw std::runtime_error("no test port available");
}

/** The host serves one new connection at a time, so nothing slow may follow connecting. */
void test_controllers_come_before_the_connection() {
    ClientAppConfig config;
    const auto listener = listen_somewhere(config.control_port);
    config.filter.requested_players = 1; // and no controller selected
    std::string message;
    try {
        (void)ClientApp{}.begin_session(config);
    } catch (const std::exception& error) {
        message = error.what();
    }
    require(message.find("select 1 controller") != std::string::npos, "the join is refused: " + message);
    require(!listener->accept_for(std::chrono::milliseconds(200)).has_value(), "the host was not bothered");
}

void test_login(bool accepted) {
    ClientAppConfig config;
    const auto listener = listen_somewhere(config.control_port);
    config.username = "ann";
    config.password = "secret";
    std::jthread host([&] {
        auto stream = listener->accept_for(std::chrono::seconds(5));
        if (!stream.has_value() || !stream->receive_packet().has_value()) {
            return;
        }
        GameList games;
        games.catalog_revision = 7;
        games.games.emplace_back().id = "game";
        stream->send_packet(serialize_packet(games));
        (void)stream->receive_packet();
        stream->send_packet(accepted
            ? serialize_packet(LobbyPresenceAck{1})
            : serialize_packet(ErrorPacket{"wrong password"}));
    });
    const auto catalog = ClientApp{}.fetch_catalog(config);
    require(catalog.full_catalog.games.size() == 1, "the games are listed either way");
    require(catalog.login_error == (accepted ? "" : "wrong password"), "login result: " + catalog.login_error);
}

bool within(std::chrono::milliseconds time, const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + time;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

/** Only looks at Esc and F, as a real keyboard on this machine is read as well. */
void test_keyboard_switch() {
    using namespace std::chrono_literals;
    ClientAppConfig config;
    const auto listener = listen_somewhere(config.control_port);
    // Goes with the TCP port, which is ours alone: UDP ports can be bound twice.
    UdpSocket input;
    config.input_port = static_cast<std::uint16_t>(config.control_port + 100);
    input.bind_any(*config.input_port);
    input.set_nonblocking(true);
    config.username = "ann";
    config.role = ClientParticipantRole::Viewer;
    config.filter.requested_players = 0;
    config.wants_video = false;
    config.wants_audio = false;
    config.send_keyboard = false;

    std::atomic<bool> stop{false};
    std::jthread host([&] {
        auto stream = listener->accept_for(5s);
        if (!stream.has_value()) {
            return;
        }
        GameList games;
        games.games.emplace_back().id = "game";
        stream->send_packet(serialize_packet(games));
        (void)stream->receive_packet();
        HostWelcome welcome;
        welcome.client_id = 1;
        stream->send_packet(serialize_packet(welcome));
        stream->send_packet(serialize_packet(SeatAssignment{}));
        stream->send_packet(serialize_packet(SessionReady{"game"}));
        stream->send_packet(serialize_packet(SessionStarting{"game"}));
        while (!stop) {
            std::this_thread::sleep_for(5ms);
        }
    });

    ClientAppCallbacks callbacks;
    callbacks.send_keyboard = std::make_shared<std::atomic<bool>>(false);
    callbacks.emulator_control = std::make_shared<EmulatorControlBridge>();
    std::atomic<bool> started{false};
    callbacks.on_session_starting = [&](const SessionStarting&) { started = true; };
    std::string failure;
    std::jthread client([&] {
        try {
            (void)ClientApp{}.run_session(config, [&] { return stop.load(); }, callbacks);
        } catch (const std::exception& error) {
            failure = error.what();
        }
    });
    struct Stop {
        std::atomic<bool>& stop;
        ~Stop() { stop = true; }
    } stop_first{stop};

    auto& keys = GuiFocusRemotedKeyboardSource::instance();
    int packets = 0;
    std::uint32_t held = 0;
    const auto receive = [&] {
        while (const auto bytes = input.receive()) {
            const auto payload = deserialize_packet(*bytes);
            if (const auto* keyboard = std::get_if<KeyboardInput>(&payload); keyboard != nullptr) {
                ++packets;
                held = keyboard->state.keys;
            }
        }
    };
    const auto fast_forward = [&] {
        std::lock_guard lock(callbacks.emulator_control->mutex);
        return callbacks.emulator_control->want_fast_forward;
    };
    const auto silent = [&] {
        receive();
        packets = 0;
        return !within(150ms, [&] { receive(); return packets > 0; });
    };

    require(within(5s, [&] { return started.load(); }), "the session starts");
    keys.set_key_down(KeyEscape, true);
    require(silent(), "joined with the keyboard off: nothing is sent");

    *callbacks.send_keyboard = true;
    require(within(2s, [&] { receive(); return packets > 0; }), "switched on during the session");
    keys.set_key_down(KeyEscape, true);
    keys.set_key_down(KeyF, true);
    require(within(2s, [&] { receive(); return (held & KeyEscape) != 0; }), "keys are sent");
    require(within(2s, fast_forward), "F starts fast-forward");
    keys.set_key_down(KeyF, false);

    *callbacks.send_keyboard = false;
    require(within(2s, [&] { receive(); return held == 0; }), "switched off: the held key is released");
    require(within(2s, [&] { return !fast_forward(); }), "and fast-forward ends");
    std::this_thread::sleep_for(400ms);
    require(silent(), "then nothing is sent, though the key is still down");
    keys.set_keys(0);

    stop = true;
    client.join();
    require(failure.empty(), "the session ran: " + failure);
}

/** Whether the host is told goodbye when the client is stopped. */
bool says_goodbye(bool keep_seat) {
    using namespace std::chrono_literals;
    ClientAppConfig config;
    const auto listener = listen_somewhere(config.control_port);
    config.input_port = static_cast<std::uint16_t>(config.control_port + 100);
    config.username = "ann";
    config.role = ClientParticipantRole::Viewer;
    config.filter.requested_players = 0;
    config.wants_video = false;
    config.wants_audio = false;
    config.send_keyboard = false;

    std::atomic<bool> goodbye{false};
    std::jthread host([&] {
        auto stream = listener->accept_for(5s);
        if (!stream.has_value()) {
            return;
        }
        GameList games;
        games.games.emplace_back().id = "game";
        stream->send_packet(serialize_packet(games));
        (void)stream->receive_packet();
        HostWelcome welcome;
        welcome.client_id = 1;
        stream->send_packet(serialize_packet(welcome));
        stream->send_packet(serialize_packet(SeatAssignment{}));
        stream->send_packet(serialize_packet(SessionReady{"game"}));
        stream->send_packet(serialize_packet(SessionStarting{"game"}));
        while (const auto bytes = stream->receive_packet()) {
            const auto payload = deserialize_packet(*bytes);
            goodbye = goodbye || std::holds_alternative<ClientSessionLeave>(payload);
        }
    });

    std::atomic<bool> stop{false};
    ClientAppCallbacks callbacks;
    callbacks.keep_seat = std::make_shared<std::atomic<bool>>(false);
    callbacks.on_session_starting = [&](const SessionStarting&) {
        callbacks.keep_seat->store(keep_seat);
        stop = true;
    };
    (void)ClientApp{}.run_session(config, [&] { return stop.load(); }, callbacks);
    host.join();
    return goodbye;
}

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    // The catalog is cached under the home directory.
    const auto home = std::filesystem::temp_directory_path() /
        ("archstreamer-client-connect-test-" + std::to_string(::getpid()));
    std::filesystem::create_directories(home);
    ::setenv("HOME", home.c_str(), 1);
    ::setenv("XDG_CACHE_HOME", (home / "cache").c_str(), 1);
    int result = 0;
    try {
        test_choosing_controllers();
        test_controllers_come_before_the_connection();
        test_login(true);
        test_login(false);
        test_keyboard_switch();
        require(says_goodbye(false), "stopping gives up the seat");
        require(!says_goodbye(true), "unless it is kept for a rejoin");
        std::cout << "client connect: ok\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ignored;
    std::filesystem::remove_all(home, ignored);
    return result;
}
