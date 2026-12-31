package com.archstreamer.client.connection

import com.archstreamer.client.net.HostAddresses
import java.net.URI
import java.net.URLDecoder

/** How this device reaches the host. Chosen by hand; see docs/connection-types-plan.md. */
enum class ConnectionType(val id: String, val label: String) {
    /** Host IP and Alt IP as typed. Runs none of the tunnel code. */
    Direct("direct", "Direct"),
    Vpn("vpn", "VPN"),
    Vpn443("vpn443", "VPN (port 443)"),
    VpnTcp("vpntcp", "VPN over TCP"),
    ;

    companion object {
        fun fromId(id: String?): ConnectionType = entries.firstOrNull { it.id == id } ?: Direct
    }
}

/**
 * What the VPN types need, entered once per device. WireGuard keeps the keys: only its
 * tunnel names are known here.
 */
data class ConnectionSettings(
    val type: ConnectionType = ConnectionType.Direct,
    /** The host's own address on the VPN. */
    val hostAddress: String = "",
    val vpnTunnel: String = "",
    val vpn443Tunnel: String = DEFAULT_443_TUNNEL,
    val tcpTunnel: String = DEFAULT_TCP_TUNNEL,
    val wstunnelUrl: String = "",
    val wstunnelSecret: String = "",
) {
    val isDirect: Boolean get() = type == ConnectionType.Direct

    /** Name in the WireGuard app of the tunnel [type] uses; blank when it has none. */
    val tunnel: String
        get() = when (type) {
            ConnectionType.Direct -> ""
            ConnectionType.Vpn -> vpnTunnel
            ConnectionType.Vpn443 -> vpn443Tunnel
            ConnectionType.VpnTcp -> tcpTunnel
        }.trim()

    fun withTunnel(name: String): ConnectionSettings = when (type) {
        ConnectionType.Direct -> this
        ConnectionType.Vpn -> copy(vpnTunnel = name)
        ConnectionType.Vpn443 -> copy(vpn443Tunnel = name)
        ConnectionType.VpnTcp -> copy(tcpTunnel = name)
    }

    /** What stops [type] from being used, or null. Always null for Direct. */
    fun problem(): String? = when {
        isDirect -> null
        !HostAddresses.looksLikeIp(hostAddress) ->
            "Enter the host's VPN address, or scan the connection QR."
        tunnel.isNotEmpty() && !TUNNEL_NAME.matches(tunnel) ->
            "WireGuard tunnel names have up to 15 letters, digits or _ = + . -"
        type != ConnectionType.VpnTcp -> null
        !isWstunnelUrl(wstunnelUrl) ->
            "The wstunnel address must look like wss://example.com:443."
        !SECRET.matches(wstunnelSecret.trim()) ->
            "Enter the wstunnel secret, or scan the connection QR."
        else -> null
    }

    /** Keeps the secret out of logs and crash reports that print the UI state. */
    override fun toString(): String = "ConnectionSettings(type=${type.id}, tunnel=$tunnel)"

    companion object {
        const val DEFAULT_443_TUNNEL = "wg-udp443"
        const val DEFAULT_TCP_TUNNEL = "wg-tcp"

        private const val QR_HOST = "connection"
        private val TUNNEL_NAME = Regex("[A-Za-z0-9_=+.-]{1,15}")
        private val SECRET = Regex("[A-Za-z0-9._~-]{1,256}")

        private fun isWstunnelUrl(value: String): Boolean {
            val uri = runCatching { URI(value.trim()) }.getOrNull() ?: return false
            return uri.scheme == "wss" && !uri.host.isNullOrBlank() && uri.userInfo == null
        }

        fun isConnectionQr(raw: String): Boolean =
            raw.trim().startsWith("archstreamer://$QR_HOST?")

        /**
         * Fill in [current] from `archstreamer://connection?v=1&host=&vpn=&udp443=&tcp=&ws=&secret=`.
         * Only `host` is required. The chosen type stays as it is.
         */
        fun fromQr(raw: String, current: ConnectionSettings): ConnectionSettings {
            require(isConnectionQr(raw)) { "This is not a connection QR." }
            val fields = raw.trim().substringAfter('?').split('&')
                .filter { '=' in it }
                .associate { part ->
                    part.substringBefore('=') to
                        URLDecoder.decode(part.substringAfter('='), "UTF-8").trim()
                }
            require(fields["v"] == "1") { "This QR needs a newer version of the app." }
            val next = current.copy(
                hostAddress = fields["host"].orEmpty(),
                vpnTunnel = fields["vpn"] ?: current.vpnTunnel,
                vpn443Tunnel = fields["udp443"] ?: current.vpn443Tunnel,
                tcpTunnel = fields["tcp"] ?: current.tcpTunnel,
                wstunnelUrl = fields["ws"] ?: current.wstunnelUrl,
                wstunnelSecret = fields["secret"] ?: current.wstunnelSecret,
            )
            // Check every type the QR describes, not only the one that is selected.
            for (type in ConnectionType.entries) {
                if (type == ConnectionType.VpnTcp && "ws" !in fields && "secret" !in fields) continue
                next.copy(type = type).problem()?.let { throw IllegalArgumentException(it) }
            }
            return next
        }
    }
}
