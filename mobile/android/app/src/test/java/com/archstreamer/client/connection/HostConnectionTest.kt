package com.archstreamer.client.connection

import java.io.IOException
import java.net.ConnectException
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class HostConnectionTest {
    private val events = mutableListOf<String>()
    private val statuses = mutableListOf<String>()
    private var allowed = true
    private var hostAnswers = true
    private var carrierFailure: String? = null
    private var clock = 0L

    private val storage = object : ConnectionStorage {
        override var raisedTunnel: String? = null
        override fun load() = ConnectionSettings()
        override fun save(settings: ConnectionSettings) = Unit
        override fun loadSecret() = ""
        override fun saveSecret(secret: String) = Unit
    }

    private val connection = HostConnection(
        tunnels = object : TunnelControl {
            override fun access() = TunnelAccess.Allowed
            override fun up(name: String): Boolean {
                if (allowed) events += "up $name"
                return allowed
            }
            override fun down(name: String) { events += "down $name" }
            override fun open() = Unit
        },
        carrier = object : TcpCarrier {
            private var carrying = false
            override fun start(url: String, secret: String) { carrying = true; events += "carry $url" }
            override fun failure() = carrierFailure
            override fun stop() { if (carrying) events += "stop carrying"; carrying = false }
        },
        storage = storage,
        log = {},
        answers = { host, port -> events += "ask $host:$port"; hostAnswers },
        nowMs = { clock += 10_000L; clock },
    )

    private val settings = ConnectionSettings(
        hostAddress = "10.9.0.2",
        vpnTunnel = "Home",
        wstunnelUrl = "wss://vpn.example.com:443",
        wstunnelSecret = "abc",
    )

    private fun reach(
        type: ConnectionType,
        attempt: (String) -> String = { events += "use $it"; "done" },
    ) = runBlocking {
        connection.reach(
            HostRoute("192.168.1.4", "192.168.1.5", settings.copy(type = type)),
            port = 45555,
            purpose = "test",
            working = "Working…",
            fallback = { "Trying $it" },
            status = { statuses += it },
        ) { attempt(it) }
    }

    @Test
    fun `Direct goes straight to Host IP and touches no tunnel`() {
        val reached = reach(ConnectionType.Direct)

        assertEquals(HostConnection.Reached("192.168.1.4", "done"), reached)
        assertEquals(listOf("use 192.168.1.4"), events)
        assertTrue(statuses.isEmpty())
    }

    @Test
    fun `Direct falls back to Alt IP when Host IP cannot be reached`() {
        val reached = reach(ConnectionType.Direct) {
            if (it == "192.168.1.4") throw ConnectException("refused") else "via alt"
        }

        assertEquals(HostConnection.Reached("192.168.1.5", "via alt"), reached)
        assertEquals(listOf("Trying 192.168.1.5"), statuses)
    }

    @Test
    fun `a refusal by the host itself is not retried on Alt IP`() {
        val tried = mutableListOf<String>()

        val error = assertThrows(IllegalStateException::class.java) {
            reach(ConnectionType.Direct) { tried += it; error("incorrect password") }
        }

        assertEquals("incorrect password", error.message)
        assertEquals(listOf("192.168.1.4"), tried)
    }

    @Test
    fun `VPN over TCP starts carrying before its tunnel goes up`() {
        reach(ConnectionType.VpnTcp)

        assertEquals(
            listOf(
                "carry wss://vpn.example.com:443",
                "up wg-tcp",
                "ask 10.9.0.2:45555",
                "use 10.9.0.2",
            ),
            events,
        )
        assertEquals("wg-tcp", storage.raisedTunnel)
        assertEquals("Working…", statuses.last())
    }

    @Test
    fun `leaving VPN over TCP for another type stops carrying`() {
        reach(ConnectionType.VpnTcp)
        events.clear()

        reach(ConnectionType.Vpn443)

        assertEquals("stop carrying", events.first())
        assertEquals("wg-udp443", storage.raisedTunnel)
    }

    @Test
    fun `going back to Direct turns off only the tunnel this app turned on`() {
        reach(ConnectionType.Vpn443)
        events.clear()

        reach(ConnectionType.Direct)
        reach(ConnectionType.Direct)

        assertEquals(listOf("down wg-udp443", "use 192.168.1.4", "use 192.168.1.4"), events)
        assertNull(storage.raisedTunnel)
    }

    @Test
    fun `without permission it names the tunnel and never turns one off`() {
        allowed = false
        reach(ConnectionType.Vpn443)
        reach(ConnectionType.Direct)

        assertTrue(statuses.first().contains("wg-udp443"))
        assertTrue(events.none { it.startsWith("up") || it.startsWith("down") })
    }

    @Test
    fun `a host that never answers is an error, not an endless wait`() {
        hostAnswers = false

        val error = assertThrows(IOException::class.java) { reach(ConnectionType.Vpn) }

        assertTrue(error.message.orEmpty().contains("Home"))
        assertTrue(events.none { it.startsWith("use") })
    }

    @Test
    fun `wstunnel dying is reported instead of blaming WireGuard`() {
        hostAnswers = false
        carrierFailure = "wstunnel stopped by itself."

        val error = assertThrows(IOException::class.java) { reach(ConnectionType.VpnTcp) }

        assertEquals("wstunnel stopped by itself.", error.message)
    }
}
