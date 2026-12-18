#pragma once

#include "common/protocol.hpp"
#include "host/input/virtual_touchscreen.hpp"
#include "host/session/types.hpp"

#include <chrono>
#include <optional>

namespace archstreamer {

/** Keeps clients told where the touch area is, so stylus input lands on it. */
class TouchAreaTracker {
public:
    /** Ask the touchscreen now and then; tell every client when the area moved. */
    void poll(VirtualTouchscreen& touchscreen, SessionPlan& plan);
    /** Late join / reconnect: send the last known layout, if there is one. */
    void send_current_to(SessionClientConnection& client) const;
    void reset();

private:
    std::optional<DsScreenLayout> last_layout_;
    std::chrono::steady_clock::time_point last_query_{};
};

} // namespace archstreamer
