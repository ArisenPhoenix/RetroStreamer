#pragma once

#include "host/emulators/switch/default_switch_paths.hpp"

#if defined(_WIN32)
#include "host/emulators/switch/windows_ryujinx_runtime.hpp"
#include "host/emulators/switch/windows_yuzu_runtime.hpp"
#else
#include "host/emulators/switch/posix_ryujinx_runtime.hpp"
#include "host/emulators/switch/posix_yuzu_runtime.hpp"
#endif

namespace archstreamer {

#if defined(_WIN32)
using YuzuRuntime = WindowsYuzuRuntime;
using RyujinxRuntime = WindowsRyujinxRuntime;
#else
using YuzuRuntime = PosixYuzuRuntime;
using RyujinxRuntime = PosixRyujinxRuntime;
#endif

} // namespace archstreamer
