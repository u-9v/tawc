package me.phie.tawc.mcp

import android.content.ContentValues
import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import android.system.Os
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.TimeUnit
import me.phie.tawc.GraphicsBackend
import me.phie.tawc.PointerEmulation
import me.phie.tawc.Settings
import me.phie.tawc.hotfix.Hotfix
import me.phie.tawc.hotfix.HotfixType
import me.phie.tawc.install.AllFilesAccess
import me.phie.tawc.install.BootstrapVerification
import me.phie.tawc.install.EnabledMethods
import me.phie.tawc.install.Installation
import me.phie.tawc.install.InstallationMethod
import me.phie.tawc.install.InstallationService
import me.phie.tawc.install.InstallationStore
import me.phie.tawc.install.JobStreams
import me.phie.tawc.install.TawcrootMethod
import me.phie.tawc.install.UserRootfsSession
import me.phie.tawc.install.distro.Distro
import me.phie.tawc.install.distro.DistroRegistry
import me.phie.tawc.install.distro.TarballBootstrap
import me.phie.tawc.launcher.EntryLauncher
import me.phie.tawc.launcher.LauncherEntry
import me.phie.tawc.ops.OperationsRegistry
import org.json.JSONArray
import org.json.JSONObject

/** Thrown by a tool handler for a user-visible failure (bad arguments,
 *  unknown install, …). The server turns it into `isError: true` with
 *  the message, without a stack trace. */
class ToolException(message: String) : Exception(message)

/**
 * The MCP tool surface: every operation the AI is allowed to perform
 * against TAWC. One entry per capability, each a thin adapter over the
 * app's existing in-process APIs — no tool reimplements install,
 * launch, or exec logic; they call the same entry points the UI and
 * the debug broker use.
 *
 * Naming: `tawc_<verb>[_<noun>]`, snake_case arguments. Results are
 * always JSON objects rendered as the tool's single text content
 * block, so an LLM client gets structured output without a second
 * protocol layer.
 *
 * Safety model: the HTTP server requires a bearer token (see
 * [McpSettings]) and binds loopback by default. Any tool that can
 * destroy data (`uninstall`, `fs_delete`) is reachable only through
 * that authenticated channel; there is no unauthenticated read path.
 */
class McpTools(private val context: Context) {
    private val store = InstallationStore(context)
    private val backupStore = BackupStore(context)
    private val finishedOps = java.util.concurrent.ConcurrentHashMap<String, JSONObject>()

    data class Tool(
        val name: String,
        val description: String,
        val schema: JSONObject,
        val handler: (JSONObject) -> JSONObject,
    )

    private val objectSchema = JSONObject().put("type", "object")

