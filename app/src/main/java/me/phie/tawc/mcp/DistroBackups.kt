package me.phie.tawc.mcp

import android.content.Context
import me.phie.tawc.install.Installation
import me.phie.tawc.install.distro.DistroRegistry
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * The managed archive store behind `tawc_backup` / `tawc_restore`.
 *
 * One directory holds `<name>.tawc.tar.zst` plus a `<name>.json`
 * sidecar. The sidecar is written only after the export job reports
 * DONE, so its presence is what separates a usable snapshot from a
 * half-written archive (process death, cancel, disk full): a listed
 * entry without one is flagged `complete: false` and `tawc_restore`
 * refuses it.
 *
 * The directory lives in the app's external files dir
 * (`Android/data/<pkg>/files/backups`) so `adb pull` reaches it
 * without all-files access, and falls back to the internal data dir
 * when external storage is unavailable. It is app-private, so these
 * snapshots do not survive an uninstall — use `tawc_export` with a
 * `path` for an archive the user keeps.
 */
internal class BackupStore(private val context: Context) {

    val dir: File
        get() {
            val base = context.getExternalFilesDir(null) ?: context.filesDir
            return File(base, DIR_NAME)
        }

    fun archive(name: String): File = File(dir, "$name$EXTENSION")

    fun sidecar(name: String): File = File(dir, "$name.json")

    fun validateName(name: String): String {
        if (!NAME_PATTERN.matches(name) || name.contains("..")) {
            throw ToolException(
                "invalid backup name '$name' (1-64 chars: letters, digits, '.', '_', '-'; " +
                    "must start alphanumeric)",
            )
        }
        return name
    }

    /** `<id>-<yyyyMMdd-HHmmss>`, e.g. `arch-20261202-143015`. */
    fun newName(id: String, nowMillis: Long = System.currentTimeMillis()): String =
        "$id-${SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date(nowMillis))}"

    fun writeMeta(name: String, inst: Installation, note: String?) {
        val file = archive(name)
        val o = JSONObject()
            .put("name", name)
            .put("archive", file.absolutePath)
            .put("bytes", file.length())
            .put("created_at_ms", System.currentTimeMillis())
            .put("id", inst.id)
            .put("label", DistroRegistry.displayLabel(inst))
            .put("distro", inst.distro)
            .put("arch", inst.arch)
            .put("method", inst.method)
        if (!note.isNullOrBlank()) o.put("note", note)
        sidecar(name).writeText(o.toString(2))
    }

    fun readMeta(name: String): JSONObject? = runCatching {
        val f = sidecar(name)
        if (f.isFile) JSONObject(f.readText()) else null
    }.getOrNull()

    /**
     * Newest first. An archive without a usable sidecar still shows up
     * (so a failed run is visible and deletable) with `complete: false`.
     * `bytes` is re-stat'ed, not trusted from the sidecar.
     */
    fun list(): JSONArray {
        val arr = JSONArray()
        val archives = dir.listFiles { f -> f.isFile && f.name.endsWith(EXTENSION) } ?: return arr
        archives.sortedByDescending { it.lastModified() }.forEach { file ->
            val name = file.name.removeSuffix(EXTENSION)
            val meta = readMeta(name)
            val o = JSONObject()
                .put("name", name)
                .put("archive", file.absolutePath)
                .put("bytes", file.length())
                .put("created_at_ms", file.lastModified())
                .put("complete", meta != null && meta.optLong("bytes", -1) == file.length())
            if (meta != null) {
                o.put("id", meta.optString("id"))
                o.put("label", meta.optString("label"))
                o.put("distro", meta.optString("distro"))
                o.put("arch", meta.optString("arch"))
                if (meta.has("note")) o.put("note", meta.optString("note"))
            }
            arr.put(o)
        }
        return arr
    }

    fun delete(name: String): Boolean {
        val a = runCatching { archive(name).delete() }.getOrDefault(false)
        runCatching { sidecar(name).delete() }
        return a
    }

    companion object {
        private const val DIR_NAME = "backups"
        const val EXTENSION = ".tawc.tar.zst"
        private val NAME_PATTERN = Regex("^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
    }
}
