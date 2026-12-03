package me.phie.tawc.mcp

import android.content.Context
import java.io.File
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import me.phie.tawc.hotfix.Hotfix
import me.phie.tawc.hotfix.HotfixRule
import me.phie.tawc.hotfix.HotfixStore
import me.phie.tawc.hotfix.HotfixType
import org.json.JSONArray
import org.json.JSONObject

/**
 * MCP handlers for the runtime repair layer. Kept out of `McpTools` so
 * that file stays a registry; the handlers here are the only writers of
 * the rule file other than `tawc_fs_write`.
 *
 * The intended loop for a client (AI or human) is:
 *
 *  1. something fails — `tawc_operation` tail, `tawc_probe_url`, logcat;
 *  2. `tawc_hotfix_test` with the failing URL/command to see which rule
 *     would match and what the result would be;
 *  3. `tawc_hotfix_set` to add or correct the rule;
 *  4. retry the operation — no rebuild, no restart, the running app
 *     picks the rule up on its next fetch/exec.
 */
object HotfixTools {

    // -------------------------------------------------------------- status

    fun status(context: Context): JSONObject = Hotfix.status()
        .put("rules_file", HotfixStore.relativePath())
        .put("types", JSONArray(HotfixType.keys()))
        .put(
            "note",
            "Rules live outside the APK and are hot-reloaded on mtime change. " +
                "A rewritten bootstrap URL is still checked against its SHA-256/PGP " +
                "signature, so a rule cannot make unverified bytes acceptable.",
        )

    fun list(context: Context, args: JSONObject): JSONObject {
        val typeFilter = args.str("type")?.let {
            HotfixType.fromKey(it) ?: throw ToolException(
                "unknown type '$it' (expected one of ${HotfixType.keys().joinToString(", ")})",
            )
        }
        val all = Hotfix.rules().filter { typeFilter == null || it.type == typeFilter }
        val arr = JSONArray()
        all.forEach { arr.put(it.describe(Hotfix.hitCount(it.id))) }
        return JSONObject()
            .put("path", HotfixStore.relativePath())
            .put("count", all.size)
            .put("rules", arr)
    }

    // ----------------------------------------------------------------- set

    fun set(context: Context, args: JSONObject): JSONObject {
        val id = args.str("id") ?: throw ToolException("id is required")
        val typeKey = args.str("type")
            ?: throw ToolException("type is required (one of ${HotfixType.keys().joinToString(", ")})")
        val type = HotfixType.fromKey(typeKey)
            ?: throw ToolException("unknown type '$typeKey' (expected one of ${HotfixType.keys().joinToString(", ")})")
        val match = args.str("match")
            ?: throw ToolException("match is required (a regex; anchor it with ^ and \$)")

        val rule = HotfixRule(
            id = id,
            type = type,
            match = match,
            replace = args.str("replace"),
            body = args.rawString("body"),
            script = args.rawString("script"),
            enabled = args.bool("enabled", true),
            note = args.str("note"),
        )
        try {
            rule.validate()
        } catch (e: IllegalArgumentException) {
            throw ToolException(e.message ?: "invalid rule")
        }

        val existing = HotfixStore.read(context).toMutableList()
        val index = existing.indexOfFirst { it.id == id }
        val replaced = index >= 0
        if (replaced) {
            existing[index] = rule
        } else {
            existing.add(rule)
        }
        HotfixStore.write(context, existing)
        Hotfix.invalidate()

        return JSONObject()
            .put("ok", true)
            .put("replaced", replaced)
            .put("rule", rule.toJson())
            .put("rules_total", existing.size)
            .put("path", HotfixStore.relativePath())
    }

    // -------------------------------------------------------------- delete

    fun delete(context: Context, args: JSONObject): JSONObject {
        val all = args.bool("all", false)
        val id = args.str("id")
        if (!all && id == null) throw ToolException("id is required (or all=true)")
        val existing = HotfixStore.read(context)
        val kept = if (all) emptyList() else existing.filterNot { it.id == id }
        val removed = existing.size - kept.size
        if (removed == 0 && !all) throw ToolException("no rule with id '$id'")
        HotfixStore.write(context, kept)
        Hotfix.invalidate()
        return JSONObject()
            .put("ok", true)
            .put("removed", removed)
            .put("rules_total", kept.size)
    }

