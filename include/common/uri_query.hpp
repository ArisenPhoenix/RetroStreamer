#pragma once

#include <map>
#include <string>
#include <string_view>

namespace archstreamer {

std::string url_decode(std::string_view value);

/** The key=value pairs after a URI's '?', decoded. */
std::map<std::string, std::string> parse_uri_query(std::string_view query);

} // namespace archstreamer
