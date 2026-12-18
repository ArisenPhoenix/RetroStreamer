// Regression: when a GPU had no known PCI ids the host told gamescope to composite
// on a hardcoded RTX 3060, and VirtualGL always used the first EGL device. Every
// render device must come from the one GPU the session resolved to, or be left unset.
#include "host/hardware/gpu_select.hpp"
#include "host/hardware/gpu_selection.hpp"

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

void check_follows(const std::string& request, const GpuDevice& expected) {
    GpuSettings settings;
    settings.encode_gpu = request;
    const auto selection = resolve_session_gpu_selection(settings, PresentTarget{});
    EmulatorLaunchEnvRequest launch;
    apply_session_gpu_to_launch_request(launch, selection);
    check(selection.resolved_gpu.has_value() && selection.resolved_gpu->id == expected.id,
          request + " resolves to " + expected.id);
    check(selection.gamescope_vk_device == expected.pci_ids,
          request + " gamescope device is " + expected.pci_ids);
    check(launch.plug.present.vgl_device == expected.dri_card,
          request + " VirtualGL device is " + expected.dri_card);
    check(selection.nvenc_cuda_device_id == expected.nvidia_index,
          request + " NVENC device matches");
}

} // namespace

int main() {
    const auto devices = list_render_gpus();
    if (!devices.empty()) {
        check_follows("auto", preferred_render_gpu(devices));
    }
    for (const auto& device : devices) {
        std::cout << device.id << " pci_ids=" << device.pci_ids
                  << " dri_card=" << device.dri_card << '\n';
        check_follows(device.id, device);
    }

    GpuSettings missing;
    missing.encode_gpu = "no-such-gpu";
    const auto selection = resolve_session_gpu_selection(missing, PresentTarget{});
    check(!selection.resolved_gpu.has_value(), "unknown GPU resolves to nothing");
    check(selection.gamescope_vk_device.empty(), "unknown GPU names no gamescope device");
    check(selection.nvenc_cuda_device_id < 0, "unknown GPU does not enable NVENC");

    if (failures == 0) {
        std::cout << "gpu selection: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
