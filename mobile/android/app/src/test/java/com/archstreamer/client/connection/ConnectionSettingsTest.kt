package com.archstreamer.client.connection

import com.archstreamer.client.ui.ClientState
import com.archstreamer.client.ui.route
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Test

class ConnectionSettingsTest {
    private val qr = "archstreamer://connection?v=1&host=10.9.0.2&vpn=Home&udp443=wg-udp443" +
        "&tcp=wg-tcp&ws=wss%3A%2F%2Fvpn.example.com%3A443&secret=abc123"

    @Test
    fun `a device that was never set up uses Direct with Host IP then Alt IP`() {
        val client = ClientState(host = "192.168.1.4", altHost = "10.9.0.2")

        assertEquals(ConnectionType.Direct, client.connection.type)
        assertNull(client.connection.problem())
        assertEquals("192.168.1.4", client.route.primary)
        assertEquals(listOf("192.168.1.4", "10.9.0.2"), client.route.candidates)
        assertEquals("10.9.0.2", client.route.recentsHost("10.9.0.2"))
    }

    @Test
    fun `a VPN type uses only the VPN address and leaves Host IP alone`() {
        val client = ClientState(
            host = "192.168.1.4",
            altHost = "192.168.1.5",
            connection = ConnectionSettings(type = ConnectionType.Vpn443, hostAddress = " 10.9.0.2 "),
        )

        assertEquals(listOf("10.9.0.2"), client.route.candidates)
        assertEquals("192.168.1.4", client.route.hostAfterReaching("10.9.0.2"))
        assertEquals("192.168.1.4", client.route.recentsHost("10.9.0.2"))
        assertEquals("10.9.0.2", client.copy(host = "").route.recentsHost("10.9.0.2"))
    }

    @Test
    fun `a wrong Alt IP matters only to Direct`() {
        val client = ClientState(host = "192.168.1.4", altHost = "nonsense")
        val vpn = ConnectionSettings(type = ConnectionType.Vpn, hostAddress = "10.9.0.2")

        assertNotNull(client.route.problem())
        assertNull(client.copy(connection = vpn).route.problem())
        assertEquals("Host IP is required.", ClientState().route.problem())
    }

    @Test
    fun `an unknown saved type falls back to Direct`() {
        assertEquals(ConnectionType.Direct, ConnectionType.fromId("something-new"))
        assertEquals(ConnectionType.Direct, ConnectionType.fromId(null))
    }

    @Test
    fun `a QR fills in the details and keeps the chosen type`() {
        val scanned = ConnectionSettings.fromQr(qr, ConnectionSettings(type = ConnectionType.Vpn))

        assertEquals(ConnectionType.Vpn, scanned.type)
        assertEquals("10.9.0.2", scanned.hostAddress)
        assertEquals("Home", scanned.tunnel)
        assertEquals("wss://vpn.example.com:443", scanned.wstunnelUrl)
        assertEquals("abc123", scanned.wstunnelSecret)
        for (type in ConnectionType.entries) assertNull(scanned.copy(type = type).problem())
    }

    @Test
    fun `a QR with a bad value is refused`() {
        val bad = listOf(
            "archstreamer://pair?v=1&ip=192.168.1.4&port=1&token=x",
            qr.replace("v=1", "v=2"),
            qr.replace("host=10.9.0.2", "host=example.com"),
            qr.replace("tcp=wg-tcp", "tcp=a-name-that-is-too-long"),
            qr.replace("wss%3A", "http%3A"),
            qr.replace("ws=wss", "ws=--help+wss"),
            qr.replace("secret=abc123", "secret=a%0Ab"),
            qr.replace("&secret=abc123", ""),
        )
        for (raw in bad) {
            assertThrows(raw, IllegalArgumentException::class.java) {
                ConnectionSettings.fromQr(raw, ConnectionSettings())
            }
        }
    }

    @Test
    fun `VPN over TCP asks for what is missing`() {
        val tcp = ConnectionSettings(type = ConnectionType.VpnTcp, hostAddress = "10.9.0.2")

        assertNotNull(tcp.problem())
        assertNotNull(tcp.copy(wstunnelUrl = "wss://vpn.example.com:443").problem())
        assertNull(tcp.copy(wstunnelUrl = "wss://vpn.example.com:443", wstunnelSecret = "x").problem())
    }

    @Test
    fun `the secret does not appear when the settings are printed`() {
        val scanned = ConnectionSettings.fromQr(qr, ConnectionSettings(type = ConnectionType.VpnTcp))

        assertFalse(ClientState(connection = scanned).toString().contains("abc123"))
    }
}