    val tools: List<Tool> = listOf(
        tool(
            "tawc_status",
            "Report TAWC build info, enabled install methods/graphics backends, " +
                "MCP listener state and installed environment count. Start here.",
        ) { status() },

        tool(
            "tawc_list_distros",
            "List Linux distros installable on this device, with the bootstrap " +
                "tarball URL, archive format, integrity policy and any active URL " +
                "override. Use this before installing to see which links need fixing.",
        ) { listDistros() },

        tool(
            "tawc_probe_url",
            "Fetch an HTTP(S) URL from the phone (HEAD, or a ranged GET when " +
                "check_body=true) and report status code, redirect target, size, " +
                "content type, TLS/network errors and the first bytes' magic number. " +
                "Use it to test a mirror before pointing an install at it.",
            schema(
                required = listOf("url"),
                props = JSONObject()
                    .put("url", prop("string", "URL to probe"))
                    .put("check_body", prop("boolean", "Do a ranged GET and inspect the first bytes instead of HEAD", default = false))
                    .put("timeout_ms", prop("integer", "Per-request timeout in milliseconds (default 15000)", default = 15000)),
            ),
        ) { probeUrl(it) },

        tool(
            "tawc_install",
            "Install a distro into a new slot. Long-running: returns an operation id " +
                "unless wait=true. Pass bootstrap_url (plus signature_url or sha256) " +
                "to override a dead upstream link; the override persists for future " +
                "installs until cleared with tawc_bootstrap_override_clear.",
            schema(
                required = listOf("id"),
                props = JSONObject()
                    .put("id", prop("string", "New installation id: ^[a-z0-9][a-z0-9_-]{0,31}$"))
                    .put("distro", prop("string", "Distro key from tawc_list_distros (default: host default)"))
                    .put("label", prop("string", "Display name (default: distro default label)"))
                    .put("method", prop("string", "Install method: tawcroot (default), proot, chroot", enumValues = listOf("tawcroot", "proot", "chroot")))
                    .put("bootstrap_url", prop("string", "Replacement bootstrap tarball URL (.tar.gz/.tar.zst/.tar.xz)"))
                    .put("signature_url", prop("string", "Detached OpenPGP signature URL for the replacement tarball"))
                    .put("sha256", prop("string", "SHA-256 (64 hex chars) of the replacement tarball"))
                    .put("mirror_proxy", prop("string", "Optional dev caching proxy base URL, e.g. http://127.0.0.1:8080/proxy/"))
                    .put("ando", prop("boolean", "Allow the rootfs to call Android commands via ando (default false)", default = false))
                    .put("wait", prop("boolean", "Block until the install reaches a terminal state (default false)", default = false))
                    .put("timeout_ms", prop("integer", "Wait timeout when wait=true (default 1800000)", default = 1800000)),
            ),
        ) { install(it) },

        tool(
            "tawc_uninstall",
            "Delete an installation and its rootfs. Long-running; pass wait=true to block.",
            schema(
                required = listOf("id"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("wait", prop("boolean", "Block until finished (default false)", default = false))
                    .put("timeout_ms", prop("integer", "Wait timeout when wait=true (default 900000)", default = 900000)),
            ),
        ) { uninstall(it) },

        tool(
            "tawc_export",
            "Export a READY tawcroot installation to a portable .tawc.tar.zst archive " +
                "(rootfs, tawcroot link store, launcher state and settings) that can be " +
                "restored on this or another phone with tawc_import. Running programs in " +
                "the distro are stopped first. Without `path` it writes to Download/TAWC/ " +
                "(directly with all-files access, otherwise through MediaStore, which " +
                "needs no permission). Refuses to overwrite, needs room for a compressed " +
                "copy. Long-running: returns an op id unless wait=true.",
            schema(
                required = listOf("id"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id to export"))
                    .put("path", prop("string", "Absolute target file, e.g. /sdcard/Download/arch.tawc.tar.zst (outside the app dirs needs all-files access)"))
                    .put("name", prop("string", "File name stem when `path` is omitted (default: <id>-<date>)"))
                    .put("wait", prop("boolean", "Block until the export reaches a terminal state (default false)", default = false))
                    .put("timeout_ms", prop("integer", "Wait timeout when wait=true (default 3600000)", default = 3600000)),
            ),
        ) { exportDistro(it) },

        tool(
            "tawc_import",
            "Import an export archive (or a plain Linux rootfs tarball, imported as a " +
                "custom distro) into a new, empty installation slot. Long-running: " +
                "returns an op id unless wait=true.",
            schema(
                required = listOf("archive"),
                props = JSONObject()
                    .put("archive", prop("string", "Absolute path or content:// URI readable by TAWC (e.g. one returned by tawc_export) of the .tawc.tar.zst / .tar.gz / .tar.zst / .tar.xz archive"))
                    .put("id", prop("string", "New installation id (default: derived from label or file name, made unique)"))
                    .put("label", prop("string", "Display name (default: the archive's own label)"))
                    .put("wait", prop("boolean", "Block until the import reaches a terminal state (default false)", default = false))
                    .put("timeout_ms", prop("integer", "Wait timeout when wait=true (default 1800000)", default = 1800000)),
            ),
        ) { importArchive(it) },

        tool(
            "tawc_backup",
            "Snapshot a READY tawcroot installation into the managed backup store " +
                "(Android/data/<pkg>/files/backups). Running programs are stopped first. " +
                "Shows up in tawc_backups_list and can be put back with tawc_restore; " +
                "for an archive the user keeps, use tawc_export instead. Long-running: " +
                "returns an op id unless wait=true.",
            schema(
                required = listOf("id"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id to back up"))
                    .put("name", prop("string", "Backup name / file stem (default: <id>-<date-time>)"))
                    .put("note", prop("string", "Free-form note stored with the backup"))
                    .put("wait", prop("boolean", "Block until the backup reaches a terminal state (default false)", default = false))
                    .put("timeout_ms", prop("integer", "Wait timeout when wait=true (default 3600000)", default = 3600000)),
            ),
        ) { backup(it) },

        tool(
            "tawc_backups_list",
            "List managed backups: name, size, creation time, source id/label/distro, " +
                "note, and whether the archive is complete (a failed or interrupted run " +
                "has no manifest).",
        ) { backupsList() },

        tool(
            "tawc_restore",
            "Restore a managed backup into a new installation slot, leaving the current " +
                "one untouched until the copy is READY. Blocks by default (recovery should " +
                "not be fire-and-forget). With replace=<id> the old installation is " +
                "uninstalled only after the restore succeeded. The new slot gets its own " +
                "id; use tawc_list_installations to see it.",
            schema(
                required = listOf("name"),
                props = JSONObject()
                    .put("name", prop("string", "Backup name from tawc_backups_list"))
                    .put("id", prop("string", "Id for the restored installation (default: derived, made unique)"))
                    .put("label", prop("string", "Display name (default: the backup's label)"))
                    .put("replace", prop("string", "Installation id to uninstall after a successful restore"))
                    .put("wait", prop("boolean", "Block until the restore finishes (default true)", default = true))
                    .put("timeout_ms", prop("integer", "Restore timeout when wait=true (default 3600000)", default = 3600000))
                    .put("uninstall_timeout_ms", prop("integer", "Timeout for the replace= uninstall (default 900000)", default = 900000)),
            ),
        ) { restore(it) },

        tool(
            "tawc_backup_delete",
            "Delete one managed backup (archive and manifest).",
            schema(
                listOf("name"),
                JSONObject().put("name", prop("string", "Backup name from tawc_backups_list")),
            ),
        ) { backupDelete(it) },

        tool(
            "tawc_list_installations",
            "List installed Linux environments with metadata (id, distro, arch, " +
                "method, state, source URL, label, ando/binds flags).",
        ) { listInstallations() },

        tool(
            "tawc_get_installation",
            "Full detail for one installation: metadata, rootfs path, size, " +
                "free disk space, and package-manager flavour.",
            schema(listOf("id"), JSONObject().put("id", prop("string", "Installation id"))),
        ) { getInstallation(it) },

        tool(
            "tawc_operation",
            "Snapshot a running operation (install/uninstall/exec) by its op id: " +
                "stage, message, percent and the tail of its log.",
            schema(listOf("op_id"), JSONObject().put("op_id", prop("string", "Operation id, e.g. install:arch"))),
        ) { operation(it) },

        tool(
            "tawc_exec",
            "Run a shell command inside an installed rootfs and return exit code, " +
                "stdout and stderr. This is the escape hatch for anything without a " +
                "dedicated tool (package manager, services, file edits via shell).",
            schema(
                required = listOf("id", "command"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("command", prop("string", "Command line, run with bash -lc inside the rootfs"))
                    .put("timeout_ms", prop("integer", "Timeout in milliseconds (default 120000, max 1800000)", default = 120000)),
            ),
        ) { execInside(it) },

        tool(
            "tawc_fs_list",
            "List a directory inside an installation's rootfs (or the app's data dir " +
                "with scope=app).",
            schema(
                required = listOf("path"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id (required when scope=rootfs)"))
                    .put("path", prop("string", "Absolute path inside the chosen root"))
                    .put("scope", prop("string", "rootfs (default) or app", enumValues = listOf("rootfs", "app")))
                    .put("recursive", prop("boolean", "List recursively (default false)", default = false)),
            ),
        ) { fsList(it) },

        tool(
            "tawc_fs_read",
            "Read a file inside an installation's rootfs (base64 for binaries).",
            schema(
                required = listOf("path"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("path", prop("string", "Absolute path inside the rootfs"))
                    .put("max_bytes", prop("integer", "Truncate after this many bytes (default 1048576)", default = 1048576))
                    .put("encoding", prop("string", "utf8 (default) or base64", enumValues = listOf("utf8", "base64"))),
            ),
        ) { fsRead(it) },

        tool(
            "tawc_fs_write",
            "Create or replace a file inside an installation's rootfs, with optional " +
                "append mode and POSIX mode bits (e.g. 493 = 0755).",
            schema(
                required = listOf("path", "content"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("path", prop("string", "Absolute path inside the rootfs"))
                    .put("content", prop("string", "File content (utf8 by default)"))
                    .put("encoding", prop("string", "utf8 (default) or base64", enumValues = listOf("utf8", "base64")))
                    .put("append", prop("boolean", "Append instead of truncate (default false)", default = false))
                    .put("mode", prop("integer", "chmod mode in decimal, e.g. 493 for 0755")),
            ),
        ) { fsWrite(it) },

        tool(
            "tawc_fs_mkdir",
            "Create a directory (and parents) inside a rootfs.",
            schema(
                required = listOf("path"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("path", prop("string", "Absolute directory path inside the rootfs")),
            ),
        ) { fsMkdir(it) },

        tool(
            "tawc_fs_delete",
            "Delete a file or directory inside a rootfs. Recursive only when " +
                "recursive=true; refuses to delete the rootfs itself.",
            schema(
                required = listOf("path"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("path", prop("string", "Absolute path inside the rootfs"))
                    .put("recursive", prop("boolean", "Delete a non-empty directory recursively (default false)", default = false)),
            ),
        ) { fsDelete(it) },

        tool(
            "tawc_mirror_get",
            "Show the package-manager mirror configuration of an installation " +
                "(pacman mirrorlist, apt deb822 source, or xbps repository).",
            schema(listOf("id"), JSONObject().put("id", prop("string", "Installation id"))),
        ) { mirrorGet(it) },

        tool(
            "tawc_mirror_set",
            "Replace the package mirror(s) of an installation and optionally refresh " +
                "the package index. Works for Arch/Manjaro (Server= lines), Debian " +
                "(URIs: in deb822 source) and Void (repository=).",
            schema(
                required = listOf("id", "servers"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("servers", JSONObject()
                        .put("type", "array")
                        .put("description", "Mirror base URLs, best first")
                        .put("items", JSONObject().put("type", "string")))
                    .put("server_template", prop(
                        "string",
                        "pacman only: per-mirror line template with {server} and literal " +
                            "\$repo / \$arch placeholders. Default follows the install's distro " +
                            "(ALARM {server}/\$arch/\$repo, Arch x86_64 {server}/\$repo/os/\$arch).",
                    ))
                    .put("refresh", prop("boolean", "Run the package index refresh after writing (default false)", default = false))
                    .put("timeout_ms", prop("integer", "Refresh timeout in milliseconds (default 180000)", default = 180000)),
            ),
        ) { mirrorSet(it) },

        tool(
            "tawc_pkg_install",
            "Install packages with the installation's native package manager " +
                "(pacman -S, apt-get install, or xbps-install).",
            schema(
                required = listOf("id", "packages"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("packages", JSONObject()
                        .put("type", "array")
                        .put("description", "Package names")
                        .put("items", JSONObject().put("type", "string")))
                    .put("timeout_ms", prop("integer", "Timeout in milliseconds (default 900000)", default = 900000)),
            ),
        ) { pkgInstall(it) },

        tool(
            "tawc_settings_get",
            "Read TAWC app settings (graphics backend, scales, Xwayland, pointer " +
                "emulation, open distro, remote-access config) plus the raw preference map.",
        ) { settingsGet() },

        tool(
            "tawc_settings_set",
            "Write a TAWC setting. Known keys are validated and written through " +
                "Settings; unknown keys are stored raw in tawc-settings with the given type.",
            schema(
                required = listOf("key", "value"),
                props = JSONObject()
                    .put("key", prop("string", "Setting key, e.g. graphics_backend, output_scale, xwayland"))
                    .put("value", prop("string", "New value (booleans/numbers accepted as text)"))
                    .put("type", prop("string", "For unknown keys: string, bool, int, float, long", enumValues = listOf("string", "bool", "int", "float", "long"))),
            ),
        ) { settingsSet(it) },

        tool(
            "tawc_apps_list",
            "List launchable Linux apps (scanned .desktop entries + shortcuts) for an installation.",
            schema(listOf("id"), JSONObject().put("id", prop("string", "Installation id"))),
        ) { appsList(it) },

        tool(
            "tawc_apps_launch",
            "Launch a Linux app entry by id. Terminal entries open a TAWC terminal " +
                "tab; GUI entries open a compositor window.",
            schema(
                required = listOf("id", "entry_id"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("entry_id", prop("string", "Launcher entry id (filename minus .desktop, or shortcut id)")),
            ),
        ) { appsLaunch(it) },

        tool(
            "tawc_apps_create",
            "Create a launcher entry by writing a .desktop file into the rootfs " +
                "(/usr/share/applications), then rescan.",
            schema(
                required = listOf("id", "name", "exec"),
                props = JSONObject()
                    .put("id", prop("string", "Installation id"))
                    .put("name", prop("string", "Display name"))
                    .put("exec", prop("string", "Exec line, e.g. lxterminal"))
                    .put("comment", prop("string", "Comment / description"))
                    .put("terminal", prop("boolean", "Run in a terminal tab (default false)", default = false))
                    .put("icon", prop("string", "Icon name or absolute path"))
                    .put("file_name", prop("string", "Desktop file stem (default: slug of name)")),
            ),
        ) { appsCreate(it) },

        tool(
            "tawc_processes",
            "List processes visible to the app (includes rootfs programs and the " +
                "compositor) as parsed ps output.",
            schema(
                props = JSONObject()
                    .put("filter", prop("string", "Only keep rows containing this substring")),
            ),
        ) { processes(it) },
        tool(
            "tawc_logcat",
            "Read recent logcat lines (debugging: install failures, compositor and " +
                "native crashes). Filters to the app's own TAWC tags by default.",
            schema(
                props = JSONObject()
                    .put("lines", prop("integer", "Max lines, newest last (default 200)", default = 200))
                    .put("tag", prop("string", "Single logcat tag to filter on (default: all tawc-* tags)")),
            ),
        ) { logcat(it) },

        tool(
            "tawc_kill_process",
            "Send a signal to a process owned by the app (default SIGTERM).",
            schema(
                required = listOf("pid"),
                props = JSONObject()
                    .put("pid", prop("integer", "Process id"))
                    .put("signal", prop("integer", "Signal number (default 15 = SIGTERM)", default = 15)),
            ),
        ) { killProcess(it) },

        tool(
            "tawc_bootstrap_overrides_list",
            "List configured bootstrap URL overrides (distro, arch, URL, integrity, note).",
        ) { overridesList() },

        tool(
            "tawc_bootstrap_override_set",
            "Persist a replacement bootstrap tarball URL for a distro so future " +
                "installs use it. Requires signature_url (PGP distros) or sha256.",
            schema(
                required = listOf("distro", "url"),
                props = JSONObject()
                    .put("distro", prop("string", "Distro key, e.g. arch"))
                    .put("url", prop("string", "Replacement .tar.gz/.tar.zst/.tar.xz URL"))
                    .put("signature_url", prop("string", "Detached OpenPGP signature URL"))
                    .put("sha256", prop("string", "SHA-256 of the tarball (64 hex chars)"))
                    .put("note", prop("string", "Why this override exists (kept for audit)")),
            ),
        ) { overrideSet(it) },

        tool(
            "tawc_bootstrap_override_clear",
            "Remove one bootstrap URL override (or all of them with all=true).",
            schema(
                props = JSONObject()
                    .put("distro", prop("string", "Distro key; omit with all=true to clear every override"))
                    .put("all", prop("boolean", "Clear every override (default false)", default = false)),
            ),
        ) { overrideClear(it) },

        // ------------------------------------------------- runtime hotfix
        // Rules that change the running app's behaviour without a
        // rebuild: URL rewrites/statics for fetches it would otherwise
        // fail, and shell snippets around guest commands. See
        // me.phie.tawc.hotfix.Hotfix.

        tool(
            "tawc_hotfix_status",
            "Show the runtime repair rule file (path, mtime, counts by type, hit " +
                "counters). Rules are hot-reloaded from app storage, so an edit takes " +
                "effect on the next fetch or command without a rebuild or restart.",
        ) { HotfixTools.status(context) },

        tool(
            "tawc_hotfix_list",
            "List runtime repair rules with their regex, payload and hit count.",
            schema(
                props = JSONObject()
                    .put(
                        "type",
                        prop(
                            "string",
                            "Filter by rule type",
                            enumValues = HotfixType.values().map { it.key },
                        ),
                    ),
            ),
        ) { HotfixTools.list(context, it) },

        tool(
            "tawc_hotfix_set",
            "Add or replace a runtime repair rule. Types: url_rewrite (regex over a " +
                "URL, needs replace; \$0 is the matched URL), url_static (regex over a " +
                "URL, needs body — returned instead of fetching), exec_pre / exec_post " +
                "(regex over a guest command, needs script — run inside the rootfs " +
                "before/after it). Use tawc_hotfix_test first. Rewrites never weaken " +
                "bootstrap integrity: the tarball is still checked against its " +
                "SHA-256/PGP signature.",
            schema(
                required = listOf("id", "type", "match"),
                props = JSONObject()
                    .put("id", prop("string", "Rule id, ^[a-z0-9][a-z0-9._-]{0,63}$"))
                    .put("type", prop("string", "Rule type", enumValues = HotfixType.values().map { it.key }))
                    .put("match", prop("string", "Java regex matched against the URL or command"))
                    .put("replace", prop("string", "url_rewrite: replacement; \$0 = whole match, \$1.. = groups"))
                    .put("body", prop("string", "url_static: response text to return instead of fetching"))
                    .put("script", prop("string", "exec_pre/exec_post: shell snippet run inside the rootfs"))
                    .put("note", prop("string", "Why the rule exists (kept in the file for audit)"))
                    .put("enabled", prop("boolean", "Disable without deleting (default true)", default = true)),
            ),
        ) { HotfixTools.set(context, it) },

        tool(
            "tawc_hotfix_delete",
            "Delete one runtime repair rule by id, or every rule with all=true.",
            schema(
                props = JSONObject()
                    .put("id", prop("string", "Rule id (omit with all=true)"))
                    .put("all", prop("boolean", "Delete every rule (default false)", default = false)),
            ),
        ) { HotfixTools.delete(context, it) },

        tool(
            "tawc_hotfix_test",
            "Dry-run the repair rules against a URL and/or a guest command: reports " +
                "which rules match and the exact effective URL or wrapped command. " +
                "No network, no exec — use it to prove a rule before retrying the " +
                "operation that failed.",
            schema(
                props = JSONObject()
                    .put("url", prop("string", "URL to run through url_rewrite/url_static"))
                    .put("command", prop("string", "Guest command to run through exec_pre/exec_post")),
            ),
        ) { HotfixTools.test(context, it) },

        tool(
            "tawc_fetch",
            "Download a URL from the app process into app storage, applying the runtime " +
                "repair rewrites first, and return the local path plus SHA-256. Use it " +
                "when a compiled-in resolver fetches an unreachable URL that no rewrite " +
                "can fix: fetch the artefact here, then hand the path to tawc_import " +
                "(a plain rootfs tarball imports as a custom distro).",
            schema(
                required = listOf("url"),
                props = JSONObject()
                    .put("url", prop("string", "http(s) URL to download"))
                    .put("dest", prop("string", "Absolute path, or a path under filesDir (default fetch/<name>)"))
                    .put("sha256", prop("string", "Expected SHA-256; a mismatch deletes the file and fails"))
                    .put("timeout_ms", prop("integer", "Read timeout in ms (default 600000)", default = 600000)),
            ),
        ) { HotfixTools.fetch(context, it) },
    )

    private fun tool(
        name: String,
        description: String,
        schema: JSONObject = objectSchema,
        handler: (JSONObject) -> JSONObject,
    ) = Tool(name, description, schema, handler)

    fun listJson(): JSONArray {
        val arr = JSONArray()
        tools.forEach {
            arr.put(
                JSONObject()
                    .put("name", it.name)
                    .put("description", it.description)
                    .put("inputSchema", it.schema),
            )
        }
        return arr
    }

    fun call(name: String, args: JSONObject): JSONObject {
        val t = tools.firstOrNull { it.name == name }
            ?: throw ToolException("unknown tool '$name'")
        return t.handler(args)
    }

    // ---------------------------------------------------------------- status

    private fun status(): JSONObject {
        val pkg = context.packageManager.getPackageInfo(context.packageName, 0)
        return JSONObject()
            .put("app", "TAWC")
            .put("package", context.packageName)
            .put("version_name", pkg.versionName ?: "")
            .put("version_code", pkg.longVersionCode)
            .put("android_sdk", Build.VERSION.SDK_INT)
            .put("device", "${Build.MANUFACTURER} ${Build.MODEL}")
            .put("abis", JSONArray(Build.SUPPORTED_ABIS.toList()))
            .put(
                "install_methods",
                JSONObject()
                    .put("tawcroot", EnabledMethods.tawcroot)
                    .put("proot", EnabledMethods.proot)
                    .put("chroot", EnabledMethods.chroot),
            )
            .put(
                "mcp",
                JSONObject()
                    .put("enabled", McpSettings.enabled)
                    .put("port", McpSettings.port)
                    .put("allow_lan", McpSettings.allowLan)
                    .put("listening", McpRuntime.isRunning())
                    .put("address", McpRuntime.address() ?: ""),
            )
            .put("installations", store.list().size)
            .put("backups", backupStore.list().length())
            .put("bootstrap_overrides", BootstrapOverrides.all(context).size)
    }

    // ---------------------------------------------------------------- distros

    private fun listDistros(): JSONObject {
        val arr = JSONArray()
        DistroRegistry.availableForHost().forEach { d ->
            arr.put(distroJson(d))
        }
        return JSONObject()
            .put("host_abi", Build.SUPPORTED_ABIS.firstOrNull() ?: "")
            .put("default", DistroRegistry.defaultForHost()?.key ?: "")
            .put("distros", arr)
    }

    private fun distroJson(d: Distro): JSONObject {
        val o = JSONObject()
            .put("key", d.key)
            .put("name", d.displayName)
            .put("supported", d.supported)
            .put("default_label", d.defaultLabel)
            .put("linux_arch", d.linuxArch)
            .put("android_abi", d.androidAbi)
        val b = d.bootstrap
        o.put("bootstrap_url", b.url)
        o.put("format", b.format.ext)
        o.put("strip_prefix", b.stripPrefix ?: "")
        when (val v = b.verification) {
            is BootstrapVerification.Pgp -> o.put(
                "verification",
                JSONObject().put("type", "pgp").put("signature_url", v.signatureUrl).put("key", v.keyResource),
            )
            is BootstrapVerification.Sha256 -> o.put(
                "verification",
                JSONObject().put("type", "sha256").put("sha256", v.expectedHex),
            )
            BootstrapVerification.ResolvedAtInstallTime -> o.put(
                "verification",
                JSONObject().put("type", "resolved_at_install_time"),
            )
        }
        BootstrapOverrides.get(context, d.key, d.linuxArch)?.let { o.put("override", it.toJson()) }
        return o
    }

    // ------------------------------------------------------------- install

    private fun install(args: JSONObject): JSONObject {
        val id = args.requireId()
        val distroKey = args.str("distro")
        val distro = if (distroKey != null) {
            DistroRegistry.forKey(distroKey)
                ?: throw ToolException(
                    "unknown or non-installable distro '$distroKey' on this ABI; see tawc_list_distros",
                )
        } else {
            DistroRegistry.defaultForHost() ?: throw ToolException("no distro can be installed on this ABI")
        }

        val methodKey = args.str("method")?.also { key ->
            if (InstallationMethod.forKey(context, key) == null) {
                throw ToolException("install method '$key' is not available in this build")
            }
        }
        val bootstrapUrl = args.str("bootstrap_url")
        if (bootstrapUrl != null) {
            requireHttpUrl(bootstrapUrl, "bootstrap_url")
            val sig = args.str("signature_url")?.also { requireHttpUrl(it, "signature_url") }
            val sha = args.str("sha256")
            if (sha != null && (sha.length != 64 || !sha.all { it.isDigit() || it in 'a'..'f' || it in 'A'..'F' })) {
                throw ToolException("sha256 must be 64 hex characters")
            }
            BootstrapOverrides.set(
                context,
                BootstrapOverride(
                    distroKey = distro.key,
                    linuxArch = distro.linuxArch,
                    url = bootstrapUrl,
                    signatureUrl = sig,
                    sha256 = sha?.lowercase(),
                    note = args.str("note") ?: "set by tawc_install",
                ),
            )
        }

        val opId = "install:$id"
        InstallationService.startInstall(
            context = context,
            id = id,
            methodKey = methodKey,
            distroKey = distro.key,
            label = args.str("label"),
            mirrorProxyUrl = args.str("mirror_proxy"),
            externalBindsJson = null,
            andoEnabled = args.bool("ando", false),
            bootstrapFlavorId = null,
        )
        val base = JSONObject()
            .put("started", true)
            .put("op_id", opId)
            .put("id", id)
            .put("distro", distro.key)
            .put("distro_name", distro.displayName)
            .put("bootstrap_url", bootstrapUrl ?: distro.bootstrap.url)
        if (!args.bool("wait", false)) {
            return base.put("hint", "Poll tawc_operation with op_id, or call tawc_get_installation.")
        }
        return merge(base, awaitOperation(opId, args.long("timeout_ms", 1_800_000L)))
    }

    private fun uninstall(args: JSONObject): JSONObject {
        val id = args.requireId()
        val opId = "uninstall:$id"
        InstallationService.startUninstall(context, id)
        val base = JSONObject().put("started", true).put("op_id", opId).put("id", id)
        if (!args.bool("wait", false)) return base
        return merge(base, awaitOperation(opId, args.long("timeout_ms", 900_000L)))
    }

    // ------------------------------------------------------ backup / export

    /**
     * `tawc_export` and `tawc_backup` share everything but the target
     * and the record keeping: the service quiesces the distro, walks
     * the host install dir (never through symlinks, so bind sources
     * stay out) and writes a framed [me.phie.tawc.install.DistroArchive]
     * to the stream we hand over through [JobStreams].
     */
    private fun exportDistro(args: JSONObject): JSONObject {
        val inst = exportable(args.requireId())
        val stem = args.str("name")?.let { backupStore.validateName(it) } ?: backupStore.newName(inst.id)
        val explicitPath = args.str("path")
        val target = when {
            explicitPath != null -> {
                val file = resolveExportPath(explicitPath)
                ExportTarget(file.absolutePath, isUserVisible(file), file = file)
            }
            // Direct file is simpler and keeps the exact name; it needs
            // all-files access, which the binds feature already asks
            // for. Without it, contribute through MediaStore instead of
            // dropping into an app-private dir the user cannot browse.
            AllFilesAccess.granted() -> {
                val file = File(
                    Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS),
                    "TAWC/$stem${BackupStore.EXTENSION}",
                )
                ExportTarget(file.absolutePath, true, file = file)
            }
            else -> createMediaTarget(stem) ?: run {
                val file = backupStore.archive(stem)
                ExportTarget(file.absolutePath, false, file = file)
            }
        }
        val opId = startExportJob(inst, target)
        val base = JSONObject()
            .put("started", true)
            .put("op_id", opId)
            .put("id", inst.id)
            .put("archive", target.location)
            .put("user_visible", target.userVisible)
        if (target.uri != null) base.put("content_uri", target.uri.toString())
        if (!args.bool("wait", false)) {
            watchExport(opId, target, inst, null)
            return base.put(
                "hint",
                "Poll tawc_operation with op_id; the file is only complete when it reports success.",
            )
        }
        return merge(base, finishExport(opId, target, args.long("timeout_ms", 3_600_000), inst, null))
    }

    private fun backup(args: JSONObject): JSONObject {
        val inst = exportable(args.requireId())
        val name = args.str("name")?.let { backupStore.validateName(it) } ?: backupStore.newName(inst.id)
        val file = backupStore.archive(name)
        if (file.exists()) throw ToolException("backup '$name' already exists; pick another name")
        val note = args.str("note")
        val target = ExportTarget(file.absolutePath, false, file = file)
        val opId = startExportJob(inst, target)
        val base = JSONObject()
            .put("started", true)
            .put("op_id", opId)
            .put("name", name)
            .put("id", inst.id)
            .put("archive", file.absolutePath)
        if (!args.bool("wait", false)) {
            watchExport(opId, target, inst, note)
            return base.put(
                "hint",
                "Poll tawc_operation with op_id; the backup appears in tawc_backups_list once it succeeds.",
            )
        }
        return merge(base, finishExport(opId, target, args.long("timeout_ms", 3_600_000), inst, note))
    }

    private fun backupsList(): JSONObject = JSONObject()
        .put("dir", backupStore.dir.absolutePath)
        .put("backups", backupStore.list())

    private fun backupDelete(args: JSONObject): JSONObject {
        val name = backupStore.validateName(args.str("name") ?: throw ToolException("name is required"))
        return JSONObject().put("name", name).put("deleted", backupStore.delete(name))
    }

    private fun restore(args: JSONObject): JSONObject {
        val name = backupStore.validateName(args.str("name") ?: throw ToolException("name is required"))
        val archive = backupStore.archive(name)
        if (!archive.isFile) throw ToolException("no backup '$name' (see tawc_backups_list)")
        val meta = backupStore.readMeta(name)
            ?: throw ToolException("backup '$name' has no manifest: it never finished (delete it with tawc_backup_delete)")
        val expected = meta.optLong("bytes", -1L)
        if (expected < 0 || expected != archive.length()) {
            throw ToolException("backup '$name' is truncated (${archive.length()} of $expected bytes)")
        }

        val label = args.str("label") ?: meta.optString("label").takeIf { it.isNotBlank() }
        val requestedId = args.str("id")
        val id = requestedId?.also { requireValidId(it) }
            ?: uniqueId(Installation.slugifyLabel(label ?: name) ?: "restore")
        if (store.installationDir(id).exists()) {
            throw ToolException("installation '$id' already exists; pass another id")
        }
        val replace = args.str("replace")?.also {
            requireValidId(it)
            if (store.load(it) == null) throw ToolException("no installation '$it' to replace")
        }
        val wait = args.bool("wait", true)
        if (replace != null && !wait) {
            throw ToolException("replace needs wait=true so the old install is removed only after a successful restore")
        }

        val opId = startImportJob(id, label, archive.absolutePath)
        val base = JSONObject()
            .put("started", true)
            .put("op_id", opId)
            .put("id", id)
            .put("label", label ?: "")
            .put("restored_from", name)
        if (replace != null) base.put("replace", replace)
        if (!wait) return base.put("hint", "Poll tawc_operation with op_id.")

        val result = merge(base, awaitOperation(opId, args.long("timeout_ms", 3_600_000)))
        if (!result.optBoolean("success")) return result
        if (replace != null) {
            InstallationService.startUninstall(context, replace)
            result.put(
                "replaced",
                JSONObject()
                    .put("id", replace)
                    .put(
                        "uninstall",
                        awaitOperation("uninstall:$replace", args.long("uninstall_timeout_ms", 900_000)),
                    ),
            )
        }
        return result
    }

    private fun importArchive(args: JSONObject): JSONObject {
        val spec = args.str("archive")
            ?: throw ToolException("archive is required (absolute path or content:// URI)")
        val label = args.str("label")
        val requestedId = args.str("id")
        val id = requestedId?.also { requireValidId(it) } ?: uniqueId(deriveImportBase(label, spec))
        if (store.installationDir(id).exists()) {
            throw ToolException("installation '$id' already exists; pass another id")
        }
        val opId = startImportJob(id, label, spec)
        val base = JSONObject().put("started", true).put("op_id", opId).put("id", id)
        if (!args.bool("wait", false)) {
            return base.put("hint", "Poll tawc_operation with op_id, or call tawc_get_installation.")
        }
        return merge(base, awaitOperation(opId, args.long("timeout_ms", 1_800_000)))
    }

    private fun exportable(id: String): Installation {
        val inst = store.load(id) ?: throw ToolException("no installation '$id'")
        if (inst.state != Installation.State.READY) {
            throw ToolException("installation '$id' is ${inst.state.name.lowercase()}, not ready")
        }
        if (inst.method != TawcrootMethod.KEY) {
            throw ToolException("only tawcroot installations can be exported (method: ${inst.method})")
        }
        return inst
    }

    /**
     * Where an export is written: a plain file (managed dir, all-files
     * path) or a MediaStore Downloads row. The latter needs no storage
     * permission and is visible in the Files app, but lives in a
     * pending state until the export succeeds, so a cancellation or
     * crash never surfaces a truncated archive to the user.
     */
    private data class ExportTarget(
        val location: String,
        val userVisible: Boolean,
        val file: File? = null,
        val uri: Uri? = null,
    )

    /** [InstallationService] owns the job; we only own the byte sink. */
    private fun startExportJob(inst: Installation, target: ExportTarget): String {
        val uri = target.uri
        if (uri != null) {
            return try {
                InstallationService.startExport(context, inst.id, uri, null, false)
                "export:${inst.id}"
            } catch (t: Throwable) {
                deleteTarget(target)
                throw startFailure("export", t)
            }
        }
        val file = target.file ?: throw ToolException("internal error: export target has neither a path nor a URI")
        val parent = file.parentFile
            ?: throw ToolException("target has no parent directory: ${file.absolutePath}")
        if (!parent.isDirectory && !parent.mkdirs()) {
            throw ToolException("cannot create ${parent.absolutePath}" + allFilesHint())
        }
        if (file.exists()) {
            throw ToolException("refusing to overwrite ${file.absolutePath}; pick another name or delete it first")
        }
        val out = try {
            FileOutputStream(file)
        } catch (t: Throwable) {
            throw ToolException("cannot write ${file.absolutePath}: ${t.message ?: t.javaClass.simpleName}" + allFilesHint())
        }
        val token = JobStreams.put(out)
        return try {
            InstallationService.startExport(context, inst.id, null, token, false)
            "export:${inst.id}"
        } catch (t: Throwable) {
            runCatching { out.close() }
            deleteTarget(target)
            throw startFailure("export", t)
        }
    }

    private fun createMediaTarget(stem: String): ExportTarget? {
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, "$stem${BackupStore.EXTENSION}")
            put(MediaStore.MediaColumns.MIME_TYPE, "application/zstd")
            put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/TAWC")
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        val uri = runCatching {
            context.contentResolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
        }.getOrNull() ?: return null
        return ExportTarget(uri.toString(), true, uri = uri)
    }

    private fun publishTarget(target: ExportTarget, inst: Installation, note: String?) {
        target.file?.let { recordIfManaged(it, inst, note) }
        target.uri?.let { uri ->
            runCatching {
                context.contentResolver.update(
                    uri,
                    ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) },
                    null,
                    null,
                )
            }
        }
    }

    private fun deleteTarget(target: ExportTarget) {
        target.file?.let { runCatching { it.delete() } }
        target.uri?.let { uri -> runCatching { context.contentResolver.delete(uri, null, null) } }
    }

    private fun startImportJob(id: String, label: String?, spec: String): String {
        val opId = "import:$id"
        if (spec.startsWith("content://")) {
            val uri = runCatching { Uri.parse(spec) }.getOrNull()
                ?: throw ToolException("bad archive URI: $spec")
            try {
                InstallationService.startImport(context, id, label, uri, null)
            } catch (t: Throwable) {
                throw startFailure("import", t)
            }
            return opId
        }
        val file = resolveArchiveFile(spec)
        if (!file.isFile) throw ToolException("archive not found: ${file.absolutePath}")
        if (!file.canRead()) {
            throw ToolException("archive is not readable: ${file.absolutePath}" + allFilesHint())
        }
        val input = try {
            FileInputStream(file)
        } catch (t: Throwable) {
            throw ToolException("cannot open ${file.absolutePath}: ${t.message ?: t.javaClass.simpleName}")
        }
        val token = JobStreams.put(input)
        try {
            InstallationService.startImport(context, id, label, null, token)
        } catch (t: Throwable) {
            runCatching { input.close() }
            throw startFailure("import", t)
        }
        return opId
    }

    private fun startFailure(what: String, t: Throwable): ToolException {
        val fgs = t.javaClass.simpleName.contains("ForegroundServiceStartNotAllowed")
        val hint = if (fgs) " — Android only allows this while TAWC is in the foreground; open it and retry" else ""
        return ToolException("could not start the $what: ${t.message ?: t.javaClass.simpleName}$hint")
    }

    private fun finishExport(
        opId: String,
        target: ExportTarget,
        timeoutMs: Long,
        inst: Installation,
        note: String?,
    ): JSONObject {
        val result = awaitOperation(opId, timeoutMs)
        if (result.optBoolean("success")) publishTarget(target, inst, note) else deleteTarget(target)
        return result
    }

    /**
     * Detached completion handling for a non-blocking export: publishes
     * the archive (and writes the backup manifest when it landed in the
     * managed dir) on DONE, removes the partial target otherwise. The
     * operation registry drops terminal ops, so nothing else gets a
     * chance to do this.
     */
    private fun watchExport(opId: String, target: ExportTarget, inst: Installation, note: String?) {
        Thread({
            val result = awaitOperation(opId, 6 * 60 * 60 * 1000L)
            if (result.optBoolean("success")) publishTarget(target, inst, note) else deleteTarget(target)
        }, "tawc-mcp-export-watch").apply { isDaemon = true }.start()
    }

    /** A `tawc_export` that landed in the managed dir gets a manifest too. */
    private fun recordIfManaged(target: File, inst: Installation, note: String?) {
        if (target.parentFile?.canonicalFile != backupStore.dir.canonicalFile) return
        val name = target.name.removeSuffix(BackupStore.EXTENSION)
        if (runCatching { backupStore.validateName(name) }.isFailure) return
        runCatching { backupStore.writeMeta(name, inst, note) }
    }

    private fun resolveExportPath(raw: String): File {
        val file = File(raw)
        if (!file.isAbsolute) {
            throw ToolException("path must be absolute, e.g. /sdcard/Download/$raw")
        }
        val parent = file.parentFile ?: throw ToolException("path has no parent directory: $raw")
        if (!parent.isDirectory && !parent.mkdirs()) {
            throw ToolException("cannot create ${parent.absolutePath}" + allFilesHint())
        }
        if (!parent.canWrite()) {
            throw ToolException("not writable: ${parent.absolutePath}" + allFilesHint())
        }
        if (file.isDirectory) throw ToolException("path is a directory: $raw")
        return file
    }

    private fun resolveArchiveFile(spec: String): File {
        val file = File(spec)
        return if (file.isAbsolute) file else File(backupStore.dir, spec)
    }

    private fun deriveImportBase(label: String?, spec: String): String {
        label?.let { Installation.slugifyLabel(it) }?.let { return it }
        val fileName = if (spec.startsWith("content://")) {
            runCatching { Uri.parse(spec).lastPathSegment }.getOrNull() ?: "import"
        } else {
            File(spec).name
        }
        val stem = fileName
            .removeSuffix(".tawc.tar.zst")
            .removeSuffix(".tar.zst")
            .removeSuffix(".tar.gz")
            .removeSuffix(".tar.xz")
            .removeSuffix(".tgz")
        return Installation.slugifyLabel(stem) ?: "import"
    }

    /** [base] if free, else `<base>-2`, `<base>-3`, … within the 32-char id limit. */
    private fun uniqueId(base: String): String {
        val trimmed = base.take(32).trimEnd('-', '_').ifEmpty { "import" }
        if (!store.installationDir(trimmed).exists()) return trimmed
        for (n in 2..999) {
            val suffix = "-$n"
            val candidate = trimmed.take(32 - suffix.length).trimEnd('-', '_') + suffix
            if (!store.installationDir(candidate).exists()) return candidate
        }
        throw ToolException("could not find a free installation id based on '$base'")
    }

    private fun requireValidId(id: String) {
        if (!Installation.isValidId(id)) {
            throw ToolException("invalid id '$id' (allowed: ^[a-z0-9][a-z0-9_-]{0,31}$)")
        }
    }

    private fun allFilesHint(): String =
        if (AllFilesAccess.granted()) {
            ""
        } else {
            " (grant All files access, or use the app backup dir ${backupStore.dir.absolutePath})"
        }

    private fun isUserVisible(file: File): Boolean {
        val path = file.absolutePath
        return path.startsWith(Environment.getExternalStorageDirectory().absolutePath) &&
            !path.contains("/Android/data/")
    }

    private fun awaitOperation(opId: String, timeoutMs: Long): JSONObject {
        val deadline = System.currentTimeMillis() + timeoutMs.coerceIn(1_000, 7_200_000)
        var op = OperationsRegistry.get(opId)
        // startInstall hands off through startForegroundService, so the
        // registry entry appears asynchronously; also covers a fast
        // rejection, whose transient op lives for ~2s only.
        val appearDeadline = System.currentTimeMillis() + 10_000
        while (op == null && System.currentTimeMillis() < appearDeadline) {
            Thread.sleep(150)
            op = OperationsRegistry.get(opId)
        }
        if (op == null) {
            return remember(opId, JSONObject()
                .put("op_id", opId)
                .put("finished", true)
                .put("success", false)
                .put("error", "operation '$opId' never appeared (rejected before start?)"))
        }
        // The registry drops a terminal op immediately, and a 400 ms
        // poll can miss the DONE -> unregister window. Keep the last
        // Operation reference: its StateFlow retains the terminal
        // stage after the registry forgets the id (the log screen
        // relies on the same thing).
        var last: me.phie.tawc.ops.Operation = op
        var logTail: List<String> = emptyList()
        var stage = me.phie.tawc.ops.OperationStage.IDLE
        var message = ""
        while (true) {
            val current = OperationsRegistry.get(opId)
            if (current != null) last = current
            val source = current ?: last
            logTail = source.log.replayCache
            stage = source.progress.value.stage
            message = source.progress.value.message
            if (stage.isTerminal) {
                return remember(opId, JSONObject()
                    .put("op_id", opId)
                    .put("finished", true)
                    .put("success", stage == me.phie.tawc.ops.OperationStage.DONE)
                    .put("stage", stage.name)
                    .put("message", message)
                    .put("log_tail", JSONArray(logTail.takeLast(80))))
            }
            if (current == null) {
                return remember(opId, JSONObject()
                    .put("op_id", opId)
                    .put("finished", true)
                    .put("success", false)
                    .put("stage", stage.name)
                    .put("message", "operation left the registry without a terminal status: $message")
                    .put("log_tail", JSONArray(logTail.takeLast(80))))
            }
            if (System.currentTimeMillis() > deadline) {
                return remember(opId, JSONObject()
                    .put("op_id", opId)
                    .put("finished", false)
                    .put("success", false)
                    .put("timed_out", true)
                    .put("stage", stage.name)
                    .put("message", message)
                    .put("log_tail", JSONArray(logTail.takeLast(80))))
            }
            Thread.sleep(400)
        }
    }

    /**
     * Keep the last few operation snapshots so `tawc_operation` can
     * still explain a failure after the registry has dropped the op
     * (the app unregisters on terminal by design). Bounded and
     * best-effort: this is diagnostics, not state.
     */
    private fun remember(opId: String, snapshot: JSONObject): JSONObject {
        if (finishedOps.size >= MAX_REMEMBERED_OPS) finishedOps.clear()
        finishedOps[opId] = JSONObject(snapshot.toString())
        return snapshot
    }

    // --------------------------------------------------------- installations

    private fun listInstallations(): JSONObject {
        val arr = JSONArray()
        store.list().forEach { inst ->
            arr.put(
                JSONObject(inst.toJson())
                    .put("display_label", DistroRegistry.displayLabel(inst)),
            )
        }
        return JSONObject().put("installations", arr)
    }

    private fun getInstallation(args: JSONObject): JSONObject {
        val id = args.requireId()
        val inst = store.load(id) ?: throw ToolException("no installation '$id'")
        val rootfs = store.rootfsDir(id)
        return JSONObject(inst.toJson())
            .put("display_label", DistroRegistry.displayLabel(inst))
            .put("rootfs_path", rootfs.absolutePath)
            .put("rootfs_exists", rootfs.isDirectory)
            .put("size_bytes", store.computeSizeBytes(id))
            .put("free_bytes", rootfs.absoluteFile.usableSpace)
            .put("package_manager", detectPackageManager(rootfs))
    }

    // ------------------------------------------------------------- exec/fs

    private fun execInside(args: JSONObject): JSONObject {
        val id = args.requireId()
        val command = args.str("command") ?: throw ToolException("command is required")
        val inst = store.load(id) ?: throw ToolException("no installation '$id'")
        val method = InstallationMethod.forKey(context, inst.method)
            ?: throw ToolException("method '${inst.method}' is not available in this build")
        val rootfs = store.rootfsDir(id)
        if (!rootfs.isDirectory) throw ToolException("rootfs for '$id' is missing")
        val timeout = args.long("timeout_ms", 120_000).coerceIn(1_000, 1_800_000)

        val started = System.currentTimeMillis()
        val proc = UserRootfsSession.startInside(
            context, method, rootfs.absolutePath, Hotfix.wrapCommand(command),
        )
        val out = StringBuilder()
        val err = StringBuilder()
        val tOut = drain(proc.inputStream, out, MAX_OUTPUT)
        val tErr = drain(proc.errorStream, err, MAX_OUTPUT)
        val finished = proc.waitFor(timeout, TimeUnit.MILLISECONDS)
        if (!finished) {
            proc.destroyForcibly()
            proc.waitFor(2, TimeUnit.SECONDS)
        }
        tOut.join(2_000)
        tErr.join(2_000)
        return JSONObject()
            .put("id", id)
            .put("command", command)
            .put("exit_code", if (finished) proc.exitValue() else -1)
            .put("timed_out", !finished)
            .put("duration_ms", System.currentTimeMillis() - started)
            .put("stdout", out.toString())
            .put("stderr", err.toString())
            .put("stdout_truncated", out.length >= MAX_OUTPUT)
            .put("stderr_truncated", err.length >= MAX_OUTPUT)
    }

    private fun drain(input: InputStream, sink: StringBuilder, cap: Int): Thread {
        return Thread {
            try {
                input.bufferedReader().use { reader ->
                    val buf = CharArray(8 * 1024)
                    while (true) {
                        val n = reader.read(buf)
                        if (n < 0) break
                        synchronized(sink) {
                            if (sink.length < cap) {
                                sink.append(buf, 0, minOf(n, cap - sink.length))
                            }
                        }
                        // Keep draining past the cap so the child never
                        // blocks on a full pipe; the excess is discarded.
                    }
                }
            } catch (_: IOException) {
            }
        }.apply { isDaemon = true; name = "tawc-mcp-drain"; start() }
    }

    private fun rootFor(args: JSONObject): Pair<File, File> {
        val scope = args.str("scope") ?: "rootfs"
        return when (scope) {
            "app" -> {
                val root = File(context.applicationInfo.dataDir)
                root to root
            }
            "rootfs" -> {
                val id = args.requireId()
                val root = store.rootfsDir(id)
                if (!root.isDirectory) throw ToolException("rootfs for '$id' is missing")
                root to root
            }
            else -> throw ToolException("scope must be 'rootfs' or 'app'")
        }
    }

    private fun safeResolve(root: File, path: String): File {
        val rootCanon = root.canonicalFile
        val f = if (path.startsWith("/")) File(path) else File(rootCanon, path)
        val target = f.canonicalFile
        val prefix = rootCanon.path.trimEnd('/') + "/"
        if (target.path != rootCanon.path && !target.path.startsWith(prefix)) {
            throw ToolException("path escapes the selected root: $path")
        }
        return target
    }

    private fun fsList(args: JSONObject): JSONObject {
        val (root, _) = rootFor(args)
        val path = args.str("path") ?: "."
        val dir = safeResolve(root, path)
        if (!dir.exists()) throw ToolException("no such path: $path")
        if (!dir.isDirectory) throw ToolException("not a directory: $path")
        val recursive = args.bool("recursive", false)
        val arr = JSONArray()
        fun add(f: File, base: String) {
            if (arr.length() >= MAX_LIST_ENTRIES) return
            val rel = base + f.name + if (f.isDirectory) "/" else ""
            arr.put(
                JSONObject()
                    .put("name", f.name)
                    .put("path", rel)
                    .put("type", if (f.isDirectory) "dir" else "file")
                    .put("size", if (f.isFile) f.length() else 0)
                    .put("readable", f.canRead())
                    .put("writable", f.canWrite()),
            )
            if (recursive && f.isDirectory) {
                f.listFiles()?.sortedBy { it.name }?.forEach { add(it, "$rel") }
            }
        }
        dir.listFiles()?.sortedWith(compareBy({ !it.isDirectory }, { it.name }))?.forEach { add(it, "") }
        return JSONObject().put("path", path).put("entries", arr).put("truncated", arr.length() >= MAX_LIST_ENTRIES)
    }

    private fun fsRead(args: JSONObject): JSONObject {
        val (root, _) = rootFor(args)
        val path = args.str("path") ?: throw ToolException("path is required")
        val f = safeResolve(root, path)
        if (!f.isFile) throw ToolException("not a file: $path")
        val max = args.long("max_bytes", 1_048_576L).coerceIn(1, 8 * 1024 * 1024).toInt()
        val bytes = f.inputStream().use { input ->
            val size = maxOf(1L, minOf(f.length(), max.toLong())).toInt()
            val buf = ByteArray(size)
            var off = 0
            while (off < buf.size) {
                val n = input.read(buf, off, buf.size - off)
                if (n < 0) break
                off += n
            }
            buf.copyOf(off)
        }
        val encoding = args.str("encoding") ?: "utf8"
        val content = if (encoding == "base64") {
            android.util.Base64.encodeToString(bytes, android.util.Base64.NO_WRAP)
        } else {
            String(bytes, Charsets.UTF_8)
        }
        return JSONObject()
            .put("path", path)
            .put("size", f.length())
            .put("returned_bytes", bytes.size)
            .put("truncated", f.length() > bytes.size)
            .put("encoding", encoding)
            .put("content", content)
    }

    private fun fsWrite(args: JSONObject): JSONObject {
        val (root, _) = rootFor(args)
        val path = args.str("path") ?: throw ToolException("path is required")
        val content = args.str("content") ?: ""
        val f = safeResolve(root, path)
        f.parentFile?.mkdirs()
        val bytes = if ((args.str("encoding") ?: "utf8") == "base64") {
            android.util.Base64.decode(content, android.util.Base64.DEFAULT)
        } else {
            content.toByteArray(Charsets.UTF_8)
        }
        java.io.FileOutputStream(f, args.bool("append", false)).use { it.write(bytes); it.flush() }
        args.optInt("mode", -1).takeIf { it >= 0 }?.let { mode ->
            try {
                Os.chmod(f.absolutePath, mode)
            } catch (_: Throwable) {
            }
        }
        return JSONObject().put("path", path).put("bytes_written", bytes.size).put("size", f.length())
    }

    private fun fsMkdir(args: JSONObject): JSONObject {
        val (root, _) = rootFor(args)
        val path = args.str("path") ?: throw ToolException("path is required")
        val f = safeResolve(root, path)
        if (!f.isDirectory && !f.mkdirs()) throw ToolException("mkdirs failed: $path")
        return JSONObject().put("path", path).put("ok", true)
    }

    private fun fsDelete(args: JSONObject): JSONObject {
        val (root, _) = rootFor(args)
        val path = args.str("path") ?: throw ToolException("path is required")
        val f = safeResolve(root, path)
        if (f.canonicalFile == root.canonicalFile) throw ToolException("refusing to delete the root itself")
        if (!f.exists()) return JSONObject().put("path", path).put("deleted", false).put("reason", "missing")
        val ok = if (f.isDirectory) {
            if (args.bool("recursive", false)) f.deleteRecursively() else f.delete()
        } else {
            f.delete()
        }
        return JSONObject().put("path", path).put("deleted", ok)
    }

    // --------------------------------------------------------------- probe

    private fun probeUrl(args: JSONObject): JSONObject {
        val url = args.str("url") ?: throw ToolException("url is required")
        requireHttpUrl(url, "url")
        val timeout = args.long("timeout_ms", 15_000).coerceIn(1_000, 120_000).toInt()
        val checkBody = args.bool("check_body", false)
        val started = System.currentTimeMillis()
        // Probe what the app would actually fetch, not the URL the
        // caller typed: a hotfix url_rewrite is invisible otherwise, and
        // "the mirror works but the install still fails" is exactly the
        // confusion this tool exists to prevent.
        val effective = Hotfix.rewriteUrl(url)
        var result = probeOnce(effective, if (checkBody) "GET" else "HEAD", timeout, checkBody)
        val status = result.optInt("status", -1)
        // A fair number of mirrors reject HEAD but serve GET normally.
        // Retry with a one-byte range before declaring the link dead.
        if (!checkBody && (status == 403 || status == 405 || status == 501)) {
            result = probeOnce(effective, "GET", timeout, true).put("head_rejected", true)
        }
        result.put("requested_url", url)
        if (effective != url) result.put("hotfix_url", effective)
        return result.put("duration_ms", System.currentTimeMillis() - started)
    }

    private fun probeOnce(
        url: String,
        method: String,
        timeout: Int,
        readBody: Boolean,
    ): JSONObject {
        val result = JSONObject().put("url", url).put("method", method)
        var conn: HttpURLConnection? = null
        try {
            conn = (URL(url).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = true
                connectTimeout = timeout
                readTimeout = timeout
                requestMethod = method
                setRequestProperty("User-Agent", "TAWC-MCP/1.0")
                setRequestProperty("Accept", "*/*")
                if (readBody) setRequestProperty("Range", "bytes=0-511")
            }
            val code = conn.responseCode
            result.put("status", code)
            result.put("ok", code in 200..399)
            result.put("final_url", conn.url.toString())
            result.put("content_type", conn.contentType ?: "")
            result.put("content_length", conn.contentLengthLong)
            result.put("last_modified", conn.getHeaderField("Last-Modified") ?: "")
            result.put("etag", conn.getHeaderField("ETag") ?: "")
            if (readBody) {
                val stream = if (code >= 400) conn.errorStream else conn.inputStream
                val bytes = stream?.use { readUpTo(it, 512) } ?: ByteArray(0)
                result.put("body_prefix_bytes", bytes.size)
                result.put("magic", magicOf(bytes))
                result.put("body_prefix_hex", bytes.joinToString("") { "%02x".format(it) })
            }
        } catch (e: IOException) {
            result.put("ok", false)
            result.put("error", "${e.javaClass.simpleName}: ${e.message ?: ""}")
        } finally {
            conn?.disconnect()
        }
        return result
    }

    private fun readUpTo(input: InputStream, max: Int): ByteArray {
        val out = ByteArrayOutputStream()
        val buf = ByteArray(256)
        while (out.size() < max) {
            val n = input.read(buf, 0, minOf(buf.size, max - out.size()))
            if (n < 0) break
            out.write(buf, 0, n)
        }
        return out.toByteArray()
    }

    private fun magicOf(b: ByteArray): String = when {
        b.size >= 2 && b[0] == 0x1f.toByte() && b[1] == 0x8b.toByte() -> "gzip"
        b.size >= 4 && b[0] == 0x28.toByte() && b[1] == 0xb5.toByte() && b[2] == 0x2f.toByte() && b[3] == 0xfd.toByte() -> "zstd"
        b.size >= 6 && b[0] == 0xfd.toByte() && b[1] == 0x37.toByte() && b[2] == 0x7a.toByte() &&
            b[3] == 0x58.toByte() && b[4] == 0x5a.toByte() -> "xz"
        b.isNotEmpty() && b[0] == '<'.code.toByte() -> "html/text"
        else -> "unknown"
    }

    // -------------------------------------------------------------- mirrors

    private fun detectPackageManager(rootfs: File): String = when {
        File(rootfs, "etc/pacman.conf").isFile -> "pacman"
        File(rootfs, "etc/xbps.d").isDirectory -> "xbps"
        File(rootfs, "etc/apt").isDirectory -> "apt"
        else -> "unknown"
    }

    private fun mirrorGet(args: JSONObject): JSONObject {
        val id = args.requireId()
        val rootfs = store.rootfsDir(id)
        if (!rootfs.isDirectory) throw ToolException("rootfs for '$id' is missing")
        val pm = detectPackageManager(rootfs)
        val files = when (pm) {
            "pacman" -> listOf("etc/pacman.d/mirrorlist")
            "apt" -> listOf("etc/apt/sources.list.d/tawc.sources", "etc/apt/sources.list")
            "xbps" -> listOf("etc/xbps.d/00-repository-main.conf")
            else -> emptyList()
        }
        val arr = JSONArray()
        files.forEach { rel ->
            val f = File(rootfs, rel)
            if (f.isFile) {
                arr.put(
                    JSONObject()
                        .put("path", "/$rel")
                        .put("content", f.readText().take(8_000)),
                )
            }
        }
        return JSONObject().put("id", id).put("package_manager", pm).put("files", arr)
    }

    private fun mirrorSet(args: JSONObject): JSONObject {
        val id = args.requireId()
        val rootfs = store.rootfsDir(id)
        if (!rootfs.isDirectory) throw ToolException("rootfs for '$id' is missing")
        val servers = args.optJSONArray("servers")
            ?: throw ToolException("servers must be an array of URLs")
        if (servers.length() == 0) throw ToolException("servers must not be empty")
        val urls = (0 until servers.length()).map { i ->
            val s = servers.optString(i, "").trim().trimEnd('/')
            requireHttpUrl(s, "servers[$i]")
            s
        }
        val pm = detectPackageManager(rootfs)
        val written = JSONArray()
        when (pm) {
            "pacman" -> {
                val f = File(rootfs, "etc/pacman.d/mirrorlist")
                f.parentFile?.mkdirs()
                val template = args.str("server_template")
                    ?: defaultPacmanTemplate(store.load(id))
                f.writeText(urls.joinToString("\n") { template.replace("{server}", it) } + "\n")
                written.put("/etc/pacman.d/mirrorlist")
            }
            "apt" -> {
                // Prefer the deb822 file the installer wrote: rewriting
                // only the URIs line keeps Signed-By and Components.
                val deb822 = File(rootfs, "etc/apt/sources.list.d/tawc.sources")
                val legacy = File(rootfs, "etc/apt/sources.list")
                if (deb822.isFile) {
                    val text = deb822.readText()
                    val suite = Regex("(?m)^Suites:\\s*(.+)$").find(text)?.groupValues?.get(1)?.trim() ?: "sid"
                    val signedBy = Regex("(?m)^Signed-By:\\s*(.+)$").find(text)?.groupValues?.get(1)?.trim()
                    val body = buildString {
                        appendLine("Types: deb")
                        appendLine("URIs: ${urls.first()}")
                        appendLine("Suites: $suite")
                        appendLine("Components: main")
                        if (signedBy != null) appendLine("Signed-By: $signedBy")
                    }
                    deb822.writeText(body)
                    written.put("/etc/apt/sources.list.d/tawc.sources")
                } else {
                    legacy.parentFile?.mkdirs()
                    val suite = legacy.takeIf { it.isFile }
                        ?.let { Regex("(?m)^deb\\s+\\S+\\s+(\\S+)").find(it.readText())?.groupValues?.get(1) }
                        ?: "sid"
                    legacy.writeText("deb ${urls.first()} $suite main\n")
                    written.put("/etc/apt/sources.list")
                }
            }
            "xbps" -> {
                val f = File(rootfs, "etc/xbps.d/00-repository-main.conf")
                f.parentFile?.mkdirs()
                f.writeText(urls.joinToString("\n") { "repository=$it" } + "\n")
                written.put("/etc/xbps.d/00-repository-main.conf")
            }
            else -> throw ToolException("no supported package manager found in this rootfs")
        }
        val out = JSONObject().put("id", id).put("package_manager", pm).put("written", written)
        if (args.bool("refresh", false)) {
            val cmd = when (pm) {
                "pacman" -> "pacman -Syy --noconfirm"
                "apt" -> "apt-get update"
                else -> "xbps-install -S"
            }
            out.put("refresh", execInside(JSONObject().put("id", id).put("command", cmd)
                .put("timeout_ms", args.long("timeout_ms", 180_000L))))
        }
        return out
    }

    /**
     * pacman mirror path layouts differ per distro: Arch x86_64 publishes
     * `$repo/os/$arch`, Arch Linux ARM `$arch/$repo`, Manjaro ARM
     * `$repo/$arch`. Deriving it from the installation's recorded distro
     * avoids writing a mirrorlist that parses but 404s on every package.
     */
    private fun defaultPacmanTemplate(inst: Installation?): String = when {
        inst?.distro == Installation.DISTRO_ARCH && inst.arch == "x86_64" ->
            "Server = {server}/\$repo/os/\$arch"
        inst?.distro == Installation.DISTRO_MANJARO ->
            "Server = {server}/\$repo/\$arch"
        else ->
            "Server = {server}/\$arch/\$repo"
    }

    private fun pkgInstall(args: JSONObject): JSONObject {
        val id = args.requireId()
        val pkgs = args.optJSONArray("packages") ?: throw ToolException("packages must be an array")
        val names = (0 until pkgs.length()).map { pkgs.optString(it, "").trim() }.filter { it.isNotEmpty() }
        if (names.isEmpty()) throw ToolException("packages must not be empty")
        names.forEach {
            if (!it.matches(Regex("[A-Za-z0-9@._+:/-]+"))) throw ToolException("invalid package name '$it'")
        }
        val rootfs = store.rootfsDir(id)
        val pm = detectPackageManager(rootfs)
        val quoted = names.joinToString(" ") { "'" + it.replace("'", "'\\''") + "'" }
        val cmd = when (pm) {
            "pacman" -> "pacman -S --noconfirm --needed $quoted"
            "apt" -> "export DEBIAN_FRONTEND=noninteractive; apt-get update && apt-get install -y $quoted"
            "xbps" -> "xbps-install -Sy $quoted"
            else -> throw ToolException("no supported package manager found in this rootfs")
        }
        return execInside(
            JSONObject()
                .put("id", id)
                .put("command", cmd)
                .put("timeout_ms", args.long("timeout_ms", 900_000L)),
        ).put("package_manager", pm)
    }

    // ------------------------------------------------------------- settings

    private fun settingsGet(): JSONObject {
        val known = JSONObject()
            .put("graphics_backend", Settings.graphicsBackend.key)
            .put("tint_buffers_by_type", Settings.tintBuffersByType)
            .put("output_scale", Settings.outputScale.toDouble())
            .put("output_refresh_mhz", Settings.outputRefreshMhz)
            .put("terminal_scale", Settings.terminalScale.toDouble())
            .put("xwayland", Settings.xwayland)
            .put("pointer_emulation", Settings.pointerEmulation.key)
            .put("open_distro", Settings.openDistroId ?: "")
            .put("remote_relay", Settings.remoteRelay)
            .put("remote_idle_close", Settings.remoteIdleClose)
            .put("remote_mode", Settings.remoteMode)
            .put("remote_login", Settings.remoteLogin)
            .put("remote_key_user", Settings.remoteKeyUser)
            .put("remote_pasted_key", Settings.remotePastedKey)
            .put("battery_prompt_shown", Settings.batteryPromptShown)
        val raw = JSONObject()
        context.getSharedPreferences("tawc-settings", Context.MODE_PRIVATE).all.forEach { (k, v) ->
            raw.put(k, v)
        }
        return JSONObject().put("settings", known).put("raw", raw)
    }

    private fun settingsSet(args: JSONObject): JSONObject {
        val key = args.str("key") ?: throw ToolException("key is required")
        val value = args.str("value") ?: throw ToolException("value is required")
        val rawPrefs = context.getSharedPreferences("tawc-settings", Context.MODE_PRIVATE)
        when (key) {
            "graphics_backend" -> Settings.graphicsBackend = GraphicsBackend.fromKeyOrNull(value)
                ?: throw ToolException("unknown graphics_backend '$value'")
            "tint_buffers_by_type" -> Settings.tintBuffersByType = value.toBooleanStrict()
            "output_scale" -> Settings.outputScale = value.toFloatOrNull() ?: throw ToolException("not a number: $value")
            "output_refresh_mhz" -> Settings.outputRefreshMhz = value.toIntOrNull() ?: throw ToolException("not an integer: $value")
            "terminal_scale" -> Settings.terminalScale = value.toFloatOrNull() ?: throw ToolException("not a number: $value")
            "xwayland" -> Settings.xwayland = value.toBooleanStrict()
            "pointer_emulation" -> Settings.pointerEmulation = PointerEmulation.fromKeyOrNull(value)
                ?: throw ToolException("unknown pointer_emulation '$value'")
            "open_distro" -> Settings.openDistroId = value.ifBlank { null }
            "remote_relay" -> Settings.remoteRelay = value
            "remote_idle_close" -> Settings.remoteIdleClose = value.toBooleanStrict()
            "remote_mode" -> Settings.remoteMode = value
            "remote_login" -> Settings.remoteLogin = value
            "remote_key_user" -> Settings.remoteKeyUser = value
            "remote_pasted_key" -> Settings.remotePastedKey = value
            "battery_prompt_shown" -> Settings.batteryPromptShown = value.toBooleanStrict()
            else -> {
                val editor = rawPrefs.edit()
                when (args.str("type") ?: "string") {
                    "string" -> editor.putString(key, value)
                    "bool" -> editor.putBoolean(key, value.toBooleanStrict())
                    "int" -> editor.putInt(key, value.toIntOrNull() ?: throw ToolException("not an integer: $value"))
                    "long" -> editor.putLong(key, value.toLongOrNull() ?: throw ToolException("not a long: $value"))
                    "float" -> editor.putFloat(key, value.toFloatOrNull() ?: throw ToolException("not a number: $value"))
                    else -> throw ToolException("type must be string, bool, int, long or float")
                }
                editor.apply()
            }
        }
        return JSONObject().put("key", key).put("value", value).put("ok", true)
    }

    // ----------------------------------------------------------------- apps

    private fun scanEntries(id: String): List<LauncherEntry> {
        val rootfs = store.rootfsDir(id)
        if (!rootfs.isDirectory) throw ToolException("rootfs for '$id' is missing")
        return LauncherEntry.scan(rootfs.absolutePath).filter { it.builtin == null }
    }

    private fun appsList(args: JSONObject): JSONObject {
        val id = args.requireId()
        val arr = JSONArray()
        scanEntries(id).forEach { e ->
            arr.put(
                JSONObject()
                    .put("id", e.id)
                    .put("name", e.name)
                    .put("comment", e.comment)
                    .put("exec", e.exec)
                    .put("terminal", e.terminal)
                    .put("hidden", e.hidden)
                    .put("icon", e.icon.ifEmpty { e.iconFile }),
            )
        }
        return JSONObject().put("id", id).put("entries", arr)
    }

    private fun appsLaunch(args: JSONObject): JSONObject {
        val id = args.requireId()
        val entryId = args.str("entry_id") ?: throw ToolException("entry_id is required")
        val inst = store.load(id) ?: throw ToolException("no installation '$id'")
        val entry = scanEntries(id).firstOrNull { it.id == entryId || it.name.equals(entryId, true) }
            ?: throw ToolException("no launcher entry '$entryId'")
        EntryLauncher.launch(context, inst, entry)
        return JSONObject().put("id", id).put("entry_id", entry.id).put("launched", true)
    }

    private fun appsCreate(args: JSONObject): JSONObject {
        val id = args.requireId()
        val name = args.str("name") ?: throw ToolException("name is required")
        val exec = args.str("exec") ?: throw ToolException("exec is required")
        val rootfs = store.rootfsDir(id)
        if (!rootfs.isDirectory) throw ToolException("rootfs for '$id' is missing")
        val stem = (args.str("file_name") ?: name.lowercase()
            .replace(Regex("[^a-z0-9]+"), "-")
            .trim('-'))
            .ifEmpty { "tawc-app" }
        if (!stem.matches(Regex("[A-Za-z0-9._-]+"))) throw ToolException("invalid file_name '$stem'")
        val dir = File(rootfs, "usr/share/applications")
        if (!dir.isDirectory && !dir.mkdirs()) throw ToolException("cannot create $dir")
        val desktop = buildString {
            appendLine("[Desktop Entry]")
            appendLine("Type=Application")
            appendLine("Name=$name")
            args.str("comment")?.let { appendLine("Comment=$it") }
            appendLine("Exec=$exec")
            appendLine("Terminal=${args.bool("terminal", false)}")
            appendLine("Categories=Utility;")
            args.str("icon")?.let { appendLine("Icon=$it") }
            appendLine("X-TAWC-Created-By=mcp")
        }
        File(dir, "$stem.desktop").writeText(desktop)
        try {
            Os.chmod(File(dir, "$stem.desktop").absolutePath, 420) // 0644
        } catch (_: Throwable) {
        }
        return JSONObject()
            .put("id", id)
            .put("entry_id", stem)
            .put("path", "/usr/share/applications/$stem.desktop")
    }

    // ------------------------------------------------------------ processes

    private fun processes(args: JSONObject): JSONObject {
        val filter = args.str("filter")
        val text = runCatching {
            val p = ProcessBuilder("/system/bin/ps", "-A", "-o", "PID,PPID,USER,NAME,ARGS")
                .redirectErrorStream(true)
                .start()
            p.inputStream.bufferedReader().readText()
        }.getOrElse { throw ToolException("ps failed: ${it.message}") }
        val lines = text.lineSequence().filter { it.isNotBlank() }
            .filter { filter == null || it.contains(filter, ignoreCase = true) }
            .take(300).toList()
        return JSONObject().put("count", lines.size).put("text", lines.joinToString("\n"))
    }

    /**
     * `logcat -d` over the tags TAWC uses. Not a general log dump: only
     * the app's own tags plus the process's PID lines, so a support
     * session can see install/compositor errors without wading through
     * the whole device log.
     */
    private fun logcat(args: JSONObject): JSONObject {
        val lines = args.long("lines", 200).coerceIn(10, 2000).toInt()
        val tag = args.str("tag")
        val cmd = if (tag != null) {
            listOf("/system/bin/logcat", "-d", "-t", lines.toString(), "-s", tag)
        } else {
            listOf(
                "/system/bin/logcat", "-d", "-t", lines.toString(), "-s",
                "tawc", "tawc-native", "tawc-mcp", "tawc-install", "tawc-launcher", "tawc-runcmd",
            )
        }
        val proc = ProcessBuilder(cmd).redirectErrorStream(true).start()
        val text = proc.inputStream.bufferedReader().readText()
        proc.waitFor(10, TimeUnit.SECONDS)
        if (proc.isAlive) proc.destroyForcibly()
        val tail = text.lineSequence().filter { it.isNotBlank() }.toList().takeLast(lines)
        return JSONObject().put("lines", tail.size).put("text", tail.joinToString("\n"))
    }

    private fun killProcess(args: JSONObject): JSONObject {        val pid = args.optInt("pid", -1)
        if (pid <= 0) throw ToolException("pid must be positive")
        val signal = args.optInt("signal", 15).coerceIn(1, 64)
        val proc = ProcessBuilder("/system/bin/kill", "-$signal", pid.toString()).start()
        proc.waitFor(5, TimeUnit.SECONDS)
        return JSONObject()
            .put("pid", pid)
            .put("signal", signal)
            .put("exit_code", if (proc.isAlive) {
                proc.destroyForcibly()
                -1
            } else {
                proc.exitValue()
            })
    }

    // ------------------------------------------------------------ overrides

    private fun overridesList(): JSONObject {
        val arr = JSONArray()
        BootstrapOverrides.all(context).forEach { arr.put(it.toJson()) }
        return JSONObject().put("overrides", arr)
    }

    private fun overrideSet(args: JSONObject): JSONObject {
        val distroKey = args.str("distro") ?: throw ToolException("distro is required")
        val distro = DistroRegistry.forKey(distroKey)
            ?: throw ToolException("unknown distro '$distroKey'")
        val url = args.str("url") ?: throw ToolException("url is required")
        requireHttpUrl(url, "url")
        val sha = args.str("sha256")?.lowercase()
        if (sha != null && !sha.matches(Regex("[0-9a-f]{64}"))) {
            throw ToolException("sha256 must be 64 hex characters")
        }
        val override = BootstrapOverride(
            distroKey = distro.key,
            linuxArch = distro.linuxArch,
            url = url,
            signatureUrl = args.str("signature_url"),
            sha256 = sha,
            note = args.str("note"),
        )
        BootstrapOverrides.set(context, override)
        return JSONObject().put("ok", true).put("override", override.toJson())
    }

    private fun overrideClear(args: JSONObject): JSONObject {
        if (args.bool("all", false)) {
            BootstrapOverrides.clearAll(context)
            return JSONObject().put("ok", true).put("cleared", "all")
        }
        val key = args.str("distro") ?: throw ToolException("distro is required unless all=true")
        val distro = DistroRegistry.forKey(key) ?: throw ToolException("unknown distro '$key'")
        BootstrapOverrides.clear(context, distro.key, distro.linuxArch)
        return JSONObject().put("ok", true).put("cleared", key)
    }

    // ---------------------------------------------------------------- utils

    private fun operation(args: JSONObject): JSONObject {
        val opId = args.str("op_id") ?: throw ToolException("op_id is required")
        val op = OperationsRegistry.get(opId)
        if (op == null) {
            val cached = finishedOps[opId]
            return if (cached != null) {
                JSONObject(cached.toString()).put("running", false).put("cached", true)
            } else {
                JSONObject().put("op_id", opId).put("running", false)
            }
        }
        return JSONObject()
            .put("op_id", opId)
            .put("running", true)
            .put("title", op.title)
            .put("stage", op.progress.value.stage.name)
            .put("message", op.progress.value.message)
            .put("percent", op.progress.value.percent ?: -1)
            .put("log_tail", JSONArray(op.log.replayCache.takeLast(80)))
    }

    private fun JSONObject.requireId(): String {
        val id = str("id") ?: throw ToolException("id is required")
        if (!Installation.isValidId(id)) {
            throw ToolException("invalid id '$id' (allowed: ^[a-z0-9][a-z0-9_-]{0,31}$)")
        }
        return id
    }

    private fun JSONObject.str(name: String): String? =
        optString(name, "").trim().takeIf { it.isNotEmpty() }

    private fun JSONObject.bool(name: String, default: Boolean): Boolean =
        if (has(name) && !isNull(name)) optBoolean(name, default) else default

    private fun JSONObject.long(name: String, default: Long): Long =
        if (has(name) && !isNull(name)) optLong(name, default) else default

    private fun requireHttpUrl(url: String, field: String) {
        val lower = url.lowercase()
        if (!lower.startsWith("https://") && !lower.startsWith("http://")) {
            throw ToolException("$field must be an http(s) URL")
        }
    }

    private fun merge(a: JSONObject, b: JSONObject): JSONObject {
        b.keys().forEach { k -> a.put(k, b.get(k)) }
        return a
    }

    private fun prop(
        type: String,
        description: String,
        enumValues: List<String>? = null,
        default: Any? = null,
    ): JSONObject = JSONObject().apply {
        put("type", type)
        put("description", description)
        if (enumValues != null) put("enum", JSONArray(enumValues))
        if (default != null) put("default", default)
    }

    private fun schema(
        required: List<String> = emptyList(),
        props: JSONObject = JSONObject(),
    ): JSONObject = JSONObject()
        .put("type", "object")
        .put("properties", props)
        .apply { if (required.isNotEmpty()) put("required", JSONArray(required)) }

    companion object {
        private const val MAX_OUTPUT = 256 * 1024
        private const val MAX_LIST_ENTRIES = 2_000
        private const val MAX_REMEMBERED_OPS = 32
    }
}
