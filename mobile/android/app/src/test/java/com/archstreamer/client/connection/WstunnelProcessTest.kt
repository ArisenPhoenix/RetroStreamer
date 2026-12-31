package com.archstreamer.client.connection

import java.io.File
import java.io.IOException
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.util.Collections
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test

/** Runs a shell script in wstunnel's place. */
class WstunnelProcessTest {
    private val script = File.createTempFile("wstunnel", ".sh")
    private val log = Collections.synchronizedList(mutableListOf<String>())
    private val port = DatagramSocket(0).use { it.localPort }
    private val process = WstunnelProcess(script, port) { log += it }

    @Before
    fun needsAShell() = assumeTrue(File("/bin/sh").canExecute())

    @After
    fun cleanUp() {
        process.stop()
        script.delete()
    }

    private fun runs(body: String) {
        script.writeText("#!/bin/sh\n$body\n")
        script.setExecutable(true)
    }

    private fun waitUntil(done: () -> Boolean) {
        val giveUpAt = System.nanoTime() + 5_000_000_000L
        while (!done() && System.nanoTime() < giveUpAt) Thread.sleep(20)
        assertTrue(done())
    }

    @Test
    fun `the secret is passed on but stays out of the command line and the log`() {
        runs("echo \"args \$*\"; echo \"secret \$WSTUNNEL_HTTP_UPGRADE_PATH_PREFIX\"; exec sleep 30")
        process.start("wss://vpn.example.com:443", "s3cret")

        waitUntil { log.any { it.contains("secret <secret>") } }
        assertTrue(log.any { it.contains("args") && it.contains("wss://vpn.example.com:443") })
        assertTrue(log.none { it.contains("s3cret") })
        assertNull(process.failure())
    }

    @Test
    fun `it is told to recover soon from a change of network`() {
        runs("echo \"args \$*\"; exec sleep 30")
        process.start("wss://vpn.example.com:443", "s3cret")

        waitUntil { log.any { it.contains("args") } }
        val options = log.first { it.contains("args") }.substringAfter(" client ", "")
        assertTrue(options.contains("--connection-retry-max-backoff 10s"))
        assertTrue(options.contains("--websocket-ping-frequency 5s"))
    }

    @Test
    fun `it keeps running for the same server and restarts for another`() {
        runs("echo run; exec sleep 30")
        process.start("wss://a.example.com:443", "x")
        process.start("wss://a.example.com:443", "x")
        assertEquals(1, log.count { it == "wstunnel started" })

        process.start("wss://b.example.com:443", "x")
        assertEquals(2, log.count { it == "wstunnel started" })
        assertEquals(1, log.count { it == "wstunnel stopped" })
    }

    @Test
    fun `dying by itself is reported with its reason`() {
        runs("echo 'Cannot start: no route'; exit 1")
        process.start("wss://vpn.example.com:443", "x")

        waitUntil { process.failure()?.contains("no route") == true }
    }

    @Test
    fun `a port another app holds is refused before starting`() {
        runs("exec sleep 30")
        DatagramSocket(InetSocketAddress("127.0.0.1", port)).use {
            val error = assertThrows(IOException::class.java) {
                process.start("wss://vpn.example.com:443", "x")
            }
            assertTrue(error.message.orEmpty().contains("Termux"))
        }
        assertFalse(log.contains("wstunnel started"))
        assertNotNull(process.failure())
    }
}
