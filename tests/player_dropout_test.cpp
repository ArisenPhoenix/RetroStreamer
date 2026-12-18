// Losing players while a game starts or runs: the others play on as long as a
// multiplayer game still has two players.
#include "common/serialization.hpp"
#include "host/host_launch_planner.hpp"
#include "host/session/control_monitor.hpp"
#include "host/session/live_session_join.hpp"
#include "host/session/lobby.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include <sys/socket.h>
#include <unistd.h>

using namespace archstreamer;

namespace {

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

class FakeMediaServer final : public MediaServer {
public:
    void start(const MediaPlanConfig&, const std::vector<MediaDestination>&, std::vector<MediaClientStream>&) override {}
    MediaEndpoint add_client(ClientId, const std::string&, std::size_t, bool, bool) override { return {}; }
    void remove_client(ClientId) override {}
    bool reconfigure_shared_video(const VideoEncodeSettings&) override { return true; }
    bool apply_video_branch_layout(
        const VideoEncodeSettings&,
        const std::vector<std::pair<ClientId, VideoEncodeSettings>>&) override {
        return true;
    }
    bool restart_shared_audio() override { return true; }
    std::optional<std::string> begin_video_tier_cutover(ClientId, const VideoEncodeSettings&) override {
        return std::nullopt;
    }
    bool complete_video_tier_cutover(ClientId, std::string_view) override { return true; }
    void abort_video_tier_cutover(ClientId) override {}
    bool video_cutover_in_flight(ClientId) const override { return false; }
    std::optional<std::string> current_video_uri(ClientId) const override { return std::nullopt; }
    void stop() override {}
};

class FakeGamepads final : public VirtualGamepadBus {
public:
    void plug(RetroArchPort) override {}
    void unplug(RetroArchPort) override {}
    void update(RetroArchPort, const ControllerState&) override {}
};

std::pair<TcpStream, TcpStream> connection() {
    int fds[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");
    return {TcpStream(fds[0]), TcpStream(fds[1])};
}

struct Session {
    SessionPlan plan;
    std::map<std::string, TcpStream> remotes;
    FakeMediaServer media;
    FakeGamepads gamepads;
    InputRouter router{gamepads};
    std::optional<SessionControlMonitor> monitor;

    explicit Session(GameSessionMode mode = GameSessionMode::Multiplayer) {
        plan.game.session_mode = mode;
        plan.game.selected_game_id = "game";
    }

    void add(const std::string& name, std::uint8_t players = 1) {
        auto [host_end, client_end] = connection();
        SessionClientConnection client;
        client.info.client_id = static_cast<ClientId>(plan.clients.size() + 1);
        client.info.username = name;
        client.hello.username = name;
        client.hello.requested_players = players;
        client.hello.session_mode = plan.game.session_mode;
        client.hello.wants_video = true;
        client.lifecycle.stream = std::move(host_end);
        plan.clients.push_back(std::move(client));
        remotes[name] = std::move(client_end);
    }

    void lose(const std::string& name) { remotes[name] = TcpStream{}; }

    void leave(const std::string& name) {
        remotes[name].send_packet(serialize_packet(ClientSessionLeave{}));
    }

    /** The messages the host sends between gathering players and starting the emulator. */
    void start() {
        finalize_session_plan_ready(plan);
        send_session_starting_to_clients(plan);
        drop_lost_clients_at_startup(plan);
    }

    std::string start_failure() {
        try {
            start();
        } catch (const std::exception& error) {
            return error.what();
        }
        return {};
    }

    void run(std::chrono::seconds rejoin_window) {
        monitor.emplace(plan, router, media, std::chrono::seconds(60), rejoin_window);
    }

    /** Polls twice: the first notices a loss, the second sees its window is over. */
    std::optional<std::string> poll() {
        if (auto reason = monitor->poll()) {
            return reason;
        }
        return monitor->poll();
    }

    template <typename Packet>
    bool received(const std::string& name) {
        while (remotes[name].readable()) {
            const auto packet = remotes[name].receive_packet();
            if (!packet) {
                return false;
            }
            if (std::holds_alternative<Packet>(deserialize_packet(*packet))) {
                return true;
            }
        }
        return false;
    }
};

constexpr auto kNoWindow = std::chrono::seconds(0);
constexpr auto kLongWindow = std::chrono::seconds(600);

void test_start_continues_with_two_left() {
    Session session;
    session.add("ann");
    session.add("bob");
    session.add("cat");
    session.lose("ann");
    require(session.start_failure().empty(), "two players left: the game starts");
    require(session.received<SessionStarting>("bob") && session.received<SessionStarting>("cat"),
            "both are told it starts");
    require(session.plan.game.save_username == "bob", "saves go to a player who is there");

    MediaPlanConfig media;
    media.video = true;
    require(media_destinations_for_session(media, session.plan).size() == 2, "no video for the lost player");

    session.run(kLongWindow);
    require(!session.poll(), "the session runs");
    const auto& ann = session.plan.clients.front();
    require(ann.lifecycle.connection_state == SessionConnectionState::Disconnected, "ann counts as disconnected");
    require(disconnected_player_for_reconnect(session.plan, ann.hello) == &ann, "ann may still come back");
}

void test_start_stops_with_one_left() {
    Session session;
    session.add("ann");
    session.add("bob");
    session.lose("ann");
    require(session.start_failure() == "not enough players left to start: ann disconnected", "the launch stops");
    require(session.received<ErrorPacket>("bob"), "bob is told why");
}

void test_loss_after_welcome() {
    for (const int players : {2, 3}) {
        Session session;
        session.add("ann");
        session.add("bob");
        if (players == 3) {
            session.add("cat");
        }
        finalize_session_plan_ready(session.plan);
        session.lose("ann");
        bool stopped = false;
        try {
            send_session_starting_to_clients(session.plan);
            drop_lost_clients_at_startup(session.plan);
        } catch (const std::exception&) {
            stopped = true;
        }
        require(stopped == (players == 2), "loss while the emulator is prepared");
    }
}

void test_start_counts_players_not_clients() {
    Session couch;
    couch.add("ann", 2);
    couch.add("bob");
    couch.lose("bob");
    require(couch.start_failure().empty(), "two players on one client are enough");

    Session hosted;
    hosted.plan.host_hello = ClientHello{};
    hosted.plan.host_hello->username = "host";
    hosted.plan.host_hello->requested_players = 1;
    hosted.add("ann");
    hosted.add("bob");
    hosted.lose("bob");
    require(hosted.start_failure().empty(), "the host's own player counts");
}

void test_lost_viewer_stops_nothing() {
    for (const auto mode : {GameSessionMode::SinglePlayer, GameSessionMode::Multiplayer}) {
        Session session(mode);
        session.add("ann", mode == GameSessionMode::Multiplayer ? 2 : 1);
        session.add("viewer", 0);
        session.lose("viewer");
        require(session.start_failure().empty(), "a lost viewer does not stop the launch");
        session.run(kNoWindow);
        require(!session.poll() && session.plan.clients.size() == 1, "and is removed");
    }
}

void test_singleplayer_loss_stops_start() {
    Session session(GameSessionMode::SinglePlayer);
    session.add("ann");
    session.add("viewer", 0);
    session.lose("ann");
    require(!session.start_failure().empty(), "nobody left to play");
}

void test_running_game() {
    Session session;
    session.add("ann");
    session.add("bob");
    session.add("cat");
    session.start();
    session.run(kNoWindow);
    session.lose("ann");
    require(!session.poll(), "two players carry on after the rejoin window");
    require(!session.poll(), "and keep going");

    // Ann may return later, and then counts again.
    auto& ann = session.plan.clients.front();
    require(disconnected_player_for_reconnect(session.plan, ann.hello) == &ann, "the seat is still ann's");
    auto [host_end, client_end] = connection();
    reset_reconnected_session_client(ann, ClientHello(ann.hello), std::move(host_end), session.plan, {});
    session.remotes["ann"] = std::move(client_end);
    session.lose("bob");
    require(!session.poll(), "ann and cat carry on");

    session.lose("cat");
    require(session.poll().has_value(), "one player alone ends the session");
}

void test_leaving_a_running_game() {
    Session session;
    session.add("ann");
    session.add("bob");
    session.add("cat");
    session.start();
    session.run(kLongWindow);
    session.leave("ann");
    require(!session.poll(), "two players carry on when one leaves");
    session.leave("bob");
    require(session.poll().has_value(), "the last one is not kept waiting");
}

void test_waits_for_others_who_may_return() {
    Session session;
    session.add("ann");
    session.add("bob");
    session.add("cat");
    session.start();
    session.run(kLongWindow);
    session.lose("bob");
    require(!session.poll(), "bob has time to rejoin");
    session.leave("ann");
    require(!session.poll(), "ann leaving does not cut that short");
}

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN); // as host_runner does
    // The monitor records who left; keep that out of the real user's event log.
    const auto home = std::filesystem::temp_directory_path() /
        ("archstreamer-player-dropout-test-" + std::to_string(::getpid()));
    std::filesystem::create_directories(home);
    ::setenv("HOME", home.c_str(), 1);
    ::setenv("XDG_RUNTIME_DIR", home.c_str(), 1);
    const std::pair<const char*, void (*)()> tests[] = {
        {"start continues with two left", test_start_continues_with_two_left},
        {"start stops with one left", test_start_stops_with_one_left},
        {"loss after welcome", test_loss_after_welcome},
        {"players, not clients", test_start_counts_players_not_clients},
        {"lost viewer", test_lost_viewer_stops_nothing},
        {"singleplayer", test_singleplayer_loss_stops_start},
        {"running game", test_running_game},
        {"leaving", test_leaving_a_running_game},
        {"others may return", test_waits_for_others_who_may_return},
    };
    int failures = 0;
    for (const auto& [name, test] : tests) {
        try {
            test();
        } catch (const std::exception& error) {
            std::cerr << "FAIL: " << name << ": " << error.what() << '\n';
            ++failures;
        }
    }
    std::error_code ignored;
    std::filesystem::remove_all(home, ignored);
    if (failures == 0) {
        std::cout << "player dropout: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
