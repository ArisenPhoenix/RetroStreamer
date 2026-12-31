package com.archstreamer.client.connection

import java.io.File
import java.io.IOException
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

/**
 * Runs the bundled `wstunnel` client. WireGuard's TCP tunnel has [LOCAL_PORT] on this
 * device as its endpoint, and wstunnel carries what arrives there to the server.
 */
class WstunnelProcess(
    private val binary: File,
    private val localPort: Int = LOCAL_PORT,
    private val log: (String) -> Unit,
) : TcpCarrier {
    private class Running(val process: Process, val url: String, val secret: String) {
        val output = StringBuffer()
    }

    private var running: Running? = null

    @Synchronized
    override fun start(url: String, secret: String) {
        running?.let { now ->
            if (now.process.isAlive && now.url == url && now.secret == secret) return
        }
        stop()
        if (!binary.canExecute()) {
            throw IOException("VPN over TCP is not available on this device's processor.")
        }
        if (!portIsFree(localPort)) {
            throw IOException(
                "Another app is using port $localPort. If wstunnel is running in Termux, stop it there.",
            )
        }
        val process = ProcessBuilder(command(binary.path, url, localPort))
            .redirectErrorStream(true)
            .apply { environment().putAll(environment(secret)) }
            .start()
        process.outputStream.close()
        val next = Running(process, url, secret)
        running = next
        thread(name = "wstunnel-output", isDaemon = true) { readOutput(next) }
        log("wstunnel started")
    }

    @Synchronized
    override fun failure(): String? {
        val now = running ?: return "wstunnel is not running."
        if (now.process.isAlive) return null
        return "wstunnel stopped by itself. ${now.output.trim().takeLast(MAX_LINE_LENGTH)}".trim()
    }

    @Synchronized
    override fun stop() {
        val active = running ?: return
        running = null
        active.process.destroy()
        if (!active.process.waitFor(STOP_WAIT_MS, TimeUnit.MILLISECONDS)) {
            active.process.destroyForcibly()
        }
        log("wstunnel stopped")
    }

    private fun readOutput(from: Running) {
        var logged = 0
        runCatching {
            from.process.inputStream.bufferedReader().forEachLine { raw ->
                val line = raw.replace(from.secret, "<secret>").trim().take(MAX_LINE_LENGTH)
                // It repeats the same error for as long as the network is away.
                if (line.isEmpty() || logged >= MAX_LOGGED_LINES) return@forEachLine
                logged++
                from.output.append(line).append('\n')
                log("wstunnel: $line")
            }
        }
    }

    companion object {
        const val LOCAL_PORT = 51820
        /** Android only lets an app run programs that were installed as its native libraries. */
        const val LIBRARY_NAME = "libwstunnel.so"

        private const val SERVER_WIREGUARD = "127.0.0.1:51820"
        private const val STOP_WAIT_MS = 1_000L
        private const val MAX_LOGGED_LINES = 20
        private const val MAX_LINE_LENGTH = 300

        /**
         * Left alone, wstunnel spends five minutes on one try to connect, and takes over a minute
         * to notice a connection that died with the network it was on.
         */
        fun command(binary: String, url: String, localPort: Int): List<String> = listOf(
            binary, "--log-lvl", "WARN", "client",
            "--dns-resolver", "system://0.0.0.0", "--dns-resolver-prefer-ipv4",
            "--connection-retry-max-backoff", "10s", "--websocket-ping-frequency", "5s",
            "-L", "udp://127.0.0.1:$localPort:$SERVER_WIREGUARD?timeout_sec=0",
            url,
        )

        /** The secret goes here because other apps may read a command line. */
        fun environment(secret: String): Map<String, String> = mapOf(
            "WSTUNNEL_HTTP_UPGRADE_PATH_PREFIX" to secret,
            // It accepts only true or false, and refuses to start on anything else.
            "NO_COLOR" to "true",
        )

        private fun portIsFree(port: Int): Boolean = runCatching {
            DatagramSocket(InetSocketAddress("127.0.0.1", port)).close()
        }.isSuccess
    }
}
