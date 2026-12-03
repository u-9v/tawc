package me.phie.tawc.hotfix

import android.content.Context
import android.util.Log
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import java.util.regex.Pattern
import java.util.regex.PatternSyntaxException
import org.json.JSONArray
import org.json.JSONObject

/**
 * Runtime repair rules for the app, persisted **outside the APK**.
 *
 * Why this exists: every fix used to mean a new build. When a mirror
 * dies, a JSON endpoint starts answering 403, or a guest-side file
 * needs correcting before a command can run, the APK was the only
 * place to change — and the only way to change it was a full release.
 * A rule file in app storage lets an MCP client (an AI, a test script,
 * a human with `tawc_fs_write`) change behaviour of the *running*
 * install without touching source.
 *
 * Four rule types, deliberately small:
 *
 *  - [HotfixType.URL_REWRITE] — regex over a URL the app is about to
 *    fetch, replaced before the connection is made. This is how a
 *    blocked host is funnelled through a mirror that works from this
 *    device (e.g. `raw.githubusercontent.com` -> a proxy prefix).
 *  - [HotfixType.URL_STATIC] — regex over a URL; return a canned body
 *    instead of performing the request. For endpoints that cannot be
 *    reached at all but whose answer is known (a commit SHA, a small
 *    manifest).
 *  - [HotfixType.EXEC_PRE] / [HotfixType.EXEC_POST] — regex over a
 *    guest command; run a shell snippet around it. For repairs that
 *    live inside the rootfs (`apt` sources, DNS, locale) and must
 *    happen before the command that needs them.
 *
 * Boundaries this layer must not cross:
 *
 *  - It never bypasses integrity. A rewritten bootstrap URL is still
 *    checked against its SHA-256 or PGP signature by the installer, so
 *    a rule can point at a different mirror but cannot make tampered
 *    bytes acceptable.
 *  - It is not a scripting engine. Rules are data: a regex plus a
 *    replacement, a body, or a shell snippet. No app-side code is
 *    loaded, so a bad rule degrades behaviour, it does not execute
 *    arbitrary Java/Kotlin.
 *  - It fails open. No rules, an unreadable file, or a bad regex means
 *    the app behaves exactly as shipped.
 *
 * The file is hot-reloaded: [current] compares mtime and length on
 * every use, so an edit through `tawc_fs_write` takes effect on the
 * next URL fetch or command without restarting the app.
 */
enum class HotfixType(val key: String) {
    URL_REWRITE("url_rewrite"),
    URL_STATIC("url_static"),
    EXEC_PRE("exec_pre"),
    EXEC_POST("exec_post"),
    ;

    companion object {
        fun fromKey(key: String): HotfixType? = values().firstOrNull { it.key == key }

        fun keys(): List<String> = values().map { it.key }
    }
}

/**
 * One rule. [match] is a Java regex; depending on [type] the other
 * fields are required:
 *
 * | type          | required           | applied to            |
 * |---------------|--------------------|-----------------------|
 * | `url_rewrite` | `replace`          | every URL the app     |
 * |               |                    | fetches through the   |
 * |               |                    | hooked call sites     |
 * | `url_static`  | `body`             | same                  |
 * | `exec_pre`    | `script`           | `tawc_exec` commands  |
 * | `exec_post`   | `script`           | same                  |
 *
 * In `replace`, `$0`/`$1` refer to the whole match / a capture group,
 * exactly like [java.util.regex.Matcher.replaceAll]. A literal `$` has
 * to be written `\\$`.
 */
