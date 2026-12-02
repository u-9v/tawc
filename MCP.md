# MCP: let an AI drive TAWC

This fork adds an **MCP (Model Context Protocol) server inside the app**, so an AI
agent can install, inspect, repair and drive Linux environments on the phone the
same way a user can — through the app's own in-process APIs, not by screen-scraping.

Everything outside this document and `app/src/main/java/me/phie/tawc/mcp/` is
upstream TAWC; the feature is additive and lives on the `mcp` branch.

- Upstream: <https://github.com/wmww/tawc>
- Fork: <https://github.com/u-9v/tawc>
- Prebuilt APK: [Releases → `mcp-latest`](https://github.com/u-9v/tawc/releases/tag/mcp-latest)

```
┌──────────────────┐   HTTP + Bearer token   ┌──────────────────────────────┐
│ AI client        │ ──────────────────────► │ McpServer (127.0.0.1:8765)   │
│ (Claude, IDE…)   │ ◄────────────────────── │  └─ McpTools (34 tools)      │
└──────────────────┘   JSON-RPC 2.0 / MCP    │      ├─ InstallationService  │
        ▲                                    │      ├─ Installer/overrides  │
        │ adb forward tcp:8765 (or LAN)      │      ├─ tawcroot exec        │
        └────────────────────────────────────│      └─ launcher/settings    │
                                             └──────────────────────────────┘
```

## Security model

- **Loopback by default.** The listener binds `127.0.0.1`; a checkbox in
  *Settings → AI access (MCP)* can opt into `0.0.0.0` for Wi-Fi access.
- **Token required on every request.** `Authorization: Bearer <token>`, compared in
  constant time. The token is generated with `SecureRandom` on first enable and can
  be rotated from the same screen.
- **No unauthenticated data.** `/health` returns only liveness; `/` returns a hint.
- The token lives in SharedPreferences (`tawc-mcp`), never in logs and never in this
  repository.

## Enable it on the phone

1. Install the APK.
2. Open **Settings → AI access (MCP)**.
3. Tick **Enable MCP server** (default port `8765`).
4. Copy the token / client config with the buttons on that screen.

The server runs inside the app process. It starts with the app when enabled; keep
TAWC running (or a distro session active) while the AI works.

> **Coexists with the official app.** The CI build passes
> `-PtawcReleaseAppIdSuffix=.mcp`, so it installs as `me.phie.tawc.mcp` with the
> launcher name **TAWC MCP** — side by side with an official/F-Droid `me.phie.tawc`,
> each with its own data directory, rootfs images and MCP token. Both signed
> differently, so neither can overwrite the other. Only one of them can hold port
> 8765 at a time.

## Connect a client

Over USB (recommended):

```bash
adb forward tcp:8765 tcp:8765
```

Then point any MCP client at `http://127.0.0.1:8765/mcp`:

```json
{
  "mcpServers": {
    "tawc": {
      "type": "http",
      "url": "http://127.0.0.1:8765/mcp",
      "headers": { "Authorization": "Bearer <token>" }
    }
  }
}
```

On Wi-Fi, enable LAN access and use `http://<phone-ip>:8765/mcp`. The transport is
plain JSON-RPC over HTTP (protocol `2025-06-18`, single JSON response, no SSE
stream); any MCP client that supports "streamable HTTP" works.

## Tools

| Tool | What it does |
| --- | --- |
| `tawc_status` | Build info, enabled methods/backends, listener state. Start here. |
| `tawc_list_distros` | Installable distros + bootstrap URL, format, integrity policy, active override. |
| `tawc_probe_url` | HEAD/ranged-GET a URL from the phone: status, redirect, size, TLS errors, magic bytes. |
| `tawc_install` | Install a distro (async op) with optional `bootstrap_url` / `signature_url` / `sha256`. |
| `tawc_uninstall` | Delete an installation and its rootfs. |
| `tawc_backup` / `tawc_backups_list` / `tawc_restore` / `tawc_backup_delete` | Snapshot a distro into the managed backup store, list snapshots, put one back as a new install, delete one. |
| `tawc_export` / `tawc_import` | Write a portable `.tawc.tar.zst` to a path the user keeps; import one (or a plain rootfs tarball) into a new slot. |
| `tawc_list_installations` / `tawc_get_installation` | Metadata, state, size, free space, package-manager flavour. |
| `tawc_operation` | Poll an install/uninstall operation: stage, message, percent, log tail. |
| `tawc_exec` | Run `bash -lc` inside the rootfs; returns exit code, stdout, stderr, timeout flag. |
| `tawc_fs_list` / `tawc_fs_read` / `tawc_fs_write` / `tawc_fs_mkdir` / `tawc_fs_delete` | File access inside the rootfs (or app data with `scope=app`), path-traversal guarded, optional mode bits. |
| `tawc_mirror_get` / `tawc_mirror_set` | Read/replace pacman mirrorlist, apt deb822 source, or xbps repository; optional index refresh. |
| `tawc_pkg_install` | Install packages with pacman / apt / xbps. |
| `tawc_settings_get` / `tawc_settings_set` | Graphics backend, scales, Xwayland, pointer emulation, open distro, remote access, raw prefs. |
| `tawc_apps_list` / `tawc_apps_launch` / `tawc_apps_create` | Scanned `.desktop` apps: list, launch, create. |
| `tawc_processes` / `tawc_kill_process` | `ps` snapshot; signal a process owned by the app. |
| `tawc_logcat` | Tail TAWC's own logcat tags (install, native, launcher, MCP). |
| `tawc_bootstrap_overrides_list` / `tawc_bootstrap_override_set` / `tawc_bootstrap_override_clear` | Persistent per-distro bootstrap URL overrides with integrity policy. |

## The dead-link workflow (the point of all this)

A fresh install downloads one bootstrap tarball and verifies it before extraction.
When upstream moves a mirror, the compiled-in URL 404s and the install fails. With
MCP the agent can repair it without a new APK:

```
1. tawc_install {id:"arch", wait:true}
   → FAILED: HTTP 404 for https://fl.us.mirror.archlinuxarm.org/os/…

2. tawc_probe_url {url:"https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/os/ArchLinuxARM-aarch64-latest.tar.gz", check_body:true}
   → 200, content_type application/octet-stream, magic gzip

3. tawc_probe_url {url:"…/ArchLinuxARM-aarch64-latest.tar.gz.sig"}
   → 200

4. tawc_bootstrap_override_set {
     distro:"arch",
     url:"https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/os/ArchLinuxARM-aarch64-latest.tar.gz",
     signature_url:"…/ArchLinuxARM-aarch64-latest.tar.gz.sig",
     note:"fl.us mirror 404; TUNA mirror verified 2026-12-01"
   }

5. tawc_uninstall {id:"arch", wait:true}
   tawc_install {id:"arch", wait:true}
   → DONE; tawc_exec {id:"arch", command:"uname -a"}
```

Integrity is never skipped: an override must carry either a detached OpenPGP
signature URL (checked against the key already shipped in the APK for that distro)
or a SHA-256. For Arch/ALARM the `.sig` convention is assumed when only a tarball
URL is given; for SHA-256 distros (Debian/Manjaro/Void) the digest must be supplied
explicitly, because a mirror serving the same bytes is required for a digest to be
meaningful. An override with no expressible policy is refused at install time.

Mirrors change; treat the URL above as an example, not a constant. `tawc_list_distros`
always shows what the next install will actually use.

## Backup, export, import, restore

Four verbs, two primitives. Both write/read the same archive format the app's own
export/import UI uses (`DistroArchive` format 2: zstd PAX tar framed by a manifest and
a trailer, carrying `rootfs/`, the tawcroot link store, the launcher store and
`metadata.json`).

| Intent | Tool | Destination |
| --- | --- | --- |
| Backup before a risky change | `tawc_backup` | Managed dir: `Android/data/<pkg>/files/backups/<name>.tawc.tar.zst` |
| Export for the user / another phone | `tawc_export` | `Download/TAWC/` (all-files access, or MediaStore without it) or an absolute `path` |
| Import an archive | `tawc_import` | New installation slot |
| Put a backup back | `tawc_restore` | New installation slot, optionally uninstalling the old one |

```
tawc_backup {id:"arch", note:"before upgrading glibc"}
   → op_id export:arch; poll tawc_operation until success
tawc_backups_list
   → arch-20261202-143015, 1.8 GB, complete:true
… break something …
tawc_restore {name:"arch-20261202-143015", replace:"arch"}
   → imports into arch-r2, waits for READY, then uninstalls arch
```

Semantics that matter:

- **Quiesce first.** An export stops every program in that distro (sessions, terminals,
  and guest processes whose cmdline points into the rootfs) before the walk, so the
  archive is crash-consistent. A long-running job in the guest makes the backup wait,
  not lie.
- **tawcroot only.** Export/import use the tawcroot install method; proot/chroot
  installs are refused with the method name in the error.
- **Restore is additive until proven.** `tawc_restore` imports into a fresh id and only
  then (with `replace=<id>`) uninstalls the old install. A failed restore leaves the
  original untouched. The new slot keeps its own id — check `tawc_list_installations`.
- **No overwrite, no silent truncation.** `tawc_export` refuses an existing path;
  `tawc_restore` refuses a backup whose archive size no longer matches its manifest.
- **Where the bytes are.** The managed dir is app-private: it survives crashes and
  reboots but not an uninstall. `tawc_export` writes to `Download/TAWC/` — directly
  when all-files access is granted, otherwise through MediaStore, which needs no
  permission and still shows up in the Files app; the MediaStore row stays pending
  (hidden) until the export finishes, so a cancelled run never leaves a truncated
  file. Only if that insert fails does it fall back to the managed dir, with
  `user_visible: false` and a `content_uri` absent.
- **Disk cost.** The archive is a compressed copy; `tawc_get_installation` reports
  free space, and the import path needs roughly the uncompressed size again.
- **Per distro, not per phone.** The archive carries the rootfs, link store, launcher
  store and installation metadata. MCP settings, bootstrap URL overrides and other
  app-wide preferences live in SharedPreferences and are not inside it; after a
  reinstall, re-enable MCP and re-apply overrides with `tawc_bootstrap_override_set`.

## Upstream sync policy

`main` is a pure mirror of `wmww/tawc` (force-pushed daily by
`.github/workflows/sync-upstream.yml`). All fork work lives on `mcp`:

```
upstream/main ──► main (mirror) ──merge(-X ours)──► mcp ──► CI build ──► APK
```

- Upstream commits are merged into `mcp`, so non-conflicting changes arrive intact.
- Conflicting hunks resolve in favour of the fork (`-X ours`), which protects the
  MCP files and the handful of integration points.
- After each merge the workflow asserts those integration points still exist
  (MCP sources, manifest activity, `McpRuntime.ensureStarted`, `BootstrapOverrides.apply`)
  and refuses to push if any disappeared. On an unresolvable conflict it opens an
  issue instead of shipping a broken tree.

Integration points (keep these in mind when resolving a conflict by hand):

| File | Change |
| --- | --- |
| `app/src/main/java/me/phie/tawc/mcp/**` | The feature (server, tools, settings, UI, overrides). |
| `app/src/main/AndroidManifest.xml` | `.mcp.McpActivity` declaration. |
| `TawcApplication.kt` | `McpSettings.init` + `McpRuntime.ensureStarted`. |
| `install/Installer.kt` | `BootstrapOverrides.apply` after `resolveBootstrap`. |
| `SettingsActivity.kt` | "AI access (MCP)" card. |

## Build

CI (`.github/workflows/build-apk.yml`) builds `assembleRelease` with the production
graphics set (`libhybris,cpu`) and Xwayland, signs with the public CI key in `ci/`,
uploads the APK as an artifact and refreshes the `mcp-latest` release.

Locally:

```bash
scripts/build-app.sh            # debug, dev app id
# or
./gradlew assembleRelease -PtawcGraphics=libhybris,cpu \
    -PtawcReleaseAppIdSuffix=.mcp
```

Dropping `-PtawcReleaseAppIdSuffix` builds upstream's plain `me.phie.tawc`, which is
what a store/F-Droid release has to be; the suffix is the only difference between the
two, so `assembleRelease` output otherwise stays byte-identical to what CI signs.

The build needs the full host toolchain documented in
[notes/building.md](notes/building.md) (JDK 21, Rust 1.93 + Android targets,
NDK 27.2, aarch64 glibc cross toolchain for libhybris, Python/meson for Xwayland).

On a distro whose Wayland is older than 1.23 (Ubuntu 24.04 ships 1.22), `libhybris`'s
EGL wayland platform fails on `wl_proxy_get_display`. CI builds wayland 1.23 headers
into `/usr` first (`ci/` step "Install wayland 1.23 headers"); the same works locally.

## Limitations

- **Background starts.** Android 12+ blocks starting a foreground service from the
  background. If `tawc_install` returns a foreground-service error, bring TAWC to the
  foreground and retry. Same for launching GUI apps while the app is in the background.
- **One token.** Any client holding it gets full app-level control (that is the
  point). Rotate it if it leaks; do not enable LAN access on untrusted networks.
- **No SSE.** Servers that require a server-initiated stream are not supported;
  clients that accept a single JSON response (all mainstream ones) are.
- **Release builds ship `tawcroot` only**, matching upstream; `proot`/`chroot` are
  debug-only methods, and export/import/backup/restore only accept `tawcroot`.
- **Backups are app-private.** They live under `Android/data/<pkg>/files/backups` and
  disappear with an uninstall. For an archive that outlives the app, `tawc_export` to
  `/sdcard` while all-files access is granted.
