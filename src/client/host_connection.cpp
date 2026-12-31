#include "client/host_connection.hpp"

#include <algorithm>
#include <exception>
#include <future>
#include <stdexcept>
#include <utility>

namespace archstreamer {
namespace {

std::string quoted(const std::string& tunnel) {
    return "\"" + tunnel + "\"";
}

constexpr const char* CheckName = " Check that the name is exactly the one WireGuard shows.";

} // namespace

HostConnection::HostConnection(
    std::unique_ptr<TunnelControl> tunnels,
    std::unique_ptr<TcpCarrier> carrier,
    Hooks hooks,
    Timing timing)
    : tunnels_(std::move(tunnels)),
      carrier_(std::move(carrier)),
      hooks_(std::move(hooks)),
      timing_(timing),
      thread_([this] { worker(); }) {
}

HostConnection::HostConnection(
    std::unique_ptr<TunnelControl> tunnels,
    std::unique_ptr<TcpCarrier> carrier,
    Hooks hooks)
    : HostConnection(std::move(tunnels), std::move(carrier), std::move(hooks), Timing{}) {
}

HostConnection::~HostConnection() {
    cancel();
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

void HostConnection::cancel() {
    cancelled_ = true;
}

void HostConnection::worker() {
    std::unique_lock lock(mutex_);
    while (true) {
        wake_.wait(lock, [this] { return closing_ || work_; });
        if (work_) {
            const auto work = std::exchange(work_, nullptr);
            lock.unlock();
            work();
            lock.lock();
            continue;
        }
        break;
    }
    lock.unlock();
    // The tunnel stays on: turning it off can need admin rights, which nobody expects on
    // closing a window. The next Direct connect turns it off.
    carrier_->stop();
}

void HostConnection::run_on_worker(const std::function<void()>& work) {
    std::lock_guard one_at_a_time(callers_);
    std::promise<void> done;
    {
        std::lock_guard lock(mutex_);
        if (closing_) {
            throw std::runtime_error("The client is closing.");
        }
        work_ = [&] {
            try {
                work();
                done.set_value();
            } catch (...) {
                done.set_exception(std::current_exception());
            }
        };
    }
    wake_.notify_all();
    done.get_future().get();
}

bool HostConnection::wait_until(std::chrono::milliseconds limit, const std::function<bool()>& done) {
    const auto give_up = std::chrono::steady_clock::now() + limit;
    while (true) {
        if (cancelled_) {
            throw std::runtime_error("Cancelled.");
        }
        if (done()) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= give_up) {
            return false;
        }
        std::this_thread::sleep_for(timing_.retry);
    }
}

void HostConnection::set_raised(const std::string& tunnel) {
    if (hooks_.load_raised() != tunnel) {
        hooks_.save_raised(tunnel);
    }
}

void HostConnection::turn_off(const std::string& tunnel) {
    if (!tunnels_->is_on(tunnel)) {
        set_raised({});
        return;
    }
    const auto failed = tunnels_->change({}, {tunnel});
    if (!wait_until(timing_.tunnel_on, [&] { return !failed.empty() || !tunnels_->is_on(tunnel); }) ||
        !failed.empty()) {
        throw std::runtime_error(
            "The tunnel " + quoted(tunnel) + " is still on, and hides the home network. " +
            (failed.empty() ? "Turn it off in WireGuard." : failed));
    }
    set_raised({});
}

void HostConnection::put_back() {
    carrier_->stop();
    std::vector<std::string> off;
    if (const auto raised = hooks_.load_raised(); !raised.empty() && tunnels_->is_on(raised)) {
        off.push_back(raised);
    }
    const std::string own = replaced_;
    if (tunnels_->is_on(own) && off.empty()) {
        return;
    }
    const auto failed = tunnels_->change(own, off);
    if (!failed.empty() || !wait_until(timing_.tunnel_on, [&] { return tunnels_->is_on(own); })) {
        throw std::runtime_error(
            "The tunnel " + quoted(own) + " was turned off and did not come back. " +
            (failed.empty() ? "Turn it on in WireGuard." : failed));
    }
    set_raised({});
}

void HostConnection::turn_on(const ConnectionSettings& settings, const Status& status) {
    const auto& tunnel = settings.tunnel();
    std::vector<std::string> others;
    for (const auto type : ConnectionTypes) {
        const auto& other = settings.tunnel(type);
        // They share one address, so two at a time would take each other's packets.
        if (other != tunnel && is_tunnel_name(other) && tunnels_->is_on(other)) {
            others.push_back(other);
        }
    }
    const bool already_on = tunnels_->is_on(tunnel);
    if (already_on && others.empty()) {
        return;
    }

    if (const auto why = tunnels_->unavailable(); !why.empty()) {
        status(why + " Turn on " + quoted(tunnel) + " yourself. Waiting for it…");
        if (!wait_until(timing_.by_hand, [&] { return tunnels_->is_on(tunnel); })) {
            throw std::runtime_error("The tunnel " + quoted(tunnel) + " was not turned on." + CheckName);
        }
        return;
    }

    if (!already_on) {
        for (const auto& other : tunnels_->in_the_way(tunnel)) {
            if (other != tunnel && std::find(others.begin(), others.end(), other) == others.end()) {
                others.push_back(other);
            }
        }
    }
    const auto raised = hooks_.load_raised();
    for (const auto& other : others) {
        if (other != raised) {
            replaced_ = other;
        }
    }

    status("Turning on " + quoted(tunnel) + " in WireGuard…");
    if (const auto failed = tunnels_->change(tunnel, others); !failed.empty()) {
        throw std::runtime_error("WireGuard did not turn on " + quoted(tunnel) + ". " + failed);
    }
    // An old tunnel can go on answering, so the host's answer is no proof of the new one.
    if (!wait_until(timing_.tunnel_on, [&] { return tunnels_->is_on(tunnel); })) {
        throw std::runtime_error("WireGuard did not turn on " + quoted(tunnel) + "." + CheckName);
    }
    set_raised(tunnel);
}

void HostConnection::get_onto(const HostRoute& route, std::uint16_t port, const Status& status) {
    if (const auto problem = route.problem(); !problem.empty()) {
        throw std::runtime_error(problem);
    }
    if (route.direct()) {
        carrier_->stop();
        if (const auto raised = hooks_.load_raised(); !raised.empty()) {
            turn_off(raised);
        }
        return;
    }

    const auto& settings = route.settings;
    const bool over_tcp = settings.type == ConnectionType::VpnTcp;
    if (over_tcp) {
        carrier_->start(settings.wstunnel_url, settings.wstunnel_secret);
    } else {
        carrier_->stop();
    }
    turn_on(settings, status);

    status(std::string("Waiting for the host over ") + connection_type_label(settings.type) + "…");
    const bool answered = wait_until(timing_.answer, [&] {
        if (over_tcp) {
            if (const auto failure = carrier_->failure(); !failure.empty()) {
                throw std::runtime_error(failure);
            }
        }
        return hooks_.answers(settings.host_address, port);
    });
    if (!answered) {
        throw std::runtime_error(
            "The tunnel is on, but the host did not answer over " +
            std::string(connection_type_label(settings.type)) + ".");
    }
}

void HostConnection::reach(const HostRoute& route, std::uint16_t port, const Status& status) {
    run_on_worker([&] {
        replaced_.clear();
        try {
            get_onto(route, port, status);
        } catch (const std::exception& error) {
            // Nothing came on in its place, so the user would be left without either.
            if (!cancelled_ && !replaced_.empty() && !tunnels_->is_on(route.settings.tunnel())) {
                hooks_.log(std::string(error.what()) + " Turning \"" + replaced_ + "\" back on.");
                put_back();
            }
            throw;
        }
    });
}

std::string HostConnection::switch_problem(const HostRoute& from, const HostRoute& to) {
    if (const auto problem = to.problem(); !problem.empty()) {
        return problem;
    }
    std::string why;
    run_on_worker([&] {
        const bool changes = to.direct() ? !from.direct() && tunnels_->is_on(from.settings.tunnel())
                                         : !tunnels_->is_on(to.settings.tunnel());
        if (changes) {
            why = tunnels_->unavailable();
        }
    });
    return why.empty() ? why : why + " The game was not interrupted.";
}

HostConnection::Switched HostConnection::switch_over(
    const HostRoute& from,
    const HostRoute& to,
    std::uint16_t port,
    const Status& status) {
    Switched result{to, {}};
    run_on_worker([&] {
        replaced_.clear();
        try {
            if (to.direct() && !from.direct()) {
                // The game runs through this tunnel, so leaving it for Direct means turning it
                // off, even when it was turned on by hand.
                set_raised(from.settings.tunnel());
            }
            get_onto(to, port, status);
            if (to.direct() && !wait_until(timing_.answer / 2, [&] {
                    for (const auto& address : to.candidates()) {
                        if (hooks_.answers(address, port)) {
                            return true;
                        }
                    }
                    return false;
                })) {
                throw std::runtime_error(
                    "The host did not answer over Direct, which only works on its own network.");
            }
        } catch (const std::exception& error) {
            if (cancelled_) {
                throw;
            }
            result = {from, error.what()};
            hooks_.log(
                std::string("switch to ") + connection_type_id(to.settings.type) + " failed (" +
                error.what() + "); back to " + connection_type_id(from.settings.type));
            status(
                std::string(connection_type_label(to.settings.type)) + " did not work. Going back to " +
                connection_type_label(from.settings.type) + "…");
            if (from.direct() && !replaced_.empty()) {
                // Direct may have run through a tunnel of the user's own.
                put_back();
                return;
            }
            get_onto(from, port, status);
        }
    });
    return result;
}

} // namespace archstreamer
