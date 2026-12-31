package com.archstreamer.client.connection

import android.content.SharedPreferences
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * Keeps [ConnectionSettings] in the app's preferences. The wstunnel secret is encrypted with
 * a key that stays on this device, so a backup of the preferences does not reveal it.
 */
class ConnectionStore(private val prefs: SharedPreferences) : ConnectionStorage {
    override fun load() = ConnectionSettings(
        type = ConnectionType.fromId(prefs.getString(KEY_TYPE, null)),
        hostAddress = prefs.getString(KEY_HOST_ADDRESS, "").orEmpty(),
        vpnTunnel = prefs.getString(KEY_VPN_TUNNEL, "").orEmpty(),
        vpn443Tunnel = prefs.getString(KEY_443_TUNNEL, null)
            ?: ConnectionSettings.DEFAULT_443_TUNNEL,
        tcpTunnel = prefs.getString(KEY_TCP_TUNNEL, null) ?: ConnectionSettings.DEFAULT_TCP_TUNNEL,
        wstunnelUrl = prefs.getString(KEY_WSTUNNEL_URL, "").orEmpty(),
    )

    /** Blank when there is none, or when it came from another device's backup. */
    override fun loadSecret(): String {
        val stored = prefs.getString(KEY_SECRET, null) ?: return ""
        return runCatching {
            val bytes = Base64.decode(stored, Base64.NO_WRAP)
            val cipher = Cipher.getInstance(CIPHER)
            cipher.init(Cipher.DECRYPT_MODE, key(), GCMParameterSpec(TAG_BITS, bytes, 0, IV_BYTES))
            String(cipher.doFinal(bytes, IV_BYTES, bytes.size - IV_BYTES), Charsets.UTF_8)
        }.getOrDefault("")
    }

    override fun save(settings: ConnectionSettings) {
        prefs.edit()
            .putString(KEY_TYPE, settings.type.id)
            .putString(KEY_HOST_ADDRESS, settings.hostAddress.trim())
            .putString(KEY_VPN_TUNNEL, settings.vpnTunnel.trim())
            .putString(KEY_443_TUNNEL, settings.vpn443Tunnel.trim())
            .putString(KEY_TCP_TUNNEL, settings.tcpTunnel.trim())
            .putString(KEY_WSTUNNEL_URL, settings.wstunnelUrl.trim())
            .apply()
    }

    override fun saveSecret(secret: String) {
        if (secret.isBlank()) {
            prefs.edit().remove(KEY_SECRET).apply()
            return
        }
        val cipher = Cipher.getInstance(CIPHER)
        cipher.init(Cipher.ENCRYPT_MODE, key())
        val sealed = cipher.iv + cipher.doFinal(secret.trim().toByteArray(Charsets.UTF_8))
        prefs.edit().putString(KEY_SECRET, Base64.encodeToString(sealed, Base64.NO_WRAP)).apply()
    }

    override var raisedTunnel: String?
        get() = prefs.getString(KEY_RAISED, null)
        set(value) = prefs.edit().putString(KEY_RAISED, value).apply()

    private fun key(): SecretKey {
        val store = KeyStore.getInstance(KEYSTORE).apply { load(null) }
        (store.getKey(KEY_ALIAS, null) as? SecretKey)?.let { return it }
        val spec = KeyGenParameterSpec.Builder(
            KEY_ALIAS,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .build()
        return KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE)
            .apply { init(spec) }
            .generateKey()
    }

    private companion object {
        const val KEYSTORE = "AndroidKeyStore"
        const val KEY_ALIAS = "archstreamer_connection"
        const val CIPHER = "AES/GCM/NoPadding"
        const val IV_BYTES = 12
        const val TAG_BITS = 128

        const val KEY_TYPE = "connection_type"
        const val KEY_HOST_ADDRESS = "connection_host_address"
        const val KEY_VPN_TUNNEL = "connection_tunnel_vpn"
        const val KEY_443_TUNNEL = "connection_tunnel_443"
        const val KEY_TCP_TUNNEL = "connection_tunnel_tcp"
        const val KEY_WSTUNNEL_URL = "connection_wstunnel_url"
        const val KEY_SECRET = "connection_wstunnel_secret"
        const val KEY_RAISED = "connection_raised_tunnel"
    }
}
