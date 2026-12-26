#pragma once

#include "host/catalog/game_catalog_scanner.hpp"

#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

/** Small helpers shared by game_import.cpp and game_recognition.cpp. */
namespace archstreamer::import_util {

inline bool path_exists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

inline bool is_file(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

inline std::uintmax_t size_of(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    return ec ? 0 : size;
}

inline std::string trimmed(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    return std::string(value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1));
}

inline std::string upper(std::string value) {
    for (char& ch : value) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return value;
}

inline std::string file_name(const std::filesystem::path& path) {
    return path.filename().string();
}

inline std::string lower_name(const std::filesystem::path& path) {
    return lower_string(file_name(path));
}

} // namespace archstreamer::import_util
