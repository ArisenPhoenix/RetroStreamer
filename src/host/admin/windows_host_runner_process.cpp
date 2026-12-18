#include "host/admin/host_runner_process.hpp"

namespace archstreamer {

bool other_host_runner_alive() {
    return false;
}

// Reclaiming a leftover host_runner needs the /proc scan the Linux twin does.
// Reporting none keeps the GUI's Start Host path unchanged here.
std::vector<HostRunnerProcess> list_host_runner_processes(int) {
    return {};
}

bool host_runner_alive(int) {
    return false;
}

void request_host_runner_stop(int) {}

void kill_host_runner(int) {}

} // namespace archstreamer
