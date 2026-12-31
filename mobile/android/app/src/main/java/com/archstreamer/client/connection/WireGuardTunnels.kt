package com.archstreamer.client.connection

import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import androidx.core.content.ContextCompat
import com.archstreamer.client.net.ClientFileLog

/** What this app may do with the separate WireGuard app. */
enum class TunnelAccess { NotInstalled, NeedsPermission, Allowed }

/**
 * Switches tunnels through the WireGuard app's broadcasts.
 *
 * WireGuard ignores them without a word unless its own "Allow remote control apps" setting
 * is on, and never answers, so whether a request worked shows only in the host answering.
 */
class WireGuardTunnels(private val context: Context) : TunnelControl {
    override fun access(): TunnelAccess = when {
        !isInstalled() -> TunnelAccess.NotInstalled
        ContextCompat.checkSelfPermission(context, PERMISSION) !=
            PackageManager.PERMISSION_GRANTED -> TunnelAccess.NeedsPermission
        else -> TunnelAccess.Allowed
    }

    override fun up(name: String): Boolean = send(ACTION_UP, name)

    override fun down(name: String) {
        send(ACTION_DOWN, name)
    }

    @Suppress("DEPRECATION") // The callback that replaces it cannot answer "now".
    override fun connections(): Set<Long> {
        val network = context.getSystemService(ConnectivityManager::class.java) ?: return emptySet()
        return network.allNetworks
            .filter { network.getNetworkCapabilities(it)?.hasTransport(NetworkCapabilities.TRANSPORT_VPN) == true }
            .mapTo(mutableSetOf()) { it.networkHandle }
    }

    override fun open() {
        val launch = context.packageManager.getLaunchIntentForPackage(PACKAGE) ?: return
        context.startActivity(launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
    }

    private fun send(action: String, tunnel: String): Boolean {
        if (access() != TunnelAccess.Allowed) return false
        context.sendBroadcast(
            Intent(action).setClassName(PACKAGE, RECEIVER).putExtra("tunnel", tunnel),
        )
        ClientFileLog.conn("wireguard ${action.substringAfterLast('.')} $tunnel")
        return true
    }

    private fun isInstalled(): Boolean = runCatching {
        context.packageManager.getPackageInfo(PACKAGE, 0)
    }.isSuccess

    companion object {
        const val PERMISSION = "com.wireguard.android.permission.CONTROL_TUNNELS"
        private const val PACKAGE = "com.wireguard.android"
        private const val RECEIVER = "com.wireguard.android.model.TunnelManager\$IntentReceiver"
        private const val ACTION_UP = "com.wireguard.android.action.SET_TUNNEL_UP"
        private const val ACTION_DOWN = "com.wireguard.android.action.SET_TUNNEL_DOWN"
    }
}
