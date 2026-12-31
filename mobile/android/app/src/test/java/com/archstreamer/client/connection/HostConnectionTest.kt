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
    private var access = TunnelAccess.Allowed
    private var hostAnswers = true
    private var answersAfter: String? = null
    private var carrierFailure: String? = null
    private var clock = 0L
    /** WireGuard gets the request and does nothing, as with a name it does not have. */
    private var ignored = false
    private var on: String? = null
    private var up = emptySet<Long>()
    private var connectionId = 0L
    private val warnings = mutableListOf<String>()

    private val storage = object : ConnectionStorage {
        override var raisedTunnel: String? = null
        override fun load() = ConnectionSettings()
        override fun save(settings: ConnectionSettings) = Unit
        override fun loadSecret() = ""
        override fun saveSecret(secret: String) = Unit
    }

    private val connection = HostConnection(
        tunnels = object : TunnelControl {
            override fun access() = access
            override fun up(name: String): Boolean {
                if (allowed) events += "up $name"
                if (allowed && !ignored && on != name) { on = name; up = setOf(++connectionId) }
                return allowed
            }
            override fun down(name: String) {
                events += "down $name"
                if (!ignored) { on = null; up = emptySet() }
            }
            override fun connections() = up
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
        answers = { host, port -> events += "ask $host:$port"; hostAnswers || answersAfter in events },
        nowMs = { clock += 10_000L; clock },
        warn = { warnings += it },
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

        assertEquals(listOf("down wg-udp443", "ask 192.168.1.4:45555", "use 192.168.1.4", "use 192.168.1.4"), events)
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

    private fun switchOver(
        from: ConnectionType,
        to: ConnectionType,
        attempt: (String) -> String = { events += "use $it"; "done" },
    ) = runBlocking {
        fun route(type: ConnectionType) = HostRoute("192.168.1.4", "", settings.copy(type = type))
        connection.switchOver(
            from = route(from),
            to = route(to),
            port = 45555,
            working = "Rejoining…",
            fallback = { it },
            status = { statuses += it },
            seatHeld = { it.message == "seat held" },
        ) { attempt(it) }
    }

    @Test
    fun `a switch ends up on the new type`() {
        val done = switchOver(ConnectionType.Vpn443, ConnectionType.VpnTcp)

        assertEquals(ConnectionType.VpnTcp, done.route.settings.type)
        assertNull(done.problem)
        assertEquals("wg-tcp", storage.raisedTunnel)
    }

    @Test
    fun `a switch that does not work goes back to the old type and says why`() {
        carrierFailure = "wstunnel stopped by itself."
        // Only the old tunnel leads to the host.
        hostAnswers = false
        answersAfter = "up wg-udp443"

        val done = switchOver(ConnectionType.Vpn443, ConnectionType.VpnTcp)

        assertEquals(ConnectionType.Vpn443, done.route.settings.type)
        assertEquals("wstunnel stopped by itself.", done.problem)
        assertEquals("wg-udp443", storage.raisedTunnel)
    }

    @Test
    fun `a seat the host still counts as live is asked for again`() {
        var tries = 0

        val done = switchOver(ConnectionType.Direct, ConnectionType.Vpn443) {
            if (++tries < 2) error("seat held") else "seated"
        }

        assertEquals("seated", done.reached.value)
        assertEquals(2, tries)
    }

    @Test
    fun `when neither type works the switch fails`() {
        val error = assertThrows(IllegalStateException::class.java) {
            switchOver(ConnectionType.Vpn443, ConnectionType.Vpn) { error("session ended") }
        }

        assertEquals("session ended", error.message)
    }

    @Test
    fun `leaving a tunnel that was turned on by hand for Direct turns it off`() {
        val done = switchOver(ConnectionType.VpnTcp, ConnectionType.Direct)

        assertEquals(ConnectionType.Direct, done.route.settings.type)
        assertNull(done.problem)
        assertTrue(events.indexOf("down wg-tcp") in 0 until events.indexOf("use 192.168.1.4"))
        assertNull(storage.raisedTunnel)
    }

    @Test
    fun `when Direct does not answer the old tunnel comes back and WireGuard is named`() {
        up = setOf(99L)
        ignored = true

        val done = switchOver(ConnectionType.VpnTcp, ConnectionType.Direct) {
            if (it == "192.168.1.4") throw ConnectException("timed out") else "back"
        }

        assertEquals(ConnectionType.VpnTcp, done.route.settings.type)
        assertTrue(done.problem!!.contains("did not turn off “wg-tcp”"))
        assertTrue(events.indexOf("up wg-tcp") > events.indexOf("down wg-tcp"))
    }

    @Test
    fun `a switch that needs another tunnel is refused beforehand without permission`() {
        fun route(type: ConnectionType) = HostRoute("192.168.1.4", "", settings.copy(type = type))
        val tcp = route(ConnectionType.VpnTcp)
        access = TunnelAccess.NeedsPermission

        assertTrue(connection.switchProblem(tcp, route(ConnectionType.Direct))!!.contains("Allow switching"))
        assertTrue(connection.switchProblem(tcp, route(ConnectionType.Vpn443))!!.contains("Allow switching"))
        assertNull(connection.switchProblem(tcp, tcp.copy(settings = tcp.settings.copy(hostAddress = "10.9.0.3"))))

        access = TunnelAccess.Allowed
        assertNull(connection.switchProblem(tcp, route(ConnectionType.Direct)))
        assertTrue(events.isEmpty())
    }

    @Test
    fun `Direct away from home does not blame WireGuard when the tunnel did turn off`() {
        up = setOf(99L)

        val done = switchOver(ConnectionType.VpnTcp, ConnectionType.Direct) {
            if (it == "192.168.1.4") throw ConnectException("timed out") else "back"
        }

        assertTrue(done.problem!!.contains("only works on its own network"))
    }

    @Test
    fun `a switch WireGuard ignores is not taken for done because the old tunnel answers`() {
        reach(ConnectionType.Vpn443)
        ignored = true

        val done = switchOver(ConnectionType.Vpn443, ConnectionType.VpnTcp)

        assertEquals(ConnectionType.Vpn443, done.route.settings.type)
        assertTrue(done.problem!!.contains("did not turn on “wg-tcp”"))
        assertEquals("wg-udp443", storage.raisedTunnel)
    }

    @Test
    fun `a first connect over a tunnel that may be another one goes on and warns once`() {
        up = setOf(99L)
        ignored = true

        assertEquals("done", reach(ConnectionType.Vpn443).value)
        reach(ConnectionType.Vpn443)

        assertEquals(1, warnings.size)
        assertTrue(warnings.single().contains("“wg-udp443”"))
    }

    @Test
    fun `a confirmed tunnel gives no warning`() {
        reach(ConnectionType.VpnTcp)

        assertTrue(warnings.isEmpty())
    }
}
