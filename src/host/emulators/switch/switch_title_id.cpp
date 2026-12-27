#include "host/emulators/switch/switch_title_id.hpp"

#include <algorithm>
#include <cctype>

namespace archstreamer {

std::string normalize_switch_title_id(std::string_view title_id) {
    std::string out;
    out.reserve(title_id.size());
    for (char ch : title_id) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool looks_like_switch_title_id(std::string_view value) {
    return value.size() == 16 && value.rfind("0100", 0) == 0
        && std::all_of(value.begin(), value.end(), [](unsigned char ch) { return std::isxdigit(ch) != 0; });
}

} // namespace archstreamer