data class HotfixRule(
    val id: String,
    val type: HotfixType,
    val match: String,
    val replace: String? = null,
    val body: String? = null,
    val script: String? = null,
    val enabled: Boolean = true,
    val note: String? = null,
) {
    fun validate() {
        require(ID.matches(id)) {
            "id must match ${ID.pattern} (got '$id')"
        }
        try {
            Pattern.compile(match)
        } catch (e: PatternSyntaxException) {
            throw IllegalArgumentException("match is not a valid regex: ${e.description} at index ${e.index}")
        }
        when (type) {
            HotfixType.URL_REWRITE -> require(!replace.isNullOrEmpty()) {
                "url_rewrite needs 'replace' (use \$0 to keep the matched URL as a prefix, e.g. \"https://mirror/\$0\")"
            }
            HotfixType.URL_STATIC -> require(!body.isNullOrEmpty()) {
                "url_static needs 'body' (the response text to return instead of fetching)"
            }
            HotfixType.EXEC_PRE, HotfixType.EXEC_POST -> require(!script.isNullOrBlank()) {
                "${type.key} needs 'script' (a shell snippet run inside the rootfs)"
            }
        }
    }

    fun toJson(): JSONObject = JSONObject().apply {
        put("id", id)
        put("type", type.key)
        put("match", match)
        replace?.let { put("replace", it) }
        body?.let { put("body", it) }
        script?.let { put("script", it) }
        put("enabled", enabled)
        note?.let { put("note", it) }
    }

    /** A rule as the MCP tools report it, including why it may be ignored. */
    fun describe(hits: Long): JSONObject = toJson().put("hits", hits)

    companion object {
        private val ID = Regex("[a-z0-9][a-z0-9._-]{0,63}")

        fun fromJson(o: JSONObject): HotfixRule {
            val type = HotfixType.fromKey(o.optString("type"))
                ?: throw IllegalArgumentException("unknown type '${o.optString("type")}'")
            return HotfixRule(
                id = o.getString("id"),
                type = type,
                match = o.getString("match"),
                replace = o.optString("replace").ifEmpty { null },
                body = o.optString("body").ifEmpty { null },
                script = o.optString("script").ifEmpty { null },
                enabled = o.optBoolean("enabled", true),
                note = o.optString("note").ifEmpty { null },
            )
        }
    }
}

/**
 * Storage for the rule file: `<filesDir>/hotfix/rules.json`.
 *
 * The file is the contract — an MCP client can write it directly with
 * `tawc_fs_write` (`scope=app`, path `files/hotfix/rules.json`) and the
 * app picks it up on the next use, or go through `tawc_hotfix_set`,
 * which validates first. Both land in the same place.
 */
internal object HotfixStore {
    const val TAG = "tawc-hotfix"
    const val DIR = "hotfix"
    const val FILENAME = "rules.json"

    fun file(context: Context): File = File(File(context.filesDir, DIR), FILENAME)

    fun dir(context: Context): File = File(context.filesDir, DIR)

    /** Path shown to MCP clients, relative to the app data dir. */
    fun relativePath(): String = "files/$DIR/$FILENAME"

    /**
     * Parse the rule file. Unreadable file, bad JSON, or an individual
     * rule that fails [HotfixRule.validate] are logged and skipped —
     * one broken rule must not disable the rest, and must never make
     * the app refuse to install.
     */
    fun read(context: Context): List<HotfixRule> {
        val f = file(context)
        if (!f.isFile) return emptyList()
        val raw = try {
            f.readText()
        } catch (e: Exception) {
            Log.w(TAG, "cannot read ${f.path}: ${e.message}")
            return emptyList()
        }
        if (raw.isBlank()) return emptyList()
        val arr = try {
            JSONObject(raw).optJSONArray("rules") ?: JSONArray()
        } catch (e: Exception) {
            Log.w(TAG, "rules.json is not valid JSON: ${e.message}")
            return emptyList()
        }
        val out = ArrayList<HotfixRule>(arr.length())
        for (i in 0 until arr.length()) {
            val o = arr.optJSONObject(i) ?: continue
            val rule = try {
                HotfixRule.fromJson(o)
            } catch (e: Exception) {
                Log.w(TAG, "skipping rule #$i: ${e.message}")
                continue
            }
            val problem = runCatching { rule.validate() }.exceptionOrNull()
            if (problem != null) {
                Log.w(TAG, "skipping rule '${rule.id}': ${problem.message}")
                continue
            }
            out.add(rule)
        }
        return out
    }

