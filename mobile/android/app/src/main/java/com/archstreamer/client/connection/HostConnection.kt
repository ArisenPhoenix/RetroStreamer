package com.archstreamer.client.connection

import com.archstreamer.client.net.HostAddresses
import java.io.IOException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

/** The WireGuard app, as far as this app can use it. */
interface TunnelControl {
    fun access(): TunnelAccess

    /** Ask for [name]. WireGuard turns off whichever tunnel was on. False when not allowed to. */
    fun up(name: String): Boolean
    fun down(name: String)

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
) : ConnectionStorage by storage {
    data class Reached<T>(val host: String, val value: T)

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
        attempt: suspend (address: String) -> T,
    ): Reached<T> = withContext(Dispatchers.IO) {
        route.problem()?.let { throw IOException(it) }
        if (route.isDirect) {
            release()
        } else {
            switchTo(route.settings, port, status)
            status(working)
        }
        tryEach(route, port, purpose, { status(fallback(it)) }, attempt)
    }

    /** Like [reach], but over whatever is up already: for small jobs that should not switch. */
    suspend fun <T> reachAsIs(
        route: HostRoute,
        port: Int,
        purpose: String,
        attempt: suspend (address: String) -> T,
    ): Reached<T> = withContext(Dispatchers.IO) { tryEach(route, port, purpose, {}, attempt) }

    /** Stop what this app started. Does nothing when it started nothing. */
    fun release() {
        carrier.stop()
        raisedTunnel?.let { name ->
            tunnels.down(name)
            raisedTunnel = null
        }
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

    private suspend fun switchTo(settings: ConnectionSettings, port: Int, status: (String) -> Unit) {
        val tunnel = settings.tunnel
        val overTcp = settings.type == ConnectionType.VpnTcp
        if (overTcp) {
            carrier.start(settings.wstunnelUrl.trim(), settings.wstunnelSecret.trim())
        } else {
            carrier.stop()
        }

        val before = raisedTunnel
        val asked = tunnel.isNotEmpty() && tunnels.up(tunnel)
        if (asked) {
            raisedTunnel = tunnel
            status("Connecting with ${settings.type.label}…")
            // The tunnel that is being replaced can still answer for a moment.
            if (before != tunnel) delay(SETTLE_MS)
        } else {
            status("Turn on ${tunnelText(tunnel)} in WireGuard. Waiting for the host…")
        }

        val giveUpAt = nowMs() + if (asked) SWITCHED_WAIT_MS else BY_HAND_WAIT_MS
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
        const val SWITCHED_WAIT_MS = 20_000L
        const val BY_HAND_WAIT_MS = 60_000L
    }
}
