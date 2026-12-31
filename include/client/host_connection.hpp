#pragma once

#include "client/connection_settings.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace archstreamer {

/** Turns WireGuard's tunnels on and off, and says which are on. */
class TunnelControl {
public:
    virtual ~TunnelControl() = default;
    /** Why tunnels cannot be switched from here; empty when they can. */
    virtual std::string unavailable() = 0;
    /** What the system says, not what was asked for. */
    virtual bool is_on(const std::string& tunnel) = 0;
    /**
     * Tunnels that are on and have to go off before @p tunnel can come on, whoever turned
     * them on. For names this client was never told.
     */
    virtual std::vector<std::string> in_the_way(const std::string& tunnel) = 0;
    /**
     * Turn @p off off and then @p on on (empty for none), with one question for admin rights
     * at most. Returns why it failed, or empty. Success still has to be checked with is_on.
     */
    virtual std::string change(const std::string& on, const std::vector<std::string>& off) = 0;
};

/** Carries WireGuard's packets inside a TCP connection. */
class TcpCarrier {
public:
    virtual ~TcpCarrier() = default;
    /** Throws when it cannot start. Does nothing when it already runs like this. */
    virtual void start(const std::string& url, const std::string& secret) = 0;
    /** Why it stopped by itself; empty while it runs. */
    virtual std::string failure() = 0;
    virtual void stop() = 0;
};

/**
 * The one place that gets this client onto the chosen connection type. Every caller goes
 * through reach() or switch_over(), then connects to the route's candidates as usual.
 *
 * Direct does nothing here unless an earlier type left a tunnel on.
 */
class HostConnection {
public:
    using Status = std::function<void(const std::string&)>;

    struct Timing {
        std::chrono::milliseconds tunnel_on{15'000};
        std::chrono::milliseconds by_hand{60'000};
        std::chrono::milliseconds answer{20'000};
        std::chrono::milliseconds retry{300};
    };

    struct Hooks {
        std::function<bool(const std::string& host, std::uint16_t port)> answers;
        /** Tunnel this client turned on, kept across restarts so it can be turned off. */
        std::function<std::string()> load_raised;
        std::function<void(const std::string&)> save_raised;
        std::function<void(const std::string&)> log;
    };

    struct Switched {
        HostRoute route;
        /** Why it went back to the old route; empty when it did not. */
        std::string problem;
    };

    HostConnection(
        std::unique_ptr<TunnelControl> tunnels,
        std::unique_ptr<TcpCarrier> carrier,
        Hooks hooks,
        Timing timing);
    HostConnection(
        std::unique_ptr<TunnelControl> tunnels,
        std::unique_ptr<TcpCarrier> carrier,
        Hooks hooks);
    ~HostConnection();

    HostConnection(const HostConnection&) = delete;
    HostConnection& operator=(const HostConnection&) = delete;

    /** Get onto @p route's type. Blocks; throws std::runtime_error with text for the user. */
    void reach(const HostRoute& route, std::uint16_t port, const Status& status);

    /**
     * Why a running game cannot move from @p from to @p to; empty when it can be tried. Ask
     * before interrupting the game.
     */
    std::string switch_problem(const HostRoute& from, const HostRoute& to);

    /**
     * Move from one route to another, or back when the new one does not work. The host keeps
     * the seat for about a minute. Throws only when neither works.
     */
    Switched switch_over(
        const HostRoute& from,
        const HostRoute& to,
        std::uint16_t port,
        const Status& status);

    /** Makes a blocked call give up soon. For closing the window. */
    void cancel();

private:
    void run_on_worker(const std::function<void()>& work);
    void worker();
    void get_onto(const HostRoute& route, std::uint16_t port, const Status& status);
    void turn_on(const ConnectionSettings& settings, const Status& status);
    void turn_off(const std::string& tunnel);
    void put_back();
    bool wait_until(std::chrono::milliseconds limit, const std::function<bool()>& done);
    void set_raised(const std::string& tunnel);

    std::unique_ptr<TunnelControl> tunnels_;
    std::unique_ptr<TcpCarrier> carrier_;
    Hooks hooks_;
    Timing timing_;
    /** The user's own tunnel that the last change turned off; empty when there was none. */
    std::string replaced_;
    std::atomic<bool> cancelled_ = false;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::function<void()> work_;
    bool closing_ = false;
    std::mutex callers_;
    /**
     * Everything runs here. On Linux a child process ends with the thread that started it,
     * so the carrier has to be started by one that lives as long as this object.
     */
    std::thread thread_;
};

} // namespace archstreamer
