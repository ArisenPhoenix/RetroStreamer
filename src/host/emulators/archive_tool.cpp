#include "host/emulators/archive_tool.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string_view>
#include <system_error>
#include <thread>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace archstreamer {
namespace {

#if !defined(_WIN32)

/** Start with no input and no output, except to @stdout_fd and @stderr_fd when not -1. */
pid_t start(const std::vector<std::string>& argv, int stdout_fd, int stderr_fd = -1) {
    std::vector<char*> args;
    for (const auto& arg : argv) {
        args.push_back(const_cast<char*>(arg.c_str()));
    }
    args.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (stderr_fd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, stderr_fd, STDERR_FILENO);
    } else {
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (stdout_fd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, stdout_fd, STDOUT_FILENO);
    } else {
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    pid_t pid = -1;
    const int failed = posix_spawn(&pid, args[0], &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    return failed == 0 ? pid : -1;
}

/** Up to @max_bytes of the program's output after the first @skip, stopping it once there is enough. */
std::string read_output(
    const std::vector<std::string>& argv,
    std::size_t max_bytes,
    std::chrono::milliseconds timeout,
    std::uintmax_t skip = 0) {
    int ends[2];
    // Close-on-exec, or a program started by another thread would hold it open.
    if (::pipe2(ends, O_CLOEXEC) != 0) {
        return {};
    }
    const auto pid = start(argv, ends[1]);
    ::close(ends[1]);
    std::string out;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (pid > 0 && out.size() < max_bytes) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        pollfd waiting{ends[0], POLLIN, 0};
        if (left.count() <= 0 || ::poll(&waiting, 1, static_cast<int>(left.count())) <= 0) {
            break;
        }
        char buffer[65536];
        const auto wanted = skip > 0 ? skip : static_cast<std::uintmax_t>(max_bytes - out.size());
        const auto count = ::read(ends[0], buffer, std::min<std::uintmax_t>(sizeof(buffer), wanted));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            break;
        }
        if (skip > 0) {
            skip -= static_cast<std::uintmax_t>(count);
        } else {
            out.append(buffer, static_cast<std::size_t>(count));
        }
    }
    ::close(ends[0]);
    if (pid > 0) {
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
    return out;
}

#endif

} // namespace

bool is_archive_file(const std::filesystem::path& path) {
    auto ext = path.extension().string();
    for (char& ch : ext) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ext == ".7z" || ext == ".zip" || ext == ".rar";
}

std::optional<std::filesystem::path> find_program(const std::vector<std::string>& names) {
#if defined(_WIN32)
    (void)names;
    return std::nullopt;
#else
    const char* path_env = std::getenv("PATH");
    std::string dirs = path_env != nullptr ? path_env : "";
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        dirs += std::string(":") + home + "/.local/bin";
    }
    std::string_view rest(dirs);
    while (!rest.empty()) {
        const auto colon = std::min(rest.find(':'), rest.size());
        const std::filesystem::path dir{std::string(rest.substr(0, colon))};
        rest = rest.substr(std::min(colon + 1, rest.size()));
        if (dir.empty()) {
            continue;
        }
        for (const auto& name : names) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(dir / name, ec)
                && ::access((dir / name).c_str(), X_OK) == 0) {
                return dir / name;
            }
        }
    }
    return std::nullopt;
#endif
}

std::optional<std::filesystem::path> find_7z() {
    return find_program({"7z", "7zz", "7za"});
}

