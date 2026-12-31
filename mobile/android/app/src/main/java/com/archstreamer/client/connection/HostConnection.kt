package com.archstreamer.client.connection

import com.archstreamer.client.net.HostAddresses
import java.io.IOException
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

/** The WireGuard app, as far as this app can use it. */
interface TunnelControl {
    fun access(): TunnelAccess

    /** Ask for [name]. WireGuard turns off whichever tunnel was on. False when not allowed to. */
    fun up(name: String): Boolean
    fun down(name: String)

    /**
     * The VPN connections that are up now. WireGuard never says whether it did what it was
     * asked, but a tunnel that comes up is always a new connection.
     */
    fun connections(): Set<Long>

    /** Bring the WireGuard app to the front. */
    fun open()
}

/** Carries WireGuard's UDP over TCP. */
interface TcpCarrier {
    /** Throws [IOException] when it cannot be started. */
    fun start(url: String, secret: String)

    /** Why it stopped by itself, or null while it runs. */
    fun failure(): String?
    fun stop()
}

/** Where the settings are kept between runs. */
interface ConnectionStorage {
    /** Everything but the secret, which can be slow to open. */
    fun load(): ConnectionSettings
    fun save(settings: ConnectionSettings)
    fun loadSecret(): String
    fun saveSecret(secret: String)

    /** Tunnel this app turned on. Kept across restarts so it can still be turned off. */
    var raisedTunnel: String?
}

/**
 * The one place that knows how to reach the host. Callers say what to do once it is
 * reached; the connection type, the tunnels and the Alt IP fallback stay in here.
 *
 * Direct only undoes what an earlier type set up, so a device that never leaves Direct
 * never touches a tunnel.
 */