    // ---------------------------------------------------------------- test

    /**
     * Dry run: report which rules match and what the app would actually
     * do, without touching the network or the rootfs. Cheaper and safer
     * than proving a rule by re-running a failed install.
     */
    fun test(context: Context, args: JSONObject): JSONObject {
        val url = args.str("url")
        val command = args.rawString("command")
        if (url == null && command == null) {
            throw ToolException("pass url and/or command to test")
        }
        val out = JSONObject().put("path", HotfixStore.relativePath())
        if (url != null) {
            if (!url.startsWith("http://") && !url.startsWith("https://")) {
                throw ToolException("url must be an http(s) URL")
            }
            val effective = Hotfix.rewriteUrl(url)
            val static = Hotfix.staticBody(url)
            out.put(
                "url",
                JSONObject()
                    .put("input", url)
                    .put("effective", effective)
                    .put("rewritten", effective != url)
                    .put("static_body_chars", static?.length ?: 0)
                    .put("matches", matchedIds(url, HotfixType.URL_REWRITE, HotfixType.URL_STATIC)),
            )
        }
        if (command != null) {
            val wrapped = Hotfix.wrapCommand(command)
            out.put(
                "command",
                JSONObject()
                    .put("input", command)
                    .put("wrapped", wrapped)
                    .put("changed", wrapped != command)
                    .put("matches", matchedIds(command, HotfixType.EXEC_PRE, HotfixType.EXEC_POST)),
            )
        }
        return out
    }

    // --------------------------------------------------------------- fetch

    /**
     * Download [url] from the app process into app storage, applying the
     * hotfix rewrites first.
     *
     * This is the escape hatch for the case the repair rules cannot
     * cover: when a bootstrap resolver is compiled to fetch a URL that
     * cannot be rewritten into something reachable, fetch the artefact
     * out of band and hand the local path to `tawc_import`, which
     * accepts a plain rootfs tarball as a custom distro.
     *
     * Returns the absolute path, byte count, SHA-256 and the HTTP status
     * so the caller can verify before importing. When [sha256] is given
     * and does not match, the file is deleted and the call fails — the
     * same fail-closed stance as the installer.
     */
    fun fetch(context: Context, args: JSONObject): JSONObject {
        val requested = args.str("url") ?: throw ToolException("url is required")
        if (!requested.startsWith("http://") && !requested.startsWith("https://")) {
            throw ToolException("url must be an http(s) URL")
        }
        val timeoutMs = args.long("timeout_ms", 600_000).coerceIn(1_000, 1_800_000)
        val expected = args.str("sha256")?.lowercase()
        if (expected != null && (expected.length != 64 || !expected.all { it.isDigit() || it in 'a'..'f' })) {
            throw ToolException("sha256 must be 64 hex characters")
        }
        val started = System.currentTimeMillis()
        val effective = Hotfix.rewriteUrl(requested)

        val dest = resolveDest(context, args, effective)
        dest.parentFile?.mkdirs()

        // A canned response counts as the fetch: write it verbatim.
        val static = Hotfix.staticBody(effective)
        if (static != null) {
            dest.writeText(static)
            val sha = sha256(dest)
            verify(expected, sha, dest)
            return JSONObject()
                .put("ok", true)
                .put("url", requested)
                .put("effective_url", effective)
                .put("served_by", "url_static")
                .put("path", dest.absolutePath)
                .put("bytes", dest.length())
                .put("sha256", sha)
                .put("duration_ms", System.currentTimeMillis() - started)
        }

        var conn: HttpURLConnection? = null
        try {
            val http = (URL(effective).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = true
                connectTimeout = 20_000
                readTimeout = timeoutMs.toInt()
                setRequestProperty("User-Agent", "TAWC-MCP/1.0")
                setRequestProperty("Accept", "*/*")
            }
            conn = http
            val code = http.responseCode
            val contentType = http.contentType ?: ""
            if (code !in 200..299) {
                val body = runCatching {
                    (http.errorStream ?: http.inputStream)?.use {
                        String(it.readBytes(), Charsets.UTF_8).take(400)
                    }
                }.getOrNull().orEmpty()
                throw ToolException("HTTP $code from $effective${if (body.isBlank()) "" else ": $body"}")
            }
            val digest = MessageDigest.getInstance("SHA-256")
            var bytes = 0L
            http.inputStream.use { input ->
                dest.outputStream().use { out ->
                    val buf = ByteArray(256 * 1024)
                    while (true) {
                        if (Thread.currentThread().isInterrupted) {
                            throw IOException("cancelled")
                        }
                        val n = input.read(buf)
                        if (n < 0) break
                        out.write(buf, 0, n)
                        digest.update(buf, 0, n)
                        bytes += n
                    }
                }
            }
            val sha = digest.digest().joinToString("") { "%02x".format(it) }
            verify(expected, sha, dest)
            return JSONObject()
                .put("ok", true)
                .put("url", requested)
                .put("effective_url", effective)
                .put("final_url", http.url.toString())
                .put("status", code)
                .put("content_type", contentType)
                .put("path", dest.absolutePath)
                .put("bytes", bytes)
                .put("sha256", sha)
                .put("duration_ms", System.currentTimeMillis() - started)
        } catch (e: ToolException) {
            dest.delete()
            throw e
        } catch (e: IOException) {
            dest.delete()
            throw ToolException("${e.javaClass.simpleName}: ${e.message ?: "fetch failed"}")
        } finally {
            conn?.disconnect()
        }
    }