std::vector<ArchiveEntry> list_archive(const std::filesystem::path& archive) {
    std::vector<ArchiveEntry> entries;
#if !defined(_WIN32)
    const auto tool = find_7z();
    if (!tool) {
        return entries;
    }
    auto text = read_output(
        {tool->string(), "l", "-ba", "-slt", "-sccUTF-8", "--", archive.string()},
        16 * 1024 * 1024, std::chrono::seconds(30));
    // Blocks of "Key = value" lines, each starting with Path.
    bool folder = false;
    ArchiveEntry entry;
    const auto finish = [&] {
        if (!entry.path.empty() && !folder) {
            entries.push_back(entry);
        }
        entry = {};
        folder = false;
    };
    std::size_t start_of_line = 0;
    while (start_of_line < text.size()) {
        const auto end = std::min(text.find('\n', start_of_line), text.size());
        const auto line = text.substr(start_of_line, end - start_of_line);
        start_of_line = end + 1;
        if (line.rfind("Path = ", 0) == 0) {
            finish();
            entry.path = line.substr(7);
        } else if (line.rfind("Size = ", 0) == 0) {
            entry.bytes = std::strtoull(line.c_str() + 7, nullptr, 10);
        } else if (line == "Folder = +" || line.rfind("Attributes = D", 0) == 0) {
            folder = true;
        }
    }
    finish();
#else
    (void)archive;
#endif
    return entries;
}

std::string read_archive_file(
    const std::filesystem::path& archive,
    const std::string& entry,
    std::size_t max_bytes,
    std::chrono::milliseconds timeout,
    std::uintmax_t skip) {
#if defined(_WIN32)
    (void)archive, (void)entry, (void)max_bytes, (void)timeout, (void)skip;
    return {};
#else
    const auto tool = find_7z();
    if (!tool) {
        return {};
    }
    // -spd: a name with * or ? in it is that name, not a pattern.
    // -mmt=1: with more threads it unpacks a block per thread before writing any of it,
    // which takes many seconds on a large archive.
    return read_output(
        {tool->string(), "x", "-so", "-mmt=1", "-spd", "-i!" + entry, "--", archive.string()},
        max_bytes, timeout, skip);
#endif
}

int run_program(const std::vector<std::string>& argv, const ProgramPoll& poll) {
    return run_program(argv, poll, {});
}

int run_program(
    const std::vector<std::string>& argv,
    const ProgramPoll& poll,
    const std::function<void(std::string_view)>& on_stderr) {
#if defined(_WIN32)
    (void)argv, (void)poll, (void)on_stderr;
    return -1;
#else
    int ends[2] = {-1, -1};
    if (on_stderr) {
        // Only our end is non-blocking; the program keeps an ordinary stderr.
        if (::pipe2(ends, O_CLOEXEC) != 0) {
            return -1;
        }
        ::fcntl(ends[0], F_SETFL, O_NONBLOCK);
    }
    const auto pid = start(argv, -1, ends[1]);
    if (ends[1] >= 0) {
        ::close(ends[1]);
    }
    struct Closer {
        int fd;
        ~Closer() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } closer{ends[0]};
    if (pid < 0) {
        return -1;
    }
    const auto drain = [&] {
        char buffer[4096];
        for (;;) {
            const auto count = ends[0] < 0 ? 0 : ::read(ends[0], buffer, sizeof(buffer));
            if (count > 0) {
                on_stderr({buffer, static_cast<std::size_t>(count)});
            } else if (count == 0 || errno != EINTR) {
                return;
            }
        }
    };
    int status = 0;
    for (;;) {
        const bool waits = poll || on_stderr;
        const auto done = ::waitpid(pid, &status, waits ? WNOHANG : 0);
        drain();
        if (done == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (done < 0 && errno != EINTR) {
            return -1;
        }
        if (poll && !poll()) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return -1;
        }
        if (waits) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
#endif
}

bool extract_archive(
    const std::filesystem::path& archive,
    const std::vector<std::string>& entries,
    const std::filesystem::path& dest,
    const ProgramPoll& poll) {
    const auto tool = find_7z();
    if (!tool) {
        return false;
    }
    std::vector<std::string> argv{tool->string(), "x", "-y", "-bd", "-spd", "-o" + dest.string()};
    for (const auto& entry : entries) {
        argv.push_back("-i!" + entry);
    }
    argv.push_back("--");
    argv.push_back(archive.string());
    // 1 is a warning, such as an attribute it could not set.
    const int code = run_program(argv, poll);
    return code == 0 || code == 1;
}

} // namespace archstreamer
