#pragma once

namespace archstreamer {

/** True when no X server owns this display number (always true on Windows). */
bool x_display_number_free(int display_number);

} // namespace archstreamer
