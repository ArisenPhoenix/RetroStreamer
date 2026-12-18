#pragma once

#include "common/protocol.hpp"
#include "host/emulator_ipc/melonds_ctrl_client.hpp"
#include "host/session/types.hpp"

#include <chrono>
#include <optional>

namespace archstreamer {

/** Keeps clients told where the DS bottom screen is, so stylus input lands on it. */
class DsScreenTracker {
public:
    /** Ask melonDS for its screens now and then; tell every client when they moved. */
    void poll(MelonDsCtrlClient& ctrl, SessionPlan& plan);
    /** Late join / reconnect: send the last known layout, if there is one. */
    void send_current_to(SessionClientConnection& client) const;
    void reset();

private:
    std::optional<DsScreenLayout> last_layout_;
    std::chrono::steady_clock::time_point last_query_{};
};

} // namespace archstreamer