class HostConnection(
    private val tunnels: TunnelControl,
    private val carrier: TcpCarrier,
    private val storage: ConnectionStorage,
    private val log: (String) -> Unit,
    /** True when the host accepts a connection at this address and port. */
    private val answers: (host: String, port: Int) -> Boolean = HostAddresses::answers,
    private val nowMs: () -> Long = { System.nanoTime() / 1_000_000L },
    /** Shows the user something that did not stop the connection. */
    private val warn: (String) -> Unit = {},
) : ConnectionStorage by storage {
    /** Tunnels the user was already told about, so one connect does not say it twice. */
    private val unconfirmed = mutableSetOf<String>()

    data class Reached<T>(val host: String, val value: T)

    /** Where a switch ended up. [problem] says why it had to go back, or is null. */
    data class Switched<T>(val route: HostRoute, val reached: Reached<T>, val problem: String?)

    fun tunnelAccess(): TunnelAccess = tunnels.access()

    fun openWireGuard() = tunnels.open()

    /**
     * Get onto the chosen connection type, then run [attempt] with an address of the host.
     * When the address cannot be reached, the next one is tried.
     *
     * [status] receives progress to show; [working] is what to show while [attempt] runs, and
     * [fallback] while it runs with the Alt IP.
     */
    suspend fun <T> reach(
        route: HostRoute,
        port: Int,
        purpose: String,
        working: String,
        fallback: (address: String) -> String,
        status: (String) -> Unit,
        byHandWaitMs: Long = BY_HAND_WAIT_MS,
        /** The tunnel that is known to be on, when this is a switch away from it. */
        leaving: String? = null,
        attempt: suspend (address: String) -> T,
    ): Reached<T> = withContext(Dispatchers.IO) {
        route.problem()?.let { throw IOException(it) }
        if (route.isDirect) {
            if (release()) waitForTunnelDown(route, port)
        } else {
            switchTo(route.settings, port, status, byHandWaitMs, leaving)
            status(working)
        }
        tryEach(route, port, purpose, { status(fallback(it)) }, attempt)
    }

    /**
     * Why a running game cannot move from [from] to [to], or null when it can be tried. To be
     * asked before the game is interrupted: without the right to switch tunnels it only fails.
     */
    fun switchProblem(from: HostRoute, to: HostRoute): String? {
        to.problem()?.let { return it }
        val tunnelChanges = from.isDirect != to.isDirect || from.settings.tunnel != to.settings.tunnel
        return when {
            !tunnelChanges -> null
            tunnels.access() == TunnelAccess.NotInstalled -> "The WireGuard app is not installed."
            tunnels.access() == TunnelAccess.NeedsPermission ->
                "Tap Allow switching tunnels first. Your game was not interrupted."
            else -> null
        }
    }

    /**
     * Move a running game from one route to another, going back to [from] when [to] does not
     * work. The host holds the seat for about a minute, so this has to be done well within it.
     *
     * [seatHeld] recognises the host saying that it has not noticed the old connection end.
     */
    suspend fun <T> switchOver(
        from: HostRoute,
        to: HostRoute,
        port: Int,
        working: String,
        fallback: (address: String) -> String,
        status: (String) -> Unit,
        seatHeld: (Throwable) -> Boolean,
        attempt: suspend (address: String) -> T,
    ): Switched<T> {
        suspend fun take(route: HostRoute, leaving: String?): Reached<T> =
            reach(route, port, "switch", working, fallback, status, SWITCH_BY_HAND_WAIT_MS, leaving) { address ->
                whileSeatHeld(seatHeld) { attempt(address) }
            }
        // The game runs through this tunnel, so leaving it for Direct means turning it off,
        // even when it was turned on by hand.
        val left = from.settings.tunnel.takeIf { to.isDirect && !from.isDirect && it.isNotEmpty() }
        if (left != null && raisedTunnel == null) raisedTunnel = left
        val before = tunnels.connections()
        return try {
            Switched(to, take(to, from.settings.tunnel.takeIf { !from.isDirect }), null)
        } catch (error: CancellationException) {
            throw error
        } catch (error: Exception) {
            val reason = if (left != null && HostAddresses.isReachabilityFailure(error)) {
                if (before.isNotEmpty() && tunnels.connections() == before) {
                    "WireGuard did not turn off ${tunnelText(left)}. $CHECK_WIREGUARD"
                } else {
                    "The host did not answer over Direct, which only works on its own network."
                }
            } else {
                error.message ?: error.toString()
            }
            log("switch to ${to.settings.type.id} failed ($reason); back to ${from.settings.type.id}")
            status("${to.settings.type.label} did not work. Going back to ${from.settings.type.label}…")
            Switched(from, take(from, leaving = null), reason)
        }
    }

    /** Like [reach], but over whatever is up already: for small jobs that should not switch. */
    suspend fun <T> reachAsIs(
        route: HostRoute,
        port: Int,
        purpose: String,
        attempt: suspend (address: String) -> T,
    ): Reached<T> = withContext(Dispatchers.IO) { tryEach(route, port, purpose, {}, attempt) }

    /** Stop what this app started. True when that included a tunnel. */
    fun release(): Boolean {
        carrier.stop()
        val name = raisedTunnel ?: return false
        tunnels.down(name)
        raisedTunnel = null
        return true
    }

    /** Whether a VPN connection that is not one of [known] comes up soon. */
    private suspend fun cameUp(known: Set<Long>): Boolean {
        repeat((CAME_UP_WAIT_MS / CAME_UP_CHECK_MS).toInt()) {
            if ((tunnels.connections() - known).isNotEmpty()) return true
            delay(CAME_UP_CHECK_MS)
        }
        return false
    }

    /** Until its tunnel is down, WireGuard still takes the home network's addresses. */
    private suspend fun waitForTunnelDown(route: HostRoute, port: Int) {
        delay(SETTLE_MS)
        val giveUpAt = nowMs() + TUNNEL_DOWN_WAIT_MS
        while (route.candidates.none { answers(it, port) } && nowMs() < giveUpAt) delay(RETRY_MS)
    }

    private suspend fun <T> whileSeatHeld(
        seatHeld: (Throwable) -> Boolean,
        attempt: suspend () -> T,
    ): T {
        repeat(SEAT_TRIES - 1) {
            try {
                return attempt()
            } catch (error: Exception) {
                if (!seatHeld(error)) throw error
            }
            delay(SEAT_RETRY_MS)
        }
        return attempt()
    }

    private suspend fun <T> tryEach(
        route: HostRoute,
        port: Int,
        purpose: String,
        onFallback: (address: String) -> Unit,
        attempt: suspend (address: String) -> T,
    ): Reached<T> {
        val addresses = route.candidates
        for ((index, address) in addresses.withIndex()) {
            if (index > 0) {
                onFallback(address)
                log("$purpose fallback primary=${route.primary} → alt=$address")
            }
            try {
                return Reached(address, attempt(address))
            } catch (error: Throwable) {
                if (index == addresses.lastIndex || !HostAddresses.isReachabilityFailure(error)) {
                    throw error
                }
                log("$purpose failed $address:$port (${error.message ?: error}); will try Alt IP")
            }
        }
        throw IOException("Host IP is required.")
    }

    private suspend fun switchTo(
        settings: ConnectionSettings,
        port: Int,
        status: (String) -> Unit,
        byHandWaitMs: Long,
        leaving: String?,
    ) {
        val tunnel = settings.tunnel
        val overTcp = settings.type == ConnectionType.VpnTcp
        if (overTcp) {
            carrier.start(settings.wstunnelUrl.trim(), settings.wstunnelSecret.trim())
        } else {
            carrier.stop()
        }

        val before = raisedTunnel
        val connections = tunnels.connections()
        val asked = tunnel.isNotEmpty() && tunnels.up(tunnel)
        if (asked) {
            status("Connecting with ${settings.type.label}…")
            // The tunnel that is being replaced still answers, so the host answering is not
            // enough to tell that the new one is on.
            if (before != tunnel || (leaving != null && leaving != tunnel)) {
                if (!cameUp(connections)) {
                    log("wireguard did not bring up $tunnel")
                    if (leaving != null && leaving != tunnel) {
                        throw IOException("WireGuard did not turn on ${tunnelText(tunnel)}. $CHECK_WIREGUARD")
                    }
                    // On a first connect it may have been on already, turned on by hand.
                    if (connections.isNotEmpty() && unconfirmed.add(tunnel)) {
                        warn(
                            "Could not tell whether ${tunnelText(tunnel)} is the tunnel that is on. " +
                                CHECK_WIREGUARD,
                        )
                    }
                }
            }
            raisedTunnel = tunnel
        } else {
            status("Turn on ${tunnelText(tunnel)} in WireGuard. Waiting for the host…")
        }

        val giveUpAt = nowMs() + if (asked) SWITCHED_WAIT_MS else byHandWaitMs
        while (!answers(settings.hostAddress.trim(), port)) {
            if (overTcp) carrier.failure()?.let { throw IOException(it) }
            if (nowMs() >= giveUpAt) throw IOException(noAnswer(settings, asked))
            delay(RETRY_MS)
        }
    }

    private fun noAnswer(settings: ConnectionSettings, asked: Boolean): String {
        val head = "The host did not answer over ${settings.type.label}."
        val tunnel = tunnelText(settings.tunnel)
        return if (asked) {
            "$head In WireGuard, check that $tunnel is on, and that Allow remote control apps " +
                "is on under Advanced."
        } else {
            "$head Turn on $tunnel in WireGuard and try again."
        }
    }

    private fun tunnelText(name: String) = if (name.isEmpty()) "your tunnel" else "“$name”"

    private companion object {
        const val SETTLE_MS = 1_500L
        const val RETRY_MS = 500L
        const val CAME_UP_WAIT_MS = 6_000L
        const val CAME_UP_CHECK_MS = 100L
        const val CHECK_WIREGUARD = "In WireGuard, check that the name is exactly the same, and that " +
            "Allow remote control apps is on under Advanced."
        const val SWITCHED_WAIT_MS = 20_000L
        const val TUNNEL_DOWN_WAIT_MS = 8_000L
        const val BY_HAND_WAIT_MS = 60_000L
        const val SWITCH_BY_HAND_WAIT_MS = 25_000L
        /** The host gives a seat to a new address after 5 seconds without a heartbeat. */
        const val SEAT_TRIES = 5
        const val SEAT_RETRY_MS = 2_000L
    }
}