    fun write(context: Context, rules: List<HotfixRule>) {
        val dir = dir(context)
        if (!dir.isDirectory && !dir.mkdirs()) {
            throw IllegalStateException("cannot create ${dir.path}")
        }
        val arr = JSONArray()
        rules.forEach { arr.put(it.toJson()) }
        val doc = JSONObject()
            .put("version", 1)
            .put("rules", arr)
        // Write-then-rename so a reader never sees a half-written file.
        val tmp = File(dir, "$FILENAME.tmp")
        tmp.writeText(doc.toString(2) + "\n")
        val target = file(context)
        if (!tmp.renameTo(target)) {
            target.delete()
            if (!tmp.renameTo(target)) {
                tmp.copyTo(target, overwrite = true)
                tmp.delete()
            }
        }
    }
}

/** One rule plus its compiled regex, so matching never recompiles. */
internal class CompiledRule(val rule: HotfixRule, val pattern: Pattern?)

/** Immutable view of the rule file at one point in time. */
internal class HotfixSnapshot(
    val path: String,
    val mtime: Long,
    val length: Long,
    val loadedAtMillis: Long,
    val rules: List<CompiledRule>,
) {
    companion object {
        val EMPTY = HotfixSnapshot("", 0L, 0L, 0L, emptyList())
    }
}

/**
 * Process-wide access to the runtime repair rules.
 *
 * [install] must be called from `Application.onCreate` so the rules are
 * available even when the MCP server is disabled — an install started
 * from the UI is fixed by the same rules as one started over MCP.
 */
object Hotfix {
    private const val TAG = HotfixStore.TAG

    @Volatile private var appContext: Context? = null
    @Volatile private var snapshot: HotfixSnapshot? = null

    private val hits = ConcurrentHashMap<String, AtomicLong>()

    fun install(context: Context) {
        appContext = context.applicationContext
        snapshot = null
    }

    /** Drop the snapshot; the next use re-reads the file. */
    fun invalidate() {
        snapshot = null
    }

    /**
     * Rewrite a URL through the enabled `url_rewrite` rules, in file
     * order. Each rule sees the previous rule's output, so chained
     * rewrites compose.
     */
    fun rewriteUrl(url: String): String {
        var out = url
        for (compiled in current().rules) {
            val rule = compiled.rule
            if (!rule.enabled || rule.type != HotfixType.URL_REWRITE) continue
            val pattern = compiled.pattern ?: continue
            val matcher = pattern.matcher(out)
            if (!matcher.find()) continue
            val replacement = rule.replace ?: continue
            val replaced = try {
                matcher.replaceAll(replacement)
            } catch (e: Exception) {
                Log.w(TAG, "url_rewrite '${rule.id}' failed: ${e.message}")
                continue
            }
            if (replaced == out) continue
            hit(rule.id)
            Log.i(TAG, "url_rewrite ${rule.id}: $out -> $replaced")
            out = replaced
        }
        return out
    }

    /**
     * A canned response for [url], when an enabled `url_static` rule
     * matches. Callers decide what a "body" means (text vs bytes); the
     * only current caller reads text.
     */
    fun staticBody(url: String): String? {
        for (compiled in current().rules) {
            val rule = compiled.rule
            if (!rule.enabled || rule.type != HotfixType.URL_STATIC) continue
            if (compiled.pattern?.matcher(url)?.find() != true) continue
            hit(rule.id)
            Log.i(TAG, "url_static ${rule.id}: served ${rule.body?.length ?: 0} chars for $url")
            return rule.body
        }
        return null
    }

    fun preExec(command: String): List<HotfixRule> = matchingExec(command, HotfixType.EXEC_PRE)

    fun postExec(command: String): List<HotfixRule> = matchingExec(command, HotfixType.EXEC_POST)

