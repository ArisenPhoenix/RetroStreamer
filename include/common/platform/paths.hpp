#pragma once

#include <string>

namespace archstreamer {

// Portable user-facing paths. Prefer these over getenv("HOME") / XDG_*.
std::string user_home_directory();
std::string user_cache_directory();
std::string archstreamer_cache_directory();
/** XDG_RUNTIME_DIR, else /run/user/<uid>. Empty on Windows. */
std::string user_runtime_directory();
std::string current_username();

} // namespace archstreamer
