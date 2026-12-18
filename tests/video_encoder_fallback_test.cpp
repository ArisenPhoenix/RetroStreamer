// Regression: a multiplayer session hosted on the iGPU ("CPU" in the GUI, chosen
// because an LLM had filled the NVIDIA cards) still rendered and encoded on NVIDIA.
// When the players' bitrates diverged the second NVENC session could not allocate,
// GStreamer aborted the worker, and the host ended the session.
//
// Non-NVIDIA sessions must never be given NVENC or VirtualGL's default EGL device,
// and an encoder that dies must be replaced by the next one down to x264.
#include "host/hardware/launch_environment.hpp"
#include "host/hardware/gpu_selection.hpp"
#include "host/video/capture_launch_environment.hpp"
#include "host/video/gst/gst_video_codec.hpp"
#include "host/video/gst/gst_video_pipeline.hpp"
#include "host/video/gstreamer_media_server.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace archstreamer;

namespace {

constexpr const char* kFakeWorkerEnv = "ARCHSTREAMER_TEST_FAKE_WORKER";
constexpr const char* kFakeWorkerLogEnv = "ARCHSTREAMER_TEST_FAKE_WORKER_LOG";

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// Stands in for archstreamer_gst_worker: hardware encoders die, x264 works.
int run_fake_worker(const std::string& mode) {
    GstVideoCommand command;
    while (read_gst_video_command(std::cin, command)) {
        if (command.verb != GstVideoCommandVerb::Start) {
            write_gst_video_event(std::cout, GstVideoEvent{GstVideoEventKind::Stopped, ""});
            std::cout.flush();
            continue;
        }
        std::ofstream(std::getenv(kFakeWorkerLogEnv), std::ios::app)
            << gst_video_encoder_name(command.graph.encoder) << '\n';
        const bool hardware = command.graph.encoder != GstVideoEncoder::X264;
        if (hardware && mode == "die-on-start") {
            _exit(134);
        }
        write_gst_video_event(std::cout, GstVideoEvent{GstVideoEventKind::Ready, "id=fake\n"});
        std::cout.flush();
        if (hardware && mode == "die-later") {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            _exit(134);
        }
    }
    return 0;
}

std::vector<std::string> read_lines(const std::filesystem::path& path) {
    std::vector<std::string> lines;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        lines.push_back(line);
    }
    return lines;
}

std::string env_value(const ProcessEnvironment& env, const std::string& key) {
    for (const auto& [name, value] : env.entries) {
        if (name == key) {
            return value;
        }
    }
    return {};
}

void test_nvenc_needs_an_nvidia_session() {
    using E = GstVideoEncoder;
    check(gst_video_encoder_candidates(-1, true, true) == std::vector<E>{E::Vaapi, E::X264},
          "iGPU session: VA-API then x264, no NVENC");
    check(gst_video_encoder_candidates(-1, true, false) == std::vector<E>{E::X264},
          "no VA-API: straight to x264, no NVENC");
    check(gst_video_encoder_candidates(0, true, true) == std::vector<E>{E::Nvenc, E::X264},
          "NVIDIA session: NVENC then x264");
    check(gst_video_encoder_candidates(0, false, true) == std::vector<E>{E::X264},
          "NVIDIA session without nvcodec: x264");
}

void test_graph_carries_the_encoder() {
    for (const auto encoder :
         {GstVideoEncoder::Nvenc, GstVideoEncoder::Vaapi, GstVideoEncoder::X264}) {
        GstVideoGraph graph;
        graph.source.value = ":99";
        graph.encoder = encoder;
        GstVideoGraph decoded;
        check(gst_video_decode_graph(gst_video_encode_graph(graph), decoded) &&
                  decoded.encoder == encoder,
              std::string("graph round-trips encoder ") + gst_video_encoder_name(encoder));
    }
}

