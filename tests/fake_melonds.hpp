#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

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
            throw std::runtime_error("fake melonDS socket did not open");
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
    /** Commands arrive on another thread, so give them a moment. */
    bool receives(const std::string& command) {
        for (int i = 0; i < 100 && !received(command); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return received(command);
    }
    bool received(const std::string& command) {
        std::lock_guard lock(mutex_);
        return std::find(commands_.begin(), commands_.end(), command) != commands_.end();
    }

private:
    static bool readable(int fd) {
        pollfd pfd{fd, POLLIN, 0};
        return ::poll(&pfd, 1, 20) > 0;
    }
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
