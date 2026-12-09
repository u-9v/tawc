# tawcroot — bootstrap, entry & module layout

## Bootstrap & entry

`TawcrootMethod` (`app/.../install/TawcrootMethod.kt`, `rootfsArgv`)
spawns, roughly:

```sh
<nativeLibraryDir>/libtawcroot.so -s -r <appData>/distros/<id>/rootfs \
    -b /dev:/dev -b /proc:/proc -b /sys:/sys \
    -b /apex:/apex:ro -b /vendor:/vendor:ro -b /system:/system:ro … \
    [-b <filesDir>/<asset>:/usr/lib/hybris:ro …] \
    -b <appData>/share:/usr/share/tawc [ando, X11, external binds] \
    -- /usr/bin/env -i K=V… /bin/bash -l[c <command>]
```

- The libhybris system dirs (`/apex`, `/vendor`, `/system`,
  `/system_ext`) are filtered to those that exist on the device and
  bound `:ro`; the app's GPU asset dirs are RO binds rather than copies
  (notes/installation.md "Copy vs bind"). Nothing is mounted: binds are
  bind-table entries (path-translation.md §"Translation rules").
- Android's `/linkerconfig` is not bound; the one file libhybris wants
  from it is copied into the rootfs per spawn (notes/installation.md
  "The bionic linker config").
- There is no cwd flag: the host process starts in `<rootfs>/root` (or
  `<rootfs>/tmp`), which tawcroot reverse-translates to `/root`.
  `env -i` gives the guest exactly `RootfsEnv`'s environment.
- `-s` makes tawcroot `setsid()` itself, upholding the one-session-per-
  invocation invariant (notes/rootfs-sessions.md) without toybox
  `setsid`, which forks and exits on Android 11/12.

What tawcroot does with that argv is architecture.md §"Process layout".

## `/dev/shm` emulation

`/dev/shm` is emulated in the handler over memfds — no host directory
bound, no flash-write cost. Path-bearing syscalls under
`/dev/shm/<name>` are intercepted and answered from the IPC broker's
name table (ipc-broker.md §"POSIX `/dev/shm` names"), so every process
of the rootfs sees the same names (`src/shm.c`):

- `openat` asks the broker, which creates a memfd
  (`MFD_ALLOW_SEALING`, always named `tawcroot-shm`) on `O_CREAT`
  (`O_EXCL` honoured, the umask-masked mode kept for stat) and sends
  its fd over `SCM_RIGHTS`. The guest gets a reopen of it via `/proc/self/fd/<n>`
  (its own description and access mode) where the kernel allows it,
  else the broker's description (shared offset, `O_RDWR`); see below
  for Android. `O_TRUNC` truncates the guest's fd.
- `unlinkat` removes the name; `linkat` and `renameat{,2}` (including
  `RENAME_NOREPLACE`) between two names act on the table — glibc's
  `sem_open` creates a temp name and links it into place — and
  between a name and anything else are `EXDEV`. A segment lives as
  long as any fd holds it (kernel refcount).
- `fstatat`/`statx`/`faccessat` synthesize `/dev/shm` (a 01777 dir)
  and `/dev/shm/<name>` (a regular file with the segment's size and
  the creator's mode, owner uid 0); `statfs` of either answers for the
  memfd mount (Python's `multiprocessing` heap checks free space).

`mmap`/`ftruncate`/`mremap`/etc. operate on the returned fd as real
kernel operations — no further handler involvement.

**Narrower-mode reopens on Android.** SELinux denies `open` on the
app's own memfds, and an fd's access mode is fixed at `open()`, so a
memfd can only ever yield one (RDWR) description. Chromium (create
`O_RDWR|O_EXCL`, reopen `O_RDONLY`, unlink) and Firefox (read-only
`/proc/self/fd/<memfd>` reopen, see [../firefox.md](../firefox.md))
`CHECK` that the second fd really is read-only. On such a denied
`O_RDONLY`/`O_WRONLY` open, the segment moves to an unnamed
`O_TMPFILE` in the link store's `tmp/` (rootfs dir only when no store
is configured: `O_TMPFILE` needs owner write on the dir, and Arch ships
`/` as 0555, which broke every Firefox tab there), which
`/proc/self/fd` can reopen, when it is still private:

- for a `/dev/shm` name: nothing here maps it, and the broker says no
  other process ever received the segment from it (it tracks openers
  per name). The copy to the file is made first; then the broker holds
  every name of the segment, and if the segment didn't change during
  the copy (size, mtime, ctime), every fd of ours still naming it
  (collected under the hold) is replaced in place by its own
  description of the file, keeping its number, access mode, status
  flags, offset and CLOEXEC; all replacements are made before any is
  installed. The broker then takes the file as its segment. Other
  processes' requests on a held name retry for those few syscalls (1 ms
  sleeps in the handler, then `EINTR` after 2 s, for a migrator that
  was stopped mid-swap); this process's migrations are serialized. A
  CLONE_VM child doesn't migrate.
- a guest `/proc/self/fd` reopen of a `/dev/shm` segment's fd (its
  memfd name gives it away) is refused rather than migrated behind the
  broker's back.
