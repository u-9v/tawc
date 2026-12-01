package me.phie.tawc.mcp

import android.content.Context
import androidx.core.content.edit
import java.io.IOException
import me.phie.tawc.install.BootstrapFormat
import me.phie.tawc.install.BootstrapVerification
import me.phie.tawc.install.distro.BootstrapFlavor
import me.phie.tawc.install.distro.Distro
import me.phie.tawc.install.distro.DistroBootstrap
import me.phie.tawc.install.distro.TarballBootstrap
import org.json.JSONArray
import org.json.JSONObject

/**
 * User/AI-supplied replacement for a distro's bootstrap tarball.
 *
 * The install pipeline resolves a `TarballBootstrap` from the distro
 * implementation, which is compiled into the APK. When the upstream
 * mirror is decommissioned (the ALARM primary mirror has moved twice,
 * Debian's docker artifacts branch is force-pushed, …) the only
 * recovery used to be a new APK. An override lets the MCP server (or
 * the install screen, later) point a distro at a different mirror
 * without shipping a build, while keeping the same integrity gate:
 *
 *  - [sha256] pins the exact bytes the mirror must serve, or
 *  - [signatureUrl] names a detached OpenPGP signature checked against
 *    the key already shipped in the APK for that distro.
 *
 * A tarball whose integrity policy cannot be expressed (a distro with
 * no PGP key in the APK and no digest supplied) is refused rather than
 * installed unverified — the same fail-closed stance as
 * [me.phie.tawc.install.SignatureVerifier].
 *
 * Overrides are keyed by `(distro key, linux arch)` because Arch Linux
 * and Arch Linux ARM share the `"arch"` key but have different
 * tarballs. They are one-shot configuration: they persist until
 * cleared, and every future install of that distro uses them.
 */
data class BootstrapOverride(
    val distroKey: String,
    val linuxArch: String,
    val url: String,
    val signatureUrl: String? = null,
    val sha256: String? = null,
    val note: String? = null,
    val updatedAtMillis: Long = System.currentTimeMillis(),
) {
    fun key(): String = storageKey(distroKey, linuxArch)

    fun toJson(): JSONObject = JSONObject().apply {
        put("distro", distroKey)
        put("linux_arch", linuxArch)
        put("url", url)
        signatureUrl?.let { put("signature_url", it) }
        sha256?.let { put("sha256", it) }
        note?.let { put("note", it) }
        put("updated_at_ms", updatedAtMillis)
    }

    companion object {
        fun storageKey(distroKey: String, linuxArch: String) = "$distroKey/$linuxArch"

        fun fromJson(o: JSONObject): BootstrapOverride = BootstrapOverride(
            distroKey = o.getString("distro"),
            linuxArch = o.getString("linux_arch"),
            url = o.getString("url"),
            signatureUrl = o.optString("signature_url").ifBlank { null },
            sha256 = o.optString("sha256").ifBlank { null },
            note = o.optString("note").ifBlank { null },
            updatedAtMillis = o.optLong("updated_at_ms", System.currentTimeMillis()),
        )
    }
}

object BootstrapOverrides {
    private const val PREFS = "tawc-bootstrap-overrides"
    private const val KEY_OVERRIDES = "overrides"

    fun all(context: Context): List<BootstrapOverride> {
        val raw = prefs(context).getString(KEY_OVERRIDES, null) ?: return emptyList()
        return runCatching {
            val arr = JSONArray(raw)
            (0 until arr.length()).mapNotNull { i ->
                runCatching { BootstrapOverride.fromJson(arr.getJSONObject(i)) }.getOrNull()
            }
        }.getOrDefault(emptyList())
    }

    fun get(context: Context, distroKey: String, linuxArch: String): BootstrapOverride? =
        all(context).firstOrNull { it.distroKey == distroKey && it.linuxArch == linuxArch }

    fun set(context: Context, override: BootstrapOverride) {
        val next = all(context).filterNot { it.key() == override.key() } + override
        write(context, next)
    }

    fun clear(context: Context, distroKey: String, linuxArch: String) {
        write(context, all(context).filterNot { it.distroKey == distroKey && it.linuxArch == linuxArch })
    }