    // ------------------------------------------------------------ internals

    private fun matchedIds(target: String, vararg types: HotfixType): JSONArray {
        val arr = JSONArray()
        Hotfix.rules().forEach { rule ->
            if (rule.type !in types) return@forEach
            val pattern = runCatching { Regex(rule.match) }.getOrNull() ?: return@forEach
            if (pattern.containsMatchIn(target)) {
                arr.put(
                    JSONObject()
                        .put("id", rule.id)
                        .put("type", rule.type.key)
                        .put("enabled", rule.enabled)
                        .put("hits", Hotfix.hitCount(rule.id)),
                )
            }
        }
        return arr
    }

    private fun resolveDest(context: Context, args: JSONObject, effectiveUrl: String): File {
        val explicit = args.str("dest")
        if (explicit != null) {
            val f = File(explicit)
            if (f.isAbsolute) return f
            return File(context.filesDir, explicit)
        }
        val name = effectiveUrl.substringBefore('#').substringBefore('?')
            .substringAfterLast('/')
            .ifBlank { "download.bin" }
            .replace(Regex("[^A-Za-z0-9._-]"), "_")
            .take(96)
        return File(File(context.filesDir, "fetch"), name)
    }

    private fun verify(expected: String?, actual: String, file: File) {
        if (expected == null) return
        if (expected != actual) {
            file.delete()
            throw ToolException("sha256 mismatch: expected $expected, got $actual (partial file deleted)")
        }
    }

    private fun sha256(file: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buf = ByteArray(256 * 1024)
            while (true) {
                val n = input.read(buf)
                if (n < 0) break
                digest.update(buf, 0, n)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    // org.json's optString trims nothing and turns null into "null" in
    // some paths; these keep multi-line scripts and JSON bodies intact.
    private fun JSONObject.str(name: String): String? =
        if (!has(name) || isNull(name)) null else get(name).toString().trim().ifEmpty { null }

    private fun JSONObject.rawString(name: String): String? =
        if (!has(name) || isNull(name)) null else get(name).toString().ifEmpty { null }

    private fun JSONObject.bool(name: String, default: Boolean): Boolean =
        if (has(name) && !isNull(name)) optBoolean(name, default) else default

    private fun JSONObject.long(name: String, default: Long): Long =
        if (has(name) && !isNull(name)) optLong(name, default) else default
}
