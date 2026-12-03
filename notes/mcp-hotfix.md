# MCP runtime repair (hotfix rules)

Rules that change the running app's behaviour **without a rebuild**. An MCP
client (an AI, a test harness, a human with `tawc_fs_write`) writes a JSON file
in app storage; the app re-reads it on the next fetch or command.

Why: every fix used to mean a new build. Dead mirrors, a GitHub endpoint that
resets on this network, a guest file that has to be corrected before `apt` will
run — all of those were release blockers. Most of them are data, not code.

## Files

| Path | Role |
|---|---|
| `app/src/main/java/me/phie/tawc/hotfix/Hotfix.kt` | rule model, store, matcher, exec wrapper |
| `app/src/main/java/me/phie/tawc/mcp/HotfixTools.kt` | MCP handlers (`tawc_hotfix_*`, `tawc_fetch`) |
| `<app files>/hotfix/rules.json` | the rule file (the contract) |

Everything else is a call-site hook:

| Call site | Hook |
|---|---|
| `TawcApplication.onCreate` | `Hotfix.install(this)` — rules load lazily, no-op when the file is absent |
| `install/Downloader.download` | `Hotfix.rewriteUrl` on the bootstrap tarball URL |
| `install/distro/debian/DebianDockerResolver.downloadText` | `Hotfix.staticBody` + `Hotfix.rewriteUrl` (commit lookup + OCI manifest) |
| `mcp/McpTools.probeUrl` | probes the **effective** URL, so a rewrite is visible |
| `mcp/McpTools.execInside` | `Hotfix.wrapCommand` — `exec_pre` / `exec_post` snippets |

## Rule file

```json
{
  "version": 1,
  "rules": [
    {
      "id": "github-raw-via-proxy",
      "type": "url_rewrite",
      "match": "^https://raw\\.githubusercontent\\.com/(.*)$",
      "replace": "https://gh-proxy.com/$0",
      "enabled": true,
      "note": "raw.githubusercontent resets on this network"
    }
  ]
}
```

| type | requires | applied to |
|---|---|---|
| `url_rewrite` | `replace` | every URL fetched through a hooked call site; `$0`.. = regex groups, evaluated in file order so rewrites chain |
| `url_static` | `body` | same; returns the body instead of making the request (for endpoints whose answer is known, e.g. a commit SHA) |
| `exec_pre` | `script` | `tawc_exec`: shell snippet run inside the rootfs before the command, when `match` matches the command |
| `exec_post` | `script` | same, after; `$TAWC_EXIT` carries the command's status |

A rule that fails to parse, or whose regex does not compile, is skipped with a
logcat line under `tawc-hotfix` — one bad rule never disables the rest and never
blocks an install.

## Invariants

- **Integrity is not negotiable.** A rewritten bootstrap URL is still checked
  against the SHA-256 or PGP signature the installer already had. A rule can
  point at another mirror; it cannot make tampered bytes acceptable.
- **No app-side code loading.** Rules are data (regex + replacement/body/snippet).
  There is no dex/script engine here on purpose.
- **Fail open.** Missing file, unreadable file, bad JSON → exactly the shipped
  behaviour.
- **Hot reload.** The snapshot is re-read when mtime or size changes, so an edit
  takes effect on the next use; no restart, no `reload` needed (`tawc_hotfix_*`
  invalidates the snapshot anyway).

## Client loop

1. Diagnose: `tawc_operation` tail, `tawc_probe_url`, `tawc_logcat`.
2. `tawc_hotfix_test` with the failing URL/command → which rules match, what the
   effective URL / wrapped command would be. No network, no exec.
3. `tawc_hotfix_set` (or write `files/hotfix/rules.json` with `tawc_fs_write`).
4. Retry the operation.

`tawc_fetch` is the escape hatch when no rewrite can help: it downloads a URL
from the app process into app storage and returns path + SHA-256, which
`tawc_import` accepts as a custom distro.

## Worked example: Debian sid on a network that resets GitHub

`DebianSid` resolves its rootfs through `api.github.com` (branch tip → commit
SHA) and `raw.githubusercontent.com` (OCI manifest, layer digest). Both hosts
are reset here, so `tawc_install` failed at `resolveBootstrap` — before any
override could apply, because overrides are substituted *after* resolution.

Fix without a build:

```json
{"id": "deb-commit-sha", "type": "url_static",
 "match": "/commits/dist-arm64v8$", "body": "{\"sha\":\"<40-hex>\"}"}

{"id": "gh-raw-proxy", "type": "url_rewrite",
 "match": "^https://raw\\.githubusercontent\\.com/", "replace": "https://gh-proxy.com/$0"}
```

The commit SHA and the manifest must come from the same tree state; take both
from one `api.github.com` / raw read (a host machine with a proxy can do it) so
the tarball URL the resolver builds still matches the digest in the manifest.
The tarball download itself then goes through the proxy because
`Downloader.download` applies the same rewrite.

To undo everything: `tawc_hotfix_delete {"all": true}`.

## Sync safety

Upstream `wmww/tawc` does not have any of this. The rules-only design keeps the
fork's footprint to five single-line hooks; `mcp`'s merge uses `-X ours`, and
`.github/workflows/sync-upstream.yml` asserts these hooks still exist after each
sync, so an upstream refactor fails the job loudly instead of silently dropping
the feature.