    fun clearAll(context: Context) {
        prefs(context).edit { remove(KEY_OVERRIDES) }
    }

    private fun write(context: Context, list: List<BootstrapOverride>) {
        val arr = JSONArray()
        list.forEach { arr.put(it.toJson()) }
        prefs(context).edit { putString(KEY_OVERRIDES, arr.toString()) }
    }

    private fun prefs(context: Context) =
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    /**
     * Substitutes [override] for [base] when one is configured for this
     * distro and flavor. Called from
     * [me.phie.tawc.install.Installer] right after the distro resolves
     * its own descriptor, so the log line lands before any download.
     */
    fun apply(
        context: Context,
        distro: Distro,
        flavor: BootstrapFlavor,
        base: DistroBootstrap,
        log: (String) -> Unit,
    ): DistroBootstrap {
        if (flavor != BootstrapFlavor.TARBALL) return base
        val override = get(context, distro.key, distro.linuxArch) ?: return base

        val format = formatFor(override.url)
            ?: throw IOException(
                "bootstrap override for ${distro.key}/${distro.linuxArch} has an " +
                    "unsupported archive extension: ${override.url} " +
                    "(expected .tar.gz, .tar.zst or .tar.xz)",
            )
        val baseTarball = base as? TarballBootstrap
        val verification = verificationFor(distro, baseTarball, override)
        val stripPrefix = baseTarball?.stripPrefix
        log(
            "[override] ${distro.key}/${distro.linuxArch}: bootstrap URL " +
                "${baseTarball?.url ?: "(none)"} -> ${override.url}",
        )
        return TarballBootstrap(
            url = override.url,
            format = format,
            stripPrefix = stripPrefix,
            verification = verification,
        )
    }

    private fun verificationFor(
        distro: Distro,
        base: TarballBootstrap?,
        override: BootstrapOverride,
    ): BootstrapVerification {
        val sha = override.sha256?.trim()?.lowercase()
        if (!sha.isNullOrEmpty()) {
            require(sha.length == 64 && sha.all { it.isDigit() || it in 'a'..'f' }) {
                "sha256 must be 64 lowercase hex characters, got '${override.sha256}'"
            }
            return BootstrapVerification.Sha256(sha)
        }
        val sig = override.signatureUrl?.trim()
        if (!sig.isNullOrEmpty()) {
            val keyResource = (base?.verification as? BootstrapVerification.Pgp)?.keyResource
                ?: throw IOException(
                    "signature_url was supplied for ${distro.key}, but this distro has no " +
                        "OpenPGP key shipped in the APK, so a detached signature cannot be " +
                        "verified. Supply sha256 instead.",
                )
            return BootstrapVerification.Pgp(signatureUrl = sig, keyResource = keyResource)
        }
        // No explicit policy: keep a PGP distro on PGP by assuming the
        // mirror follows upstream's `<tarball>.sig` convention. Digests
        // cannot be reused across mirrors (different bytes), so SHA-256
        // distros must name a digest explicitly.
        val pgp = base?.verification as? BootstrapVerification.Pgp
        if (pgp != null) {
            return BootstrapVerification.Pgp(signatureUrl = override.url + ".sig", keyResource = pgp.keyResource)
        }
        throw IOException(
            "bootstrap override for ${distro.key} needs sha256 (or signature_url) so the " +
                "tarball can still be verified; refusing to install unverified bytes.",
        )
    }

    private fun formatFor(url: String): BootstrapFormat? {
        val path = url.substringBefore('?').substringBefore('#').lowercase()
        return when {
            path.endsWith(".tar.zst") || path.endsWith(".tzst") -> BootstrapFormat.ZSTD
            path.endsWith(".tar.gz") || path.endsWith(".tgz") -> BootstrapFormat.GZIP
            path.endsWith(".tar.xz") || path.endsWith(".txz") -> BootstrapFormat.XZ
            // Plain `.tar` has no BootstrapFormat entry (the cache
            // filename is derived from the enum), and the downloader
            // would have to special-case it. Reject instead of guessing
            // — upstreams all publish a compressed bootstrap.
            else -> null
        }
    }
}
