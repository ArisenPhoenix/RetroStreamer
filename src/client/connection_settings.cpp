#include "client/connection_settings.hpp"

#include "common/host_addresses.hpp"
#include "common/uri_query.hpp"

#include <algorithm>

namespace archstreamer {

const char* connection_type_id(ConnectionType type) {
    switch (type) {
    case ConnectionType::Vpn: return "vpn";
    case ConnectionType::Vpn443: return "vpn443";
    case ConnectionType::VpnTcp: return "vpntcp";
    case ConnectionType::Direct: break;
    }
    return "direct";
}

const char* connection_type_label(ConnectionType type) {
    switch (type) {
    case ConnectionType::Vpn: return "VPN";
    case ConnectionType::Vpn443: return "VPN (port 443)";
    case ConnectionType::VpnTcp: return "VPN over TCP";
    case ConnectionType::Direct: break;
    }
    return "Direct";
}

ConnectionType connection_type_from_id(std::string_view id) {
    for (const auto type : ConnectionTypes) {
        if (id == connection_type_id(type)) {
            return type;
        }
    }
    return ConnectionType::Direct;
}

const std::string& ConnectionSettings::tunnel(ConnectionType for_type) const {
    static const std::string none;
    switch (for_type) {
    case ConnectionType::Vpn: return vpn_tunnel;
    case ConnectionType::Vpn443: return vpn443_tunnel;
    case ConnectionType::VpnTcp: return tcp_tunnel;
    case ConnectionType::Direct: break;
    }
    return none;
}

bool is_tunnel_name(std::string_view name) {
    return !name.empty() && name.size() <= 32 && name.front() != '-' && name.front() != '.' &&
        std::all_of(name.begin(), name.end(), [](char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                ch == '_' || ch == '=' || ch == '+' || ch == '.' || ch == '-';
        });
}

std::optional<ConnectionSettings> apply_connection_link(
    const ConnectionSettings& current,
    std::string_view link) {
    constexpr std::string_view prefix = "archstreamer://connection?";
    if (link.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
    }
    const auto params = parse_uri_query(link.substr(prefix.size()));
    auto next = current;
    const auto take = [&](const char* key, std::string& field) {
        if (const auto found = params.find(key); found != params.end() && !found->second.empty()) {
            field = found->second;
        }
    };
    take("host", next.host_address);
    take("vpn", next.vpn_tunnel);
    take("udp443", next.vpn443_tunnel);
    take("tcp", next.tcp_tunnel);
    take("ws", next.wstunnel_url);
    take("secret", next.wstunnel_secret);
    return next;
}

std::vector<std::string> HostRoute::candidates() const {
    return direct() ? host_connect_candidates(host, alt_host)
                    : host_connect_candidates(settings.host_address, {});
}

std::string HostRoute::problem() const {
    if (direct()) {
        return {};
    }
    if (!looks_like_ip_address(settings.host_address)) {
        return "Enter the host's VPN address first.";
    }
    if (!is_tunnel_name(settings.tunnel())) {
        return "Enter the tunnel's name, exactly as WireGuard shows it.";
    }
    if (settings.type == ConnectionType::VpnTcp) {
        if (settings.wstunnel_url.rfind("wss://", 0) != 0) {
            return "Enter the wstunnel address. It starts with wss://";
        }
        if (settings.wstunnel_secret.empty()) {
            return "Enter the wstunnel secret first.";
        }
    }
    return {};
}

} // namespace archstreamer
