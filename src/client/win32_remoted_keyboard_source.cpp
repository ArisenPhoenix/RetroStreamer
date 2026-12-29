#include "client/remoted_keyboard_sources.hpp"

#include "common/keyboard_state.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <iterator>
#include <string>

namespace archstreamer {
namespace {

bool win_down(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

/** The video plays in the window of a gst-launch process of its own. */
bool is_video_process(DWORD pid) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) {
        return false;
    }
    wchar_t path[1024] = {};
    DWORD length = static_cast<DWORD>(std::size(path));
    const bool found = QueryFullProcessImageNameW(process, 0, path, &length) != 0;
    CloseHandle(process);
    if (!found) {
        return false;
    }
    const std::wstring image(path, length);
    const auto slash = image.find_last_of(L"\\/");
    const auto name = slash == std::wstring::npos ? image : image.substr(slash + 1);
    return _wcsicmp(name.c_str(), L"gst-launch-1.0.exe") == 0;
}

class Win32RemotedKeyboardSource final : public RemotedKeyboardSource {
public:
    std::string_view name() const override {
        return "win32";
    }

    bool available() const override {
        return true;
    }

    std::uint32_t poll_keys() override {
        // GetAsyncKeyState sees every key on the PC, also what is typed into other programs.
        if (!our_window_in_front()) {
            return 0;
        }
        std::uint32_t keys = 0;
        if (win_down(VK_SPACE)) {
            keys |= KeySpace;
        }
        if (win_down(VK_UP)) {
            keys |= KeyUp;
        }
        if (win_down(VK_DOWN)) {
            keys |= KeyDown;
        }
        if (win_down(VK_LEFT)) {
            keys |= KeyLeft;
        }
        if (win_down(VK_RIGHT)) {
            keys |= KeyRight;
        }
        if (win_down(VK_RETURN)) {
            keys |= KeyEnter;
        }
        if (win_down(VK_ESCAPE)) {
            keys |= KeyEscape;
        }
        if (win_down(VK_TAB)) {
            keys |= KeyTab;
        }
        if (win_down(VK_BACK)) {
            keys |= KeyBackspace;
        }
        if (win_down(VK_F1)) {
            keys |= KeyF1;
        }
        if (win_down(VK_F8)) {
            keys |= KeyF8;
        }
        if (win_down('P')) {
            keys |= KeyP;
        }
        if (win_down('F')) {
            keys |= KeyF;
        }
        if (win_down(VK_SHIFT)) {
            keys |= KeyShift;
        }
        return keys;
    }

    std::string status_detail() const override {
        return "win32=yes";
    }

private:
    bool our_window_in_front() {
        // The console client has no window of its own to compare with.
        if (GetConsoleWindow() != nullptr) {
            return true;
        }
        DWORD pid = 0;
        if (const HWND window = GetForegroundWindow(); window != nullptr) {
            GetWindowThreadProcessId(window, &pid);
        }
        if (pid != front_pid_) {
            front_pid_ = pid;
            front_is_ours_ = pid != 0 && (pid == GetCurrentProcessId() || is_video_process(pid));
        }
        return front_is_ours_;
    }

    DWORD front_pid_ = 0;
    bool front_is_ours_ = false;
};

} // namespace

std::shared_ptr<RemotedKeyboardSource> make_win32_remoted_keyboard_source() {
    return std::make_shared<Win32RemotedKeyboardSource>();
}

} // namespace archstreamer
