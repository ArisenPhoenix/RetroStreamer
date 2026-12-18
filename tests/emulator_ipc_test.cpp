// Links only archstreamer_emulator_ipc, so it also proves that library stands
// alone. The emulators are played by local sockets answering in their format.
#include "host/emulator_ipc/melonds_ctrl_client.hpp"
#include "host/emulator_ipc/retroarch_netcmd.hpp"
#include "fake_melonds.hpp"

#include <atomic>
#include <iostream>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace archstreamer;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

bool readable(int fd) {
    pollfd pfd{fd, POLLIN, 0};
    return ::poll(&pfd, 1, 20) > 0;
}

/** Answers GET_STATUS and flips on PAUSE_TOGGLE, as RetroArch does. */
class FakeRetroArch {
public:
    FakeRetroArch() {
        fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(addr);
        if (fd_ < 0 || ::bind(fd_, reinterpret_cast<sockaddr*>(&addr), size) != 0 ||
            ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &size) != 0) {
            check(false, "fake RetroArch socket opens");
            return;
        }
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeRetroArch() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        ::close(fd_);
    }
    std::uint16_t port() const { return port_; }
    int toggles() const { return toggles_; }

private:
    void serve() {
        while (!stop_) {
            if (!readable(fd_)) {
                continue;
            }
            char buffer[256];
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            const auto n = ::recvfrom(
                fd_, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&from), &size);
            const std::string command(buffer, n > 0 ? static_cast<std::size_t>(n) : 0);
            if (command == "PAUSE_TOGGLE") {
                ++toggles_;
            } else if (command == "GET_STATUS") {
                const std::string reply = std::string("GET_STATUS ") +
                    (toggles_ % 2 == 1 ? "PAUSED" : "PLAYING") + " n64,test,crc32=0";
                (void)::sendto(
                    fd_, reply.data(), reply.size(), 0, reinterpret_cast<sockaddr*>(&from), size);
            }
        }
    }

    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<int> toggles_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

void test_retroarch() {
    std::uint16_t port = 0;
    {
        FakeRetroArch emulator;
        port = emulator.port();
        check(query_retroarch_paused(port) == false, "RetroArch reports playing");
        check(set_retroarch_paused(true, port), "RetroArch accepts pause");
        check(query_retroarch_paused(port) == true, "RetroArch reports paused");
        check(set_retroarch_paused(true, port) && emulator.toggles() == 1,
              "pausing a paused game does not toggle it back");
        check(!send_retroarch_netcmd("", port), "an empty command is refused");
    }
    check(!query_retroarch_paused(port).has_value(), "a closed RetroArch gives no status");
    check(!set_retroarch_paused(false, port), "unknown status never unpauses");
}

void test_melonds() {
    const auto name = "archstreamer-ipc-test-" + std::to_string(::getpid());
    {
        FakeMelonDs emulator(name);
        MelonDsCtrlClient client(name);
        check(client.ping(), "melonDS answers ping");
        check(client.set_paused(true) && client.query_paused() == true, "melonDS pauses");
        check(client.set_paused(false) && client.query_paused() == false, "melonDS resumes");

        DsScreenLayout layout;
        check(client.query_screens(layout) && layout.window_w == 800 && layout.has_bot &&
                  layout.bot_x == -4 && layout.bot_y == 192,
              "melonDS screen layout is parsed");
        check(!client.lan_end() && client.last_error() == "ERR unknown command",
              "a refused melonDS command reports why");

        check(client.touch(999, 999), "melonDS accepts touch");
        check(emulator.receives("TOUCH 255 191"), "touch is clamped to the DS screen");
    }
    MelonDsCtrlClient client(name);
    check(!client.ping(std::chrono::milliseconds(100)), "a closed melonDS fails within its timeout");
}

} // namespace

int main() {
    test_retroarch();
    test_melonds();
    if (failures == 0) {
        std::cout << "emulator ipc: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