- for a guest memfd reopened via `/proc/self/fd/<n>`: no other fd in
  `/proc/self/fd` and no mapping in `/proc/self/maps`.

Otherwise the open gets the writable description. Segments are empty
at trigger time in both browsers, so only the rarely-written
read-only-shared regions become file-backed; ordinary IPC memory stays
on memfds. Unnamed means nothing to unlink or sweep after a crash.
Fds held where neither we nor the broker can see (a fork child, an
`SCM_RIGHTS` peer) keep the old memfd if a migration happens anyway;
neither browser shares a segment before reopening it read-only
(Chromium creates `/dev/shm/.org.chromium.*` and reopens it read-only
in the same process).

Migrated files are tagged by mode `01600 | seals` with nlink 0, and
the `fcntl` handler emulates `F_ADD_SEALS`/`F_GET_SEALS` for them from
those bits (recognisable from the fd alone, so it works in a sandboxed
child that got the fd over SCM_RIGHTS). Seals are advisory: nothing
enforces them.

Known fidelity gaps vs. real `/dev/shm`:

- On Android, an open the kernel won't let us reopen (any memfd
  segment) shares the broker's description: `O_RDWR`, and offset,
  status flags and OFD locks shared with every such fd of every
  process. A read-only open of a segment another process also opened
  is one of those (a shared segment isn't migrated).
- No broker (it can't be started) means no `/dev/shm`: names are
  `ENOENT`.
- The directory itself stats but can't be opened or listed (`ls
  /dev/shm`), and `chdir`/`chmod`/`chown`/`truncate`/`utimensat` of a
  name aren't intercepted (`chmod` gives `ENOENT`; `fchmod` on the fd
  works on the segment but stat keeps the creator's mode).

## Module layout

Flat, by subsystem. Headers in `include/` pair with `src/` by name
unless noted.

- **Entry and bootstrap:** `main.c` (CLI, entry dispatch),
  `supervisor` (shared per-process init, and `tawcroot_rootfs_init`, the
  top-level bootstrap the testhost rootfs smoke also runs),
  `tawcroot.h` (entry contract), `arch/<arch>_stub.S` (`_start` and the raw
  syscall stub).
- **Trap core:** `filter` + `filter_build` (seccomp program), `handler`
  (SIGSYS entry, ucontext glue), `dispatch` (syscall → handler table,
  trap predicates), `arch.h` + `include/arch/<arch>.h` (register
  access), `sysnr.h`, `raw_sys.h` (`tawc_<syscall>` wrappers),
  `errno_neg.h`, `tawc_uapi.h` (kernel ABI constants), `usercopy`
  (EFAULT-safe guest copies), `stack_budget.h`, `seqlock` (u32
  seqlock with fork repair).
- **Freestanding support:** `io` (`tawc_io_*` to stderr; declares the
  `strings.c` helpers), `strings.c`, `tawc_string.h` (memcpy & co.,
  freestanding or hosted).
- **Path layer:** `path` (view state, binds, `tawcroot_path_translate`,
  reverse translation, magic-link policy), `path_walk` (fold, bind
  routing, symlink walk, memo), `path_scratch` (handler-safe PATH_MAX
  pool), `rescue` (DAC override), `chroot`, `proc_shadow` (`/proc`
  shadows, maps rewriter), `dirent_filter` (getdents filters, pure).
- **Handlers:** `syscalls_fs` (open, access, cwd, mkdir, …) with
  `syscalls_stat.c`, `syscalls_link.c`, `syscalls_xattr.c`,
  `syscalls_legacy_x86.c` sharing `syscalls_fs_internal.h`;
  `syscalls_fd.c` (implements `fdtab.h`) with `syscalls_ioctl.c`
  (its trapped-cmd table in `ioctl_cmds.h`);
  `syscalls_control` (signals, seccomp, prctl, misc); `syscalls_socket`
  + `rtnl_emu` (AF_UNIX translation, netlink stubs); `identity` (fake
  root); `signal_shadow` + `sigalt` (SIGSYS and altstack
  virtualization); `shm` (`/dev/shm`); `linkstore` (link-emulation.md).
- **Exec and loader:** `exec_handler` (guest execve: probe, state,
  re-exec), `exec_state` (state format), `loader_exec` (`--exec-child`:
  load and jump), `loader_elf`, `loader_map`, `loader_stack`,
  `loader_jump.h` + `arch/<arch>_loader_jump.S`, `proctitle` (cmdline
  rewrite).
- **`tests/`:** `unit/`, `hosted/`, `handler/` (+ `androidfilter/wrap.c`),
  `integration/` (+ `programs/` fixtures), and `testhost/{include,src}`
  for `tawcroot-testhost` (`testhost_main.c`, `smoke.c`, `child.c`,
  `rootfs_smoke.c`); see testing.md.
- Also in `tawcroot/`: `Makefile`, `build.sh`, `test.sh`
  (build-and-install.md, testing.md), `perf/` (micro-benchmarks),
  `ando/` (the exec-broker guest client, notes/ando.md).

`tawcroot/` has no paths outside itself except `build.sh`'s jniLibs
staging and `test.sh --device`'s use of `scripts/lib/select-device.sh`
and `scripts/lib/tawc-scratch.sh`.
