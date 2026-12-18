#pragma once

#include "host/admin/host_app_config.hpp"
#include "host/db/cadence_session_tracker.hpp"
#include "host/input/input_router.hpp"
#include "host/input/input_router_demux.hpp"
#include "host/session/touch_area_tracker.hpp"
#include "host/session/types.hpp"
#include "host/video/media_server.hpp"

#include <cstddef>
#include <filesystem>
#include <mutex>
#include <queue>

namespace archstreamer {

/** The running session that queued joins are attached to. */
struct SessionJoinContext {
    int slot = 0;
    SessionPlan& plan;
    const HostAppConfig& config;
    const std::filesystem::path& presence_root;
    std::size_t& media_index;
    MediaServer* media_server = nullptr;
    InputRouter* input_router = nullptr;
    InputRouterDemux* input_demux = nullptr;
    const TouchAreaTracker& touch_area;
    const CadenceSessionTracker& cadence;
};

/** Late viewers and reconnecting players waiting to enter a running session. */
class SessionJoinQueue {
public:
    /** Called by the lobby from another thread. */
    void enqueue(PendingSessionJoin join);
    /** Attach everyone waiting. A join that fails is refused; the session goes on. */
    void drain(const SessionJoinContext& ctx);

private:
    std::mutex mutex_;
    std::queue<PendingSessionJoin> pending_;
};

} // namespace archstreamer
