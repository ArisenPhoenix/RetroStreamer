#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace archstreamer {

enum class RyujinxStartupLine {
    Other,
    /** Ryujinx began loading the guest (LoadGuestApplication / "Loading content archive"). */
    GuestLoading,
    /** Startup error Ryujinx will not recover from (e.g. no application in the file). */
    Fatal,
};

RyujinxStartupLine classify_ryujinx_startup_line(std::string_view line);

/**
 * Tails the Ryujinx file log written by this launch and reports when Ryujinx
 * never gets to loading the game. Ryujinx can sit on a modal dialog inside a
 * headless gamescope forever; without this the client just sees a frozen frame.
 *
 * Construct before starting the emulator so the new log file can be told apart
 * from earlier runs.
 */
class RyujinxStartupWatchdog {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::seconds kDefaultTimeout{60};

    RyujinxStartupWatchdog(
        std::filesystem::path logs_directory,
        std::chrono::seconds timeout = kDefaultTimeout,
        Clock::time_point started = Clock::now());

    /**
     * Failure message once (stuck past the timeout, or a fatal startup line);
     * nullopt while still starting or after the game began loading.
     */
    std::optional<std::string> poll(Clock::time_point now = Clock::now());

    /** True once the guest started loading or a failure was reported; stop polling. */
    bool settled() const { return guest_loading_ || fired_; }
    bool guest_loading() const { return guest_loading_; }
    const std::filesystem::path& log_file() const { return log_file_; }

private:
    void locate_log_file();
    void read_new_lines();

    std::filesystem::path logs_directory_;
    std::chrono::seconds timeout_;
    Clock::time_point started_;
    Clock::time_point next_scan_{};
    std::set<std::string> preexisting_logs_;
    std::filesystem::path log_file_;
    std::uintmax_t offset_ = 0;
    std::string partial_line_;
    std::string last_line_;
    std::string fatal_line_;
    bool guest_loading_ = false;
    bool fired_ = false;
};

} // namespace archstreamer
