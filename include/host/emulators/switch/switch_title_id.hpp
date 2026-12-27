#pragma once

#include <string>
#include <string_view>

namespace archstreamer {

/** Lowercase hex title id (accepts 0100… in any case). */
std::string normalize_switch_title_id(std::string_view title_id);

/** True when value looks like a 16-hex Switch application title id (0100…). */
bool looks_like_switch_title_id(std::string_view value);

} // namespace archstreamer