void test_virtualgl_follows_the_selected_gpu() {
    ::unsetenv("VGL_DISPLAY");
    EmulatorLaunchEnvRequest request;
    request.plug.present.backend = VirtualDisplayBackend::VirtualGL;
    request.plug.present.display = ":99";
    SessionGpuSelection selection;
    selection.resolved_gpu = GpuTarget{};
    selection.resolved_gpu->dri_card = "/dev/dri/card3";
    apply_session_gpu_to_launch_request(request, selection);
    check(env_value(build_emulator_launch_environment(request), "VGL_DISPLAY") == "/dev/dri/card3",
          "VirtualGL renders on the selected Mesa GPU");

    selection.resolved_gpu->dri_card.clear();
    apply_session_gpu_to_launch_request(request, selection);
    check(env_value(build_emulator_launch_environment(request), "VGL_DISPLAY") == "egl",
          "unknown render node leaves VirtualGL's own default");
}

struct FakeWorkerSession {
    FakeWorkerSession(const char* mode, const std::filesystem::path& log) {
        std::filesystem::remove(log);
        ::setenv(kFakeWorkerEnv, mode, 1);
        ::setenv(kFakeWorkerLogEnv, log.c_str(), 1);
    }
    ~FakeWorkerSession() {
        ::unsetenv(kFakeWorkerEnv);
    }
};

void test_fallback(const std::filesystem::path& log) {
    const auto preferred = gst_video_encoder_candidates(-1).front();
    if (preferred == GstVideoEncoder::X264 || !gst_video_element_available("multiudpsink")) {
        std::cout << "skip: fallback test needs vah264enc and multiudpsink plugins\n";
        return;
    }
    const std::vector<MediaStreamRequest> clients{
        {1, "127.0.0.1", 45905},
        {2, "127.0.0.1", 45906},
    };
    auto trunk = video_encode_settings(MediaStreamSize::P720, MediaQualityTier::Medium);
    auto high = trunk;
    high.bitrate_kbps = 25000;

    {
        FakeWorkerSession worker("die-on-start", log);
        GStreamerVideoFanout fanout;
        fanout.start(":99", clients, trunk);
        check(read_lines(log) == std::vector<std::string>{"vaapi", "x264"},
              "failed encoder falls back to x264 instead of ending the session");
        // The step that killed the real session: two bitrates, two encoders.
        check(fanout.apply_branch_layout(high, {{1, high}, {2, trunk}}),
              "diverging bitrates survive");
        check(read_lines(log) == std::vector<std::string>{"vaapi", "x264", "x264"},
              "fallback sticks for the session");
    }
    {
        FakeWorkerSession worker("die-later", log);
        GStreamerVideoFanout fanout;
        fanout.start(":99", clients, trunk);
        check(!fanout.recover_dead_pipeline(), "healthy pipeline is left alone");
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        check(fanout.recover_dead_pipeline(), "encoder that died mid-session is restarted");
        check(read_lines(log) == std::vector<std::string>{"vaapi", "x264"},
              "mid-session restart uses the fallback encoder");
        check(!fanout.recover_dead_pipeline(), "recovered pipeline is left alone");
    }
}

} // namespace

int main() {
    if (const char* mode = std::getenv(kFakeWorkerEnv); mode != nullptr) {
        return run_fake_worker(mode);
    }
    // As host_runner does: stopping a worker that just died writes to a closed pipe.
    std::signal(SIGPIPE, SIG_IGN);
    ::unsetenv("ARCHSTREAMER_VIDEO_PIPELINE");
    ::setenv("ARCHSTREAMER_GST_WORKER", std::filesystem::read_symlink("/proc/self/exe").c_str(), 1);
    const auto log = std::filesystem::temp_directory_path() /
        ("archstreamer-encoder-fallback-" + std::to_string(getpid()) + ".log");

    test_nvenc_needs_an_nvidia_session();
    test_graph_carries_the_encoder();
    test_virtualgl_follows_the_selected_gpu();
    cleanup_x11_capture_runtime_dir();
    test_fallback(log);

    std::filesystem::remove(log);
    if (failures == 0) {
        std::cout << "video encoder fallback: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
