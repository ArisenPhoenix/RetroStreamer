#include "host/video/x_display_number.hpp"

namespace archstreamer {

// Windows capture duplicates the desktop; there is no X display to share.
bool x_display_number_free(int) {
    return true;
}

} // namespace archstreamer
