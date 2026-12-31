#pragma once

#include "client/host_connection.hpp"

#include <memory>

namespace archstreamer::gui {

/**
 * WireGuard as installed on this computer. It keeps the keys: tunnels are only named here.
 *
 * Windows: a tunnel is the service WireGuardTunnel$<name>, made from the encrypted copy the
 * WireGuard app keeps of what was imported into it.
 * Linux: a NetworkManager connection of that name, or else /etc/wireguard/<name>.conf.
 */
std::unique_ptr<TunnelControl> make_wireguard_tunnels();

/** wstunnel, from next to this program or from PATH. */
std::unique_ptr<TcpCarrier> make_wstunnel_carrier();

/** Whether the host accepts a connection. Gives up after about two seconds. */
bool host_answers(const std::string& host, std::uint16_t port);

/** Keep the wstunnel secret readable for this user only. */
void save_wstunnel_secret(const std::string& secret);
std::string load_wstunnel_secret();

} // namespace archstreamer::gui
