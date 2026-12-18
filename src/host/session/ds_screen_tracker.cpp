#include "host/session/ds_screen_tracker.hpp"

#include "common/serialization.hpp"

#include <iostream>

namespace archstreamer {
namespace {

void send_ds_screen_layout_to_client(
    SessionClientConnection& client,
    const DsScreenLayout& layout) {
    if (client.lifecycle.connection_state != SessionConnectionState::Connected) {
        return;
    }
    try {
        client.lifecycle.stream.send_packet(serialize_packet(layout));
    } catch (const std::exception& error) {
        std::cerr
            << "Failed to send DsScreenLayout to client "
            << static_cast<int>(client.info.client_id) << ": " << error.what() << '\n';
    }
}

void broadcast_ds_screen_layout(SessionPlan& plan, const DsScreenLayout& layout) {
    for (auto& client : plan.clients) {
        send_ds_screen_layout_to_client(client, layout);
    }
}

} // namespace

void DsScreenTracker::poll(MelonDsCtrlClient& ctrl, SessionPlan& plan) {
    const auto now = std::chrono::steady_clock::now();
    constexpr auto kDsScreenPollInterval = std::chrono::milliseconds(250);
    if (last_query_.time_since_epoch().count() == 0 ||
        now - last_query_ >= kDsScreenPollInterval) {
        last_query_ = now;
        DsScreenLayout layout;
        if (ctrl.query_screens(layout)) {
            if (!last_layout_.has_value() ||
                *last_layout_ != layout) {
                last_layout_ = layout;
                broadcast_ds_screen_layout(plan, layout);
            }
        }
    }
}

void DsScreenTracker::send_current_to(SessionClientConnection& client) const {
    if (last_layout_.has_value()) {
        send_ds_screen_layout_to_client(client, *last_layout_);
    }
}

void DsScreenTracker::reset() {
    last_layout_.reset();
    last_query_ = {};
}

} // namespace archstreamer
