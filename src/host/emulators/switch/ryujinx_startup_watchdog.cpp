#include "host/emulators/switch/ryujinx_startup_watchdog.hpp"

#include <fstream>
#include <utility>

namespace archstreamer {
namespace {

constexpr auto kScanInterval = std::chrono::milliseconds(500);

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

bool is_ryujinx_log_name(const std::filesystem::path& path) {
    const auto name = path.filename().string();
    return name.rfind("Ryujinx", 0) == 0 && path.extension() == ".log";
}

/** "00:00:00.269 |N| Application X: msg" → "Application X: msg" */
std::string strip_log_prefix(std::string_view line) {
    const auto level = line.find("| ");
    if (level != std::string_view::npos && level < 24) {
        line.remove_prefix(level + 2);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.remove_suffix(1);
    }
    return std::string(line);
}

} // namespace

RyujinxStartupLine classify_ryujinx_startup_line(std::string_view line) {
    if (contains(line, "LoadGuestApplication") || contains(line, "Loading content archive")) {
        return RyujinxStartupLine::GuestLoading;
    }
    if (contains(line, "|E|") &&
        (contains(line, "Couldn't find any application") ||
         contains(line, "Couldn't find requested application") ||
         contains(line, "Unhandled exception"))) {
        return RyujinxStartupLine::Fatal;
    }
    return RyujinxStartupLine::Other;
}

RyujinxStartupWatchdog::RyujinxStartupWatchdog(
    std::filesystem::path logs_directory,
    std::chrono::seconds timeout,
    Clock::time_point started)
    : logs_directory_(std::move(logs_directory)),
      timeout_(timeout),
      started_(started) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(logs_directory_, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (is_ryujinx_log_name(it->path())) {
            preexisting_logs_.insert(it->path().filename().string());
        }
    }
}

void RyujinxStartupWatchdog::locate_log_file() {
    std::error_code ec;
    std::filesystem::file_time_type newest{};
    for (std::filesystem::directory_iterator it(logs_directory_, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto& path = it->path();
        if (!is_ryujinx_log_name(path) ||
            preexisting_logs_.count(path.filename().string()) != 0) {
            continue;
        }
        std::error_code time_ec;
        const auto written = std::filesystem::last_write_time(path, time_ec);
        if (!time_ec && (log_file_.empty() || written > newest)) {
            log_file_ = path;
            newest = written;
        }
    }
}

void RyujinxStartupWatchdog::read_new_lines() {
    std::ifstream in(log_file_, std::ios::binary);
    if (!in) {
        return;
    }
    in.seekg(0, std::ios::end);
    const auto size = static_cast<std::uintmax_t>(in.tellg());
    if (size < offset_) {
        offset_ = 0; // truncated / rotated
        partial_line_.clear();
    }
    if (size == offset_) {
        return;
    }
    in.seekg(static_cast<std::streamoff>(offset_));
    std::string chunk(static_cast<std::size_t>(size - offset_), '\0');
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    chunk.resize(static_cast<std::size_t>(in.gcount()));
    offset_ += chunk.size();

    partial_line_ += chunk;
    std::size_t start = 0;
    for (auto end = partial_line_.find('\n', start); end != std::string::npos;
         end = partial_line_.find('\n', start)) {
        const std::string_view line(partial_line_.data() + start, end - start);
        start = end + 1;
        if (line.empty()) {
            continue;
        }
        // Multi-line entries continue with indentation; keep the headline.
        if (line.front() != ' ' && line.front() != '\t') {
            last_line_ = strip_log_prefix(line);
        }
        switch (classify_ryujinx_startup_line(line)) {
        case RyujinxStartupLine::GuestLoading:
            guest_loading_ = true;
            break;
        case RyujinxStartupLine::Fatal:
            if (fatal_line_.empty()) {
                fatal_line_ = strip_log_prefix(line);
            }
            break;
        case RyujinxStartupLine::Other:
            break;
        }
        if (guest_loading_) {
            break;
        }
    }
    partial_line_.erase(0, start);
}

std::optional<std::string> RyujinxStartupWatchdog::poll(Clock::time_point now) {
    if (settled()) {
        return std::nullopt;
    }
    const bool timed_out = now - started_ >= timeout_;
    if (now < next_scan_ && !timed_out) {
        return std::nullopt;
    }
    next_scan_ = now + kScanInterval;

    if (log_file_.empty()) {
        locate_log_file();
    }
    if (!log_file_.empty()) {
        read_new_lines();
    }
    if (guest_loading_) {
        return std::nullopt;
    }
    if (!fatal_line_.empty()) {
        fired_ = true;
        return "Ryujinx could not start the game: " + fatal_line_;
    }
    if (!timed_out) {
        return std::nullopt;
    }
    fired_ = true;
    std::string message =
        "Ryujinx did not start loading the game within " + std::to_string(timeout_.count()) + "s";
    if (log_file_.empty()) {
        message += " (no Ryujinx log written in " + logs_directory_.string() + ")";
    } else if (!last_line_.empty()) {
        message += " (stuck after: " + last_line_ + ")";
    }
    return message;
}

} // namespace archstreamer
