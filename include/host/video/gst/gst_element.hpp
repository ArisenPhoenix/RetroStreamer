#pragma once

namespace archstreamer {

/** In-process factory lookup. Cached; does not spawn gst-inspect-1.0. */
bool gst_factory_available(const char* element);
bool gst_factory_has_property(const char* element, const char* property);

} // namespace archstreamer
