#include "host/session/session_join_queue.hpp"

#include "common/serialization.hpp"
#include "host/admin/cadence_session_events.hpp"
#include "host/session/live_session_join.hpp"
#include "host/session/lobby.hpp"
#include "host/session/run_helpers.hpp"
#include "host/session/slot_launch.hpp"

#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace archstreamer {
namespace {

SessionClientConnection* attach_pending_join(
    const SessionJoinContext& ctx,
    ClientId client_id,
    std::uint64_t udp_session_token,
    const MediaEndpoint& endpoint,
    SessionClientConnection* reconnecting_client,
    PendingSessionJoin& pending,
    SessionPlan& plan) {
    if (reconnecting_client != nullptr) {
        reset_reconnected_session_client(
            *reconnecting_client,
            pending.request.hello,
            std::move(pending.request.stream),
            plan,
            endpoint);
        std::cout
            << "session slot " << ctx.slot << ": player "
            << static_cast<int>(client_id)
            << " reconnected username=" << pending.request.hello.username
            << " (replaced prior control socket).\n";
        record_client_joined(
            ctx.slot,
            pending.request.hello.username,
            plan.game.selected_game_id,
            "reconnect",
            ctx.cadence.session_id());
        publish_slot_client_presence(
            ctx.presence_root, ctx.slot, client_id, pending.request.hello, plan);
        return reconnecting_client;
    } else {
        plan.clients.push_back(make_session_client(
            client_id,
            pending.request.hello,
            std::move(pending.request.stream)));
        plan.clients.back().info.udp_session_token = udp_session_token;
        const auto late_player = pending.request.hello.requested_players > 0;
        std::cout
            << "session slot " << ctx.slot << ": late " << (late_player ? "player " : "viewer ")
            << static_cast<int>(client_id)
            << " joined username=" << pending.request.hello.username;
        for (const auto& seat : plan.seats.seats) {
            if (seat.client_id == client_id) {
                std::cout
                    << " local P" << static_cast<int>(seat.local_player + 1)
                    << " -> RA P" << static_cast<int>(seat.retroarch_port + 1);
            }
        }
        std::cout << ".\n";
        record_client_joined(
            ctx.slot,
            pending.request.hello.username,
            plan.game.selected_game_id,
            pending.request.hello.requested_players > 0 ? "player" : "viewer",
            ctx.cadence.session_id());
        publish_slot_client_presence(
            ctx.presence_root, ctx.slot, client_id, pending.request.hello, plan);
        return &plan.clients.back();
    }
}

} // namespace

void SessionJoinQueue::enqueue(PendingSessionJoin join) {
    std::lock_guard lock(mutex_);
    pending_.push(std::move(join));
}

void SessionJoinQueue::drain(const SessionJoinContext& ctx) {
    std::vector<PendingSessionJoin> joins;
    {
        std::lock_guard lock(mutex_);
        while (!pending_.empty()) {
            joins.push_back(std::move(pending_.front()));
            pending_.pop();
        }
    }

    auto& plan = ctx.plan;
    for (auto& pending : joins) {
        // Set once the handshake may have pointed media at this connection, cleared once
        // the join is attached; a join that fails in between must not leave a stream
        // running to a client that is not there.
        std::optional<ClientId> unattached_media;
        std::optional<ClientId> claimed_seats;
        try {
            if (ctx.media_server == nullptr) {
                throw std::runtime_error("media server unavailable for pending join");
            }

            // Same control handshake as a fresh lobby join:
            // Welcome → Seats → Ready → MediaEndpoint → SessionStarting.
            // Skipping Welcome left Android (and any ClientHello waiter) hanging on an
            // open TCP with no heartbeats until the reconnect seat timed out.
            const auto join = resolve_live_session_join_target(
                plan,
                pending.request.hello,
                pending.is_reconnect,
                pending.request.stream.peer_address());
            if (!join.late_player_ports.empty()) {
                claim_late_player_seats(plan, join);
                claimed_seats = join.client_id;
            }
            unattached_media = join.client_id;
            auto endpoint = send_live_session_join_handshake(LiveSessionJoinHandshake{
                pending.request.stream,
                pending.request.hello,
                join.client_id,
                join.udp_session_token,
                plan,
                make_media_plan_config(ctx.config.media),
                ctx.media_index,
                *ctx.media_server,
            });
            auto* joined_client =
                attach_pending_join(
                    ctx,
                    join.client_id,
                    join.udp_session_token,
                    endpoint,
                    join.reconnecting_client,
                    pending,
                    plan);
            unattached_media.reset();
            if (claimed_seats.has_value() && ctx.input_router != nullptr) {
                ctx.input_router->set_seat_assignment(plan.seats);
            }
            claimed_seats.reset();

            if (ctx.input_router != nullptr) {
                std::vector<ClientInfo> clients;
                clients.reserve(plan.clients.size());
                for (const auto& client : plan.clients) {
                    clients.push_back(client.info);
                }
                ctx.input_router->set_udp_session_tokens(std::move(clients));
            }
            if (ctx.input_demux != nullptr && ctx.input_router != nullptr) {
                ctx.input_demux->register_router(join.client_id, ctx.input_router);
            }

            // Late join / reconnect: push the current touch area if known.
            ctx.touch_area.send_current_to(*joined_client);
        } catch (const std::exception& error) {
            if (claimed_seats.has_value()) {
                release_seats_of(plan, *claimed_seats);
            }
            if (unattached_media.has_value() && ctx.media_server != nullptr) {
                try {
                    ctx.media_server->remove_client(*unattached_media);
                } catch (const std::exception&) {
                }
            }
            try {
                pending.request.stream.send_packet(serialize_packet(ErrorPacket{error.what()}));
            } catch (const std::exception&) {
            }
            std::cerr
                << "session slot " << ctx.slot << ": rejected pending join: "
                << error.what() << '\n';
        }
    }
}

} // namespace archstreamer
