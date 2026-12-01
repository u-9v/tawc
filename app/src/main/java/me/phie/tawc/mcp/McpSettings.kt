package me.phie.tawc.mcp

import android.content.Context
import androidx.core.content.edit
import java.security.SecureRandom

/**
 * Persistent configuration for the in-app MCP server.
 *
 * Kept in its own SharedPreferences file (`tawc-mcp`) rather than
 * [me.phie.tawc.Settings] because the token is a credential: it should
 * not show up in the general settings dump that other code (and the
 * MCP `settings_get` tool) reads wholesale.
 *
 * The token is generated on first read, so a fresh install that never
 * enables the server has no secret on disk at all (enabling writes it).
 */
object McpSettings {
    private const val PREFS = "tawc-mcp"
    private const val KEY_ENABLED = "enabled"
    private const val KEY_PORT = "port"
    private const val KEY_TOKEN = "token"
    private const val KEY_ALLOW_LAN = "allow_lan"

    /** Default loopback port. Chosen outside the ephemeral range used by
     *  the app's other sockets and easy to `adb forward tcp:8765`. */
    const val DEFAULT_PORT = 8765

    fun prefs(context: Context) =
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    var enabled: Boolean
        get() = prefs(contextOf()).getBoolean(KEY_ENABLED, false)
        set(value) = prefs(contextOf()).edit { putBoolean(KEY_ENABLED, value) }

    /** 1..65535, edited from the MCP screen. */
    var port: Int
        get() = prefs(contextOf()).getInt(KEY_PORT, DEFAULT_PORT).coerceIn(1024, 65535)
        set(value) = prefs(contextOf()).edit { putInt(KEY_PORT, value.coerceIn(1024, 65535)) }

    /** When true the listener binds 0.0.0.0 (LAN access) instead of
     *  loopback. Token auth is mandatory either way. */
    var allowLan: Boolean
        get() = prefs(contextOf()).getBoolean(KEY_ALLOW_LAN, false)
        set(value) = prefs(contextOf()).edit { putBoolean(KEY_ALLOW_LAN, value) }

    /**
     * Bearer token. Created lazily with 24 random bytes (48 hex chars)
     * from [SecureRandom]; rotating invalidates existing clients.
     */
    fun token(context: Context): String {
        val p = prefs(context)
        val existing = p.getString(KEY_TOKEN, null)
        if (!existing.isNullOrBlank()) return existing
        val fresh = newToken()
        p.edit { putString(KEY_TOKEN, fresh) }
        return fresh
    }

    fun rotateToken(context: Context): String {
        val fresh = newToken()
        prefs(context).edit { putString(KEY_TOKEN, fresh) }
        return fresh
    }

    private fun newToken(): String {
        val bytes = ByteArray(24)
        SecureRandom().nextBytes(bytes)
        return bytes.joinToString("") { "%02x".format(it) }
    }

    // The API above is convenient but needs a Context; keep an
    // application context stashed by [init] so call sites inside the
    // server (which already hold one) can also use the property form.
    @Volatile private var appContext: Context? = null

    fun init(context: Context) {
        appContext = context.applicationContext
    }

    private fun contextOf(): Context =
        appContext ?: error("McpSettings.init() not called")
}
