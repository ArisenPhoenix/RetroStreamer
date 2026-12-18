// How a running session changes its shared encode: planning who receives which
// stream, handing a client over to a replacement encode, and losing a client.
#include "common/serialization.hpp"
#include "host/client/stream_adaptation.hpp"
#include "host/session/session_video_controller.hpp"

#include <chrono>
#include <csignal>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <sys/socket.h>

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
    bool reconfigure_shared_video(const VideoEncodeSettings&) override { return true; }
    bool apply_video_branch_layout(
        const VideoEncodeSettings&,
        const std::vector<std::pair<ClientId, VideoEncodeSettings>>&) override {
        return true;
    }
    bool restart_shared_audio() override { return true; }
    std::optional<std::string> begin_video_tier_cutover(ClientId, const VideoEncodeSettings&) override {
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

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN); // as host_runner does
    try {
        test_trunk_members_survive_samples();
        test_confirmed_handover();
        test_client_gone_during_handover();
        test_lost_connections();
        test_refused_handover("");
        test_refused_handover("rtp://127.0.0.1:5104/an-encode-that-was-already-replaced");
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    std::cout << "session video: ok\n";
    return 0;
}
