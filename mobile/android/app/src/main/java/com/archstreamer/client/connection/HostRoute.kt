package com.archstreamer.client.connection

import com.archstreamer.client.net.HostAddresses

/** Which addresses lead to the host, for the connection type that is chosen. */
data class HostRoute(
    /** Host IP and Alt IP as typed. Only Direct uses them. */
    val host: String,
    val altHost: String,
    val settings: ConnectionSettings,
) {
    val isDirect: Boolean get() = settings.isDirect

    /** The address to talk to first; blank when none is set. */
    val primary: String get() = if (isDirect) host.trim() else settings.hostAddress.trim()

    /** Every address to try, in order. Only Direct has an Alt IP to fall back to. */
    val candidates: List<String>
        get() = if (isDirect) HostAddresses.connectCandidates(host, altHost) else listOf(primary)

    /** What has to be corrected before connecting, or null. */
    fun problem(): String? {
        settings.problem()?.let { return it }
        val alt = altHost.trim()
        return when {
            primary.isBlank() -> "Host IP is required."
            isDirect && alt.isNotEmpty() && !HostAddresses.looksLikeIp(alt) ->
                "Alt IP must look like an IP address (e.g. 10.6.0.2), or leave it blank."
            else -> null
        }
    }

    /**
     * Which host the Recents list belongs to, having reached [address]. The VPN address is
     * another way to the same host, so its games stay under Host IP when there is one.
     */
    fun recentsHost(address: String): String =
        if (isDirect) address else host.trim().ifEmpty { address }

    /** Host IP to show after reaching [address]. A VPN address must not take its place. */
    fun hostAfterReaching(address: String): String = if (isDirect) address else host
}
