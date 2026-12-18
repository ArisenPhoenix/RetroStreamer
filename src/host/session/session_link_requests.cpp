#include "host/session/session_link_requests.hpp"

#include "common/serialization.hpp"
#include "host/emulator_ipc/retroarch_netcmd.hpp"
#include "host/session/active_session_slot.hpp"
#include "host/session/host_session_hub.hpp"

#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace archstreamer {

void handle_session_link_request(
    SessionPlan& plan,
    HostSessionHub* hub,
    const SessionClientConnection& client,
    const LinkRequest& request) {
    std::vector<LinkOutbound> outbound;
    if (hub != nullptr) {
        // Need ActiveSessionSlot& — hub looks up from client id.
        if (auto* slot = hub->slot_for_client(client.info.client_id);
            slot != nullptr) {
            outbound = hub->handle_link(
                *slot,
                client.info.client_id,
                client.info.username,
                request);
        } else {
            LinkResponse err;
            err.status = LinkStatus::Error;
            err.message = "Link: session slot not registered";
            outbound.push_back({client.info.client_id, std::move(err)});
        }
    } else {
        outbound = plan.link.coordinator.handle(
            plan,
            client.info.client_id,
            client.info.username,
            request);

        bool started_cable = false;
        for (auto& item : outbound) {
            if (!started_cable && item.response.status == LinkStatus::Matched) {
                started_cable = true;
                std::string peer_user = item.response.peer_username;
                ClientId peer_id = 0;
                for (const auto& other : outbound) {
                    if (other.client_id != item.client_id) {
                        peer_id = other.client_id;
                        break;
                    }
                }
                if (peer_id == 0) {
                    for (const auto& candidate : plan.clients) {
                        if (candidate.info.client_id != client.info.client_id &&
                            candidate.lifecycle.connection_state == SessionConnectionState::Connected &&
                            candidate.info.username == peer_user) {
                            peer_id = candidate.info.client_id;
                            break;
                        }
                    }
                }
                const auto start = plan.link.cable.begin(
                    plan.game.system_key,
                    peer_id,
                    client.info.client_id,
                    peer_user,
                    client.info.username,
                    assigned_player_count(plan.seats),
                    false);
                for (auto& update : outbound) {
                    update.response.message = start.message;
                    if (!start.ok) {
                        update.response.ok = false;
                        update.response.status = LinkStatus::Error;
                    }
                }
                if (start.ok) {
                    std::cout << "Link cable: " << start.message << '\n';
                    if (start.needs_runtime_promotion) {
                        plan.link.pending_promotion = true;
                        plan.link.pending_host_client_id = start.logical_host_client_id;
                        plan.link.pending_client_client_id = start.logical_client_client_id;
                        plan.link.pending_host_username = start.logical_host_username;
                        plan.link.pending_client_username = start.logical_client_username;
                    }
#if defined(ARCHSTREAMER_DEBUG_GB_LINK)
                    send_retroarch_netcmd(
                        std::string("SHOW_MSG ") + "Link cable: dual GB ready",
                        plan.control.retroarch_netcmd_port);
#endif
                } else {
                    std::cerr << "Link cable: " << start.message << '\n';
                }
            }
        }
    }

    for (const auto& item : outbound) {
        SessionClientConnection* target = nullptr;
        if (hub != nullptr) {
            if (auto* slot = hub->slot_for_client(item.client_id); slot != nullptr) {
                for (auto& candidate : slot->plan().clients) {
                    if (candidate.info.client_id == item.client_id &&
                        candidate.lifecycle.connection_state == SessionConnectionState::Connected) {
                        target = &candidate;
                        break;
                    }
                }
            }
        } else {
            for (auto& candidate : plan.clients) {
                if (candidate.info.client_id == item.client_id &&
                    candidate.lifecycle.connection_state == SessionConnectionState::Connected) {
                    target = &candidate;
                    break;
                }
            }
        }
        if (target == nullptr) {
            continue;
        }
        try {
            target->lifecycle.stream.send_packet(serialize_packet(item.response));
        } catch (const std::exception& error) {
            std::cerr << "Failed to send LinkResponse: " << error.what() << '\n';
        }
        if (item.response.ok) {
            std::cout
                << "Link: client " << static_cast<int>(item.client_id)
                << " " << item.response.message << '\n';
        } else {
            std::cerr
                << "Link failed (client " << static_cast<int>(item.client_id)
                << "): " << item.response.message << '\n';
        }
    }
}

} // namespace archstreamer
