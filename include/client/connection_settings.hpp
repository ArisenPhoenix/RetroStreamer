#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/** How this client reaches the host. See docs/connection-types-plan.md. */
enum class ConnectionType { Direct, Vpn, Vpn443, VpnTcp };

inline constexpr std::array ConnectionTypes{
    ConnectionType::Direct,
    ConnectionType::Vpn,
    ConnectionType::Vpn443,
    ConnectionType::VpnTcp,
};

/** Stable id for saved settings. */
const char* connection_type_id(ConnectionType type);
const char* connection_type_label(ConnectionType type);
/** Direct for anything unknown. */
ConnectionType connection_type_from_id(std::string_view id);

/** What the VPN types need. Direct uses none of it. */
struct ConnectionSettings {
    ConnectionType type = ConnectionType::Direct;
    /** The host's address on the VPN. Its home address would connect but get no video. */
    std::string host_address;
    /** Tunnel names, exactly as WireGuard has them. */
    std::string vpn_tunnel;
    std::string vpn443_tunnel = "wg-udp443";
    std::string tcp_tunnel = "wg-tcp";
    std::string wstunnel_url;
    std::string wstunnel_secret;

    bool operator==(const ConnectionSettings&) const = default;

    /** The tunnel @p for_type uses; empty for Direct. */
    const std::string& tunnel(ConnectionType for_type) const;
    const std::string& tunnel() const { return tunnel(type); }
};

/**
 * WireGuard for Windows' own rule for names. Names end up in command lines, so nothing
 * else may be passed on.
 */
bool is_tunnel_name(std::string_view name);

/**
 * Read archstreamer://connection?... into a copy of @p current, keeping what the link does
 * not mention. Empty when it is not such a link.
 */
std::optional<ConnectionSettings> apply_connection_link(
    const ConnectionSettings& current,
    std::string_view link);

/** The host's addresses together with the chosen type. */
struct HostRoute {
    std::string host;
    std::string alt_host;
    ConnectionSettings settings;

    bool operator==(const HostRoute&) const = default;

    bool direct() const { return settings.type == ConnectionType::Direct; }
    /** Addresses to try, in order. */
    std::vector<std::string> candidates() const;
    /** What is missing or wrong, for the user; empty when it can be tried. */
    std::string problem() const;
};

} // namespace archstreamer
