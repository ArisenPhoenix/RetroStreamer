// Regression: a session hosted on the iGPU still rendered on the first NVIDIA card,
// because VirtualGL was left on its default EGL device. The environment an emulator
// is launched with must name the GPU the session selected.
#include "host/gpu/gpu_selection.hpp"
#include "host/hardware/launch_environment.hpp"
#include "host/video/capture_launch_environment.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using namespace archstreamer;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

std::string env_value(const ProcessEnvironment& env, const std::string& key) {
    for (const auto& [name, value] : env.entries) {
        if (name == key) {
            return value;
        }
    }
    return {};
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

} // namespace

int main() {
    test_virtualgl_follows_the_selected_gpu();
    cleanup_x11_capture_runtime_dir();
    if (failures == 0) {
        std::cout << "launch environment: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
