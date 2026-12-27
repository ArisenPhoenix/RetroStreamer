// How a running session changes its shared encode: planning who receives which
// stream, handing a client over to a replacement encode, and losing a client.
#include "common/serialization.hpp"
#include "host/client/stream_adaptation.hpp"
#include "host/session/run_helpers.hpp"
#include "host/session/runtime.hpp"
#include "host/session/session_video_controller.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

using namespace archstreamer;

namespace {

void require(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

constexpr const char* kStagingUri = "rtp://127.0.0.1:5104/replacement-encode";

class FakeMediaServer final : public MediaServer {
public:
    void start(const MediaPlanConfig&, const std::vector<MediaDestination>&, std::vector<MediaClientStream>&) override {}
    MediaEndpoint add_client(ClientId, const std::string&, std::size_t, bool, bool) override { return {}; }
    void remove_client(ClientId) override {}
    bool reconfigure_shared_video(const VideoEncodeSettings&) override {
        ++shared_reconfigures;
        return true;
    }
    bool restart_video_keeping_layout() override {
        ++layout_restarts;
        return true;
    }
    bool apply_video_branch_layout(
        const VideoEncodeSettings&,
        const std::vector<std::pair<ClientId, VideoEncodeSettings>>&) override {
        ++layouts;
        return true;
    }
    bool restart_shared_audio() override { return true; }
    std::optional<std::string> begin_video_tier_cutover(ClientId, const VideoEncodeSettings&) override {
        ++stagings;
        in_flight = true;
        return kStagingUri;
    }
    bool complete_video_tier_cutover(ClientId, std::string_view) override {
        in_flight = false;
        ++completed;
        return true;
    }
    void abort_video_tier_cutover(ClientId) override {
        in_flight = false;
        ++aborted;
    }
    bool video_cutover_in_flight(ClientId) const override { return in_flight; }
    std::optional<std::string> current_video_uri(ClientId) const override { return std::nullopt; }
    void stop() override {}

    bool in_flight = false;
    int completed = 0;
    int aborted = 0;
    int stagings = 0;
    int layouts = 0;
    int shared_reconfigures = 0;
    int layout_restarts = 0;
};

/** One player who has asked for 1080p and been offered the replacement encode. */
struct Handover {
    SessionPlan plan;
    FakeMediaServer media;
    TcpStream remote;
    std::optional<SessionVideoController> video;

    Handover() {
        int fds[2];
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");
        remote = TcpStream(fds[1]);
        SessionClientConnection player;
        player.info.client_id = 1;
        player.info.username = "tester";
        player.hello.requested_players = 1;
        player.lifecycle.stream = TcpStream(fds[0]);
        plan.clients.push_back(std::move(player));
        video.emplace(plan, media, CaptureSize{}, std::chrono::steady_clock::now());

        ViewerHeartbeat heartbeat;
        heartbeat.client_id = 1;
        heartbeat.frames_decoded_delta = 60;
        heartbeat.wanted_tier = MediaQualityTier::High;
        heartbeat.wanted_size = MediaStreamSize::P1080;
        video->record_heartbeat(client(), heartbeat);
        video->adapt_to_heartbeat(client(), heartbeat);

        require(client().video_cutover.pending_video_uri == kStagingUri, "replacement encode is pending");
        const auto packet = remote.receive_packet();
        const auto payload = deserialize_packet(packet.value());
        const auto* pending = std::get_if<MediaVideoPending>(&payload);
        require(pending != nullptr && pending->video_uri == kStagingUri, "client is told about it");
        require(plan.stream.video_size == MediaStreamSize::P720, "nothing changes before the client confirms");
    }

    SessionClientConnection& client() { return plan.clients.front(); }
};

void test_confirmed_handover() {
    Handover test;
    test.video->handle_video_ready(test.client(), MediaVideoReady{kStagingUri});
    require(test.media.completed == 1 && test.media.aborted == 0, "encode is promoted");
    require(test.plan.stream.video_size == MediaStreamSize::P1080, "session is now 1080p");
    require(test.client().media.endpoint->video_uri == kStagingUri, "client keeps the new address");
    require(!test.client().video_cutover.pending_video_uri, "nothing is pending afterwards");
}

void test_refused_handover(const std::string& uri) {
    Handover test;
    test.video->handle_video_ready(test.client(), MediaVideoReady{uri});
    require(test.media.completed == 0 && test.media.aborted == 1, "encode is dropped");
    require(test.plan.stream.video_size == MediaStreamSize::P720, "session keeps its quality");
    require(!test.client().video_cutover.pending_video_uri, "nothing is pending afterwards");
}

/** The client vanishes just before the host sends it the new address. */
void test_client_gone_during_handover() {
    Handover test;
    test.remote = TcpStream{};
    test.video->handle_video_ready(test.client(), MediaVideoReady{kStagingUri});
    require(test.plan.stream.video_size == MediaStreamSize::P1080, "the session carries on");
}

void test_lost_connections() {
    // Closing with unread data resets the connection instead of ending it cleanly.
    Handover reset;
    reset.client().lifecycle.stream.send_packet(serialize_packet(MediaVideoPending{kStagingUri}));
    reset.remote = TcpStream{};
    require(reset.client().lifecycle.stream.readable(), "a reset is noticed");
    require(!receive_session_packet(reset.client()), "a reset reads as disconnected");

    Handover garbled;
    garbled.remote.send_packet(ByteBuffer(64, 0x5a));
    require(!receive_session_packet(garbled.client()), "garbage reads as disconnected");
    require(!garbled.client().lifecycle.stream.open(), "and the connection is closed");

    Handover healthy;
    healthy.remote.send_packet(serialize_packet(MediaVideoReady{kStagingUri}));
    const auto payload = receive_session_packet(healthy.client());
    require(payload && std::holds_alternative<MediaVideoReady>(*payload), "a real packet still arrives");
}

/** Sample streams added between two trunk clients must not lose the second one. */
void test_trunk_members_survive_samples() {
    const auto trunk = video_encode_settings(MediaStreamSize::P1080, MediaQualityTier::High);
    const auto sample = video_encode_settings(MediaStreamSize::P540, MediaQualityTier::Low);
    const std::vector<StreamBranchDecision> decisions{
        {1, StreamBranchAction::TakeTrunk, trunk, 0},
        {2, StreamBranchAction::SampleFromTrunk, sample, 0},
        {3, StreamBranchAction::TakeTrunk, trunk, 0},
    };
    const auto groups = group_stream_branch_decisions(decisions, trunk);
    require(groups.size() == 2, "one trunk and one sample stream");
    require(groups[0].is_trunk && groups[0].member_client_ids == std::vector<ClientId>{1, 3},
            "both trunk clients are listed");
    require(groups[1].member_client_ids == std::vector<ClientId>{2}, "sample client is listed");
}

/** Ann on a desktop and Bob on a phone, both playing. */
struct TwoPlayers {
    SessionPlan plan;
    FakeMediaServer media;
    std::vector<TcpStream> remotes;
    std::optional<SessionVideoController> video;

    TwoPlayers() {
        add(1, "ann");
        add(2, "bob");
        video.emplace(plan, media, CaptureSize{}, std::chrono::steady_clock::now());
    }

    void add(ClientId id, const char* name) {
        int fds[2];
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");
        remotes.emplace_back(fds[1]);
        SessionClientConnection player;
        player.info.client_id = id;
        player.info.username = name;
        player.hello.requested_players = 1;
        player.hello.wants_video = true;
        player.lifecycle.stream = TcpStream(fds[0]);
        plan.clients.push_back(std::move(player));
    }

    SessionClientConnection& client(ClientId id) { return plan.clients.at(id - 1); }

    static ViewerHeartbeat beat(ClientId id, MediaQualityTier tier, MediaStreamSize size, std::uint16_t frames) {
        ViewerHeartbeat heartbeat;
        heartbeat.client_id = id;
        heartbeat.frames_decoded_delta = frames;
        heartbeat.wanted_tier = tier;
        heartbeat.wanted_size = size;
        return heartbeat;
    }
};

/**
 * Ann asks for more while Bob's phone wants less: the result has a sample branch, so
 * a warm-up encode could never be promoted. One rebuild, no staging, and Bob's next
 * heartbeat finds his branch already in place.
 */
void test_split_request_rebuilds_once_without_staging() {
    TwoPlayers test;
    const auto bob_wants = TwoPlayers::beat(2, MediaQualityTier::Low, MediaStreamSize::P540, 60);
    test.video->record_heartbeat(test.client(2), bob_wants);

    const auto ann_wants = TwoPlayers::beat(1, MediaQualityTier::High, MediaStreamSize::P1080, 60);
    test.video->record_heartbeat(test.client(1), ann_wants);
    test.video->adapt_to_heartbeat(test.client(1), ann_wants);
    require(test.media.stagings == 0, "no warm-up encode for a layout that has to be rebuilt");
    require(test.media.layouts == 1, "one rebuild");
    require(!test.client(1).video_cutover.pending_video_uri, "nothing left pending");

    test.video->adapt_to_heartbeat(test.client(2), bob_wants);
    require(test.media.layouts == 1, "bob's branch was already in that rebuild");
}

/** A stalled client gets a fresh encode on the same layout, not everyone on the trunk. */
void test_stall_recovery_keeps_each_branch() {
    TwoPlayers test;
    auto& bob = test.client(2);
    bob.video_health.last_video_reconfigure = std::chrono::steady_clock::now() - std::chrono::seconds(20);
    const auto blank = TwoPlayers::beat(2, MediaQualityTier::Auto, MediaStreamSize::Auto, 0);
    for (int i = 0; i < 30 && test.media.layout_restarts == 0; ++i) {
        test.video->record_heartbeat(bob, blank);
        test.video->adapt_to_heartbeat(bob, blank);
    }
    require(test.media.layout_restarts == 1, "the stall restarts the encode");
    require(test.media.shared_reconfigures == 0, "without forcing everyone onto the trunk");
}

/** A client restarts cannot help must not keep freezing everyone else's screen. */
void test_stall_restarts_give_up_on_a_client_they_do_not_help() {
    TwoPlayers test;
    auto& bob = test.client(2);
    const auto blank = TwoPlayers::beat(2, MediaQualityTier::Auto, MediaStreamSize::Auto, 0);
    const auto stall_round = [&] {
        // Past the post-rebuild grace and the restart interval, as 40 s of play would be.
        const auto now = std::chrono::steady_clock::now();
        bob.video_health.last_video_reconfigure = now - std::chrono::seconds(20);
        bob.video_health.last_video_stall_restart = now - std::chrono::seconds(40);
        for (int i = 0; i < 30; ++i) {
            test.video->record_heartbeat(bob, blank);
            test.video->adapt_to_heartbeat(bob, blank);
        }
    };
    for (int round = 0; round < 4; ++round) {
        stall_round();
    }
    require(test.media.layout_restarts == 2, "two tries, then no more freezes for everyone");

    const auto decoding = TwoPlayers::beat(2, MediaQualityTier::Auto, MediaStreamSize::Auto, 30);
    test.video->record_heartbeat(bob, decoding);
    test.video->adapt_to_heartbeat(bob, decoding);
    stall_round();
    require(test.media.layout_restarts == 3, "once bob decodes again, a new stall may restart it");
}

#ifdef __linux__
/** An emulator that dies `failures` times with `message` before it keeps running. */
void test_relaunch(const std::string& message, int failures, int expected_starts) {
    const auto directory = std::filesystem::temp_directory_path()
        / ("archstreamer-relaunch-test-" + std::to_string(::getpid()));
    std::filesystem::create_directories(directory);
    ::setenv("XDG_CACHE_HOME", (directory / "cache").c_str(), 1); // Its output is not the user's last log.
    const auto script = directory / "emulator";
    const auto starts = directory / "starts";
    std::ofstream(script) << "#!/bin/sh\necho x >> '" << starts.string() << "'\n[ $(wc -l < '"
                          << starts.string() << "') -gt " << failures << " ] && exec sleep 30\necho '"
                          << message << "' >&2\nexit 1\n";
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    RetroArchLaunchConfig config;
    config.standalone = true;
    config.quiet_stdio = true;
    config.core_path = script;
    config.content_path = script;
    auto runtime = make_session_runtime({});
    runtime->bind_launch_config(config);
    runtime->start_emulator();
    bool started = true;
    try {
        start_video_or_relaunch(*runtime, [&] {
            for (int i = 0; i < 25; ++i) {
                if (!runtime->emulator_running()) {
                    throw std::runtime_error("no picture");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    } catch (const std::runtime_error&) {
        started = false;
    }
    runtime->stop_emulator();
    std::ifstream in(starts);
    int count = 0;
    for (std::string line; std::getline(in, line);) {
        ++count;
    }
    std::filesystem::remove_all(directory);
    require(started == (count > failures), "it only counts as started when it keeps running");
    require(count == expected_starts, "only a failed address check is worth another start");
}
#endif

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN); // as host_runner does
    try {
        test_trunk_members_survive_samples();
        test_split_request_rebuilds_once_without_staging();
        test_stall_recovery_keeps_each_branch();
        test_stall_restarts_give_up_on_a_client_they_do_not_help();
        test_confirmed_handover();
        test_client_gone_during_handover();
        test_lost_connections();
        test_refused_handover("");
        test_refused_handover("rtp://127.0.0.1:5104/an-encode-that-was-already-replaced");
#ifdef __linux__
        test_relaunch("Error select: arp.c:202 arp_check: Invalid argument", 2, 3);
        test_relaunch("Error select: arp.c:202 arp_check: Invalid argument", 99, 5);
        test_relaunch("cannot open the game", 99, 1);
#endif
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    std::cout << "session video: ok\n";
    return 0;
}
