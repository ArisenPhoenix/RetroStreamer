// Links only archstreamer_emulator_ipc, so it also proves that library stands
// alone. The emulators are played by local sockets answering in their format.
#include "host/emulator_ipc/melonds_ctrl_client.hpp"
#include "host/emulator_ipc/retroarch_netcmd.hpp"

#include <algorithm>
#include <atomic>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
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

/** Line-based control socket in /tmp, as the patched melonDS opens. */
class FakeMelonDs {
public:
    explicit FakeMelonDs(const std::string& name) : path_("/tmp/" + name) {
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        path_.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
        if (fd_ < 0 || ::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(fd_, 4) != 0) {
            check(false, "fake melonDS socket opens");
            return;
        }
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeMelonDs() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        ::close(fd_);
        ::unlink(path_.c_str());
    }
    bool received(const std::string& command) {
        std::lock_guard lock(mutex_);
        return std::find(commands_.begin(), commands_.end(), command) != commands_.end();
    }

private:
    std::string answer(const std::string& command) {
        if (command == "PING") {
            return "PONG";
        }
        if (command == "PAUSE on" || command == "PAUSE off") {
            paused_ = command == "PAUSE on";
            return "OK";
        }
        if (command == "PAUSE") {
            return paused_ ? "OK 1" : "OK 0";
        }
        if (command == "SCREENS") {
            return "OK 800 600 1 0 0 256 192 1 -4 192 256 192";
        }
        return command.rfind("TOUCH", 0) == 0 ? "OK" : "ERR unknown command";
    }
    void serve() {
        while (!stop_) {
            if (!readable(fd_)) {
                continue;
            }
            const int client = ::accept(fd_, nullptr, nullptr);
            std::string pending;
            while (client >= 0 && !stop_) {
                if (!readable(client)) {
                    continue;
                }
                char buffer[256];
                const auto n = ::read(client, buffer, sizeof(buffer));
                if (n <= 0) {
                    break;
                }
                pending.append(buffer, static_cast<std::size_t>(n));
                for (auto end = pending.find('\n'); end != std::string::npos;
                     end = pending.find('\n')) {
                    const auto command = pending.substr(0, end);
                    pending.erase(0, end + 1);
                    const auto reply = answer(command) + "\n";
                    {
                        std::lock_guard lock(mutex_);
                        commands_.push_back(command);
                    }
                    (void)::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
                }
            }
            if (client >= 0) {
                ::close(client);
            }
        }
    }

    std::string path_;
    int fd_ = -1;
    bool paused_ = false;
    std::mutex mutex_;
    std::vector<std::string> commands_;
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
        for (int i = 0; i < 100 && !emulator.received("TOUCH 255 191"); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(emulator.received("TOUCH 255 191"), "touch is clamped to the DS screen");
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