    /**
     * Wrap [command] with every enabled `exec_pre`/`exec_post` snippet
     * whose regex matches it. Returns [command] untouched when no rule
     * applies, so the common path is byte-identical to before.
     *
     * Shape of the wrapped command:
     *
     * ```
     * ( <pre…> ) ; ( <command> ) ; __tawc_rc=$? ; TAWC_EXIT=$__tawc_rc ; ( <post…> ) ; exit $__tawc_rc
     * ```
     *
     * The exit status of the user command is preserved: a failing
     * `post` snippet must not rewrite the result the caller sees. The
     * snippets run in the same rootfs and shell (`bash -lc`) as the
     * command itself.
     */
    fun wrapCommand(command: String): String {
        val pre = preExec(command)
        val post = postExec(command)
        if (pre.isEmpty() && post.isEmpty()) return command
        val sb = StringBuilder()
        if (pre.isNotEmpty()) {
            sb.append("( ")
            pre.forEach { hit(it.id); sb.append(it.script?.trim()).append("\n") }
            sb.append(") ; ")
        }
        sb.append("( ").append(command).append(" ) ; __tawc_rc=$? ; TAWC_EXIT=\$__tawc_rc")
        if (post.isNotEmpty()) {
            sb.append(" ; ( ")
            post.forEach { hit(it.id); sb.append(it.script?.trim()).append("\n") }
            sb.append(" )")
        }
        sb.append(" ; exit \$__tawc_rc")
        Log.i(TAG, "exec hooks: pre=${pre.size} post=${post.size}")
        return sb.toString()
    }

    /** Rules as the tools report them, with per-rule hit counts. */
    fun rules(): List<HotfixRule> = current().rules.map { it.rule }

    fun hitCount(id: String): Long = hits[id]?.get() ?: 0L

    fun status(): JSONObject {
        val snap = current()
        val counts = JSONObject()
        HotfixType.values().forEach { t ->
            counts.put(t.key, snap.rules.count { it.rule.type == t })
        }
        val hitJson = JSONObject()
        hits.entries.sortedBy { it.key }.forEach { hitJson.put(it.key, it.value.get()) }
        return JSONObject()
            .put("path", snap.path)
            .put("file_exists", snap.path.isNotEmpty() && File(snap.path).isFile)
            .put("mtime_ms", snap.mtime)
            .put("size", snap.length)
            .put("loaded_at_ms", snap.loadedAtMillis)
            .put("rules_total", snap.rules.size)
            .put("rules_enabled", snap.rules.count { it.rule.enabled })
            .put("rules_by_type", counts)
            .put("hits", hitJson)
    }

    // ------------------------------------------------------------ internals

    private fun matchingExec(command: String, type: HotfixType): List<HotfixRule> =
        current().rules.mapNotNull { compiled ->
            val rule = compiled.rule
            if (!rule.enabled || rule.type != type) return@mapNotNull null
            if (compiled.pattern?.matcher(command)?.find() == true) rule else null
        }

    private fun hit(id: String) {
        hits.computeIfAbsent(id) { AtomicLong() }.incrementAndGet()
    }

    /**
     * Snapshot of the rule file, re-read when mtime or size changed.
     * A `stat` per call is cheap next to the network request or process
     * spawn that follows it, and it means an edit through
     * `tawc_fs_write` is live immediately — no restart, no reload call.
     */
    private fun current(): HotfixSnapshot {
        val context = appContext ?: return HotfixSnapshot.EMPTY
        val file = HotfixStore.file(context)
        val mtime = file.lastModified()
        val length = if (file.isFile) file.length() else 0L
        val cached = snapshot
        if (cached != null && cached.mtime == mtime && cached.length == length) return cached
        synchronized(this) {
            val again = snapshot
            if (again != null && again.mtime == mtime && again.length == length) return again
            val rules = HotfixStore.read(context).map { rule ->
                CompiledRule(rule, runCatching { Pattern.compile(rule.match) }.getOrNull())
            }
            val fresh = HotfixSnapshot(file.path, mtime, length, System.currentTimeMillis(), rules)
            snapshot = fresh
            Log.i(TAG, "loaded ${rules.size} hotfix rule(s) from ${file.path}")
            return fresh
        }
    }
}
