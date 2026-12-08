# tawcroot IPC broker: SysV IPC and shared `/dev/shm`

Give guests the kernel-wide IPC namespaces Android doesn't provide:
SysV message queues, semaphores and shared memory, and system-wide
POSIX shm names. A small per-rootfs broker process plays the kernel's
role for these objects; tawcroot's handler talks to it over a unix
socket.

**Status: plan, not started.** Depends on phases 1 and 4 of
[tawcroot-blocking-syscalls-and-signals.md](tawcroot-blocking-syscalls-and-signals.md)
(blocking waits run in guest context). Resolves
[issues/fakeroot-needs-sysv-ipc.md](../issues/fakeroot-needs-sysv-ipc.md)
and [issues/tawcroot-dev-shm-not-shared.md](../issues/tawcroot-dev-shm-not-shared.md).

## Why

Android kernels are built without `CONFIG_SYSVIPC`, so `msgget`,
`semget` and `shmget` return `ENOSYS`. Known breakage:

- `fakeroot` (msg queues + one semaphore), so `makepkg` and
  `dpkg-buildpackage`.
- PostgreSQL: always creates a small SysV shm segment; parallel query
  also needs shared POSIX shm.
- `/dev/shm` names only reach descendants (`shm.c` keeps a
  per-process table): Python `multiprocessing.shared_memory`,
  PulseAudio without memfd.
- X11 MIT-SHM clients fall back to slower copies.

The general problem is one class: kernel-wide namespaces that tawcroot
emulates per process or not at all. Fix the class, implement to the
spec, and test against Linux, not against the apps above. No
fakeroot- or Postgres-specific code.

## Design

### Broker

- One process per rootfs, running tawcroot code only (new entry mode,
  e.g. `tawcroot --ipc-broker`), single-threaded, `epoll` loop.
- Listens on an abstract unix socket. The abstract namespace is
  device-wide (shared by all apps and both dev/release installs), so the
  name must be unique per rootfs, e.g. derived from the rootfs dir's
  dev/inode. Guest bind/connect to tawcroot's name prefix gets
  `EADDRINUSE`/`ECONNREFUSED`, so a guest can't squat or reach it.
- Holds all object state: keys, ids, permissions, `*_ds` stats,
  queue contents, semaphore values, segment memfds, POSIX shm names.
- Never runs guest code, never blocks on a client: every request is
  answered or parked.

### Startup and shutdown

- **Lazy start.** The first SysV call or `/dev/shm` op connects. On
  `ECONNREFUSED` the handler spawns the broker (double fork, `setsid`,
  exec tawcroot in broker mode) and retries. A spawn race settles by
  `bind` → `EADDRINUSE`: the loser exits.
- **Idle stop.** Exit when there are no connections and no objects.
  Close the listener first, then drain the backlog; a client refused
  after that starts a fresh broker. Abstract names vanish on close:
  nothing to clean up.
- **Leaked objects** (creator killed before `IPC_RMID`) are kept, as on
  Linux, so the broker stays up. "Reboot" is the end of the app
  session: the broker must die with the app process. Verify that
  Android's process-group kill covers it; if not, give it a lifeline
  fd to the app.
- A broker crash loses all IPC state, like a kernel crash. Keep it
  small.

### Client side (in tawcroot)

- One connection per process, lazily opened, on a reserved fd
  (`include/fdtab.h`). Non-CLOEXEC and ferried through `exec_state`
  like the `/dev/shm` fds, so it survives exec: `SEM_UNDO` adjustments
  persist across exec on Linux.
- After fork the child must not use the parent's connection (undo
  state is per process). Detect by pid and reconnect on first use.
- The broker applies `SEM_UNDO` and drops SysV shm attaches when a
  connection closes; the kernel closes it on any exit, `SIGKILL`
  included.

### Waits

Blocking `msgsnd`, `msgrcv`, `semop` and `semtimedop` wait in guest
context via the rung-3 handoff, so signals, `SA_RESTART`, stop/continue
and timeouts behave natively.

A handoff carries no tawcroot state across the wait, and a waiter can
leave at any time (signal, `siglongjmp`, thread exit). So the broker
never commits an operation to a waiter that may be gone:

1. The client sends the request. If it can complete now, the broker
   does it and replies with the result (fast path, in-handler).
2. Otherwise the broker replies "would block" and registers a wakeup
   on that connection. The handoff waits for the socket to become
   readable.
3. On wakeup the post phase retries the request in-handler,
   non-blocking. Losing a race to another waiter means wait again.
4. A waiter that left leaves at most a stale wakeup, which the next
   request discards.

`IPC_NOWAIT` requests never park. Timeouts (`semtimedop`) live in
the handoff's wait, not in the broker.

Fairness differs from Linux (no FIFO handoff to the oldest waiter).
Linux doesn't promise it for `msgrcv` either; for `semop`, document it.

### SysV shm

- `shmget` → broker creates a memfd, returns the id; `shmat` gets the
  fd over `SCM_RIGHTS`, `mmap`s it `MAP_SHARED` (honour `shmaddr`,
  `SHM_RND`, `SHM_RDONLY`, `SHM_REMAP`), closes the fd, and registers the
  attach. `shmdt` unregisters. tawcroot keeps a per-process attach table
  (address → id, length) for `shmdt`.
- `IPC_RMID` destroys at the last detach, so `shm_nattch` must be
  right. A forked child inherits attaches without talking to the
  broker. Trap fork/clone results (or check pid on next op) and
  re-register inherited attaches in the child. exec drops attaches.
- Plain `munmap` of an attach isn't seen; Linux would count it as a
  detach. Recount from `/proc/self/maps` at exit/close if that matters.

### POSIX `/dev/shm`

- The broker owns the name → memfd table. `shm_open` asks it and gets
  an fd over `SCM_RIGHTS`; `shm_unlink` removes the name for everyone.
  `mmap`/`ftruncate` stay native on the fd. No attach counts: the
  kernel refcounts the memfd.
- Replaces `shm.c`'s per-process table and the `exec_state` ferrying
  of shm names.
- **Open question: narrower-mode reopens.** SELinux denies reopening the
  app's own memfds, and `shm.c` works around read-only reopens by moving
  still-private segments to an `O_TMPFILE`
  ([../notes/tawcroot/bootstrap-and-modules.md](../notes/tawcroot/bootstrap-and-modules.md),
  "Narrower-mode reopens on Android"). With a broker, segments are never
  private to one process. Candidate: the broker keeps segments it may
  need to hand out read-only in `O_TMPFILE`s from the start (the broker
  can reopen those via `/proc/self/fd`), or migrates on first read-only
  open while it is the sole holder. Decide with Chromium and Firefox
  tests before implementing.

### Introspection

- `/proc/sysvipc/{msg,sem,shm}` synthesized from a broker query, so
  `ipcs`/`ipcrm` work. `proc_shadow.c` already serves synthetic
  `/proc` files.
- `/proc/sys/kernel/{msgmax,msgmnb,msgmni,sem,shmmax,shmall,shmmni}`
  report the broker's limits (Linux defaults).

## Scope

In: `msgget/msgsnd/msgrcv/msgctl`, `semget/semop/semtimedop/semctl`,
`shmget/shmat/shmdt/shmctl` on x86_64 and aarch64 (no i386 `ipc`
multiplexer), the `IPC_STAT/IPC_SET/IPC_RMID/IPC_INFO/*_INFO/*_STAT`
ctl commands, `MSG_COPY`/`MSG_EXCEPT`, and POSIX shm names.

Out: IPC namespaces (`CLONE_NEWIPC`), POSIX message queues
(`mq_open`; separate syscalls, add later on the same broker if
something needs them).

## Divergences (inherent, document in status.md)

- Object lifetime ends with the app session, not a reboot.
- `pthread_cancel` of a thread blocked in a broker wait acts when the
  wait returns (rung-3 limitation).
- `semop` waiter fairness.
- Plain `munmap` of a SysV attach is not counted as a detach.
- Permissions are checked against tawcroot's virtual identity; the
  host sees one uid.

## Phases

1. **Broker skeleton.** Entry mode, socket naming, lazy spawn,
   spawn race, idle exit, reconnect after fork, connection ferried
   across exec, guest blocked from the name prefix. Tests: concurrent
   first use from many processes, idle exit and restart, broker killed
   mid-session (clients get errors, next use restarts it).
2. **Message queues.** Including the wait protocol over the handoff.
   Tests: LTP `msgget`/`msgsnd`/`msgrcv`/`msgctl`, signal during a
   blocked `msgrcv` with and without `SA_RESTART`, `SIGTERM` to a
   blocked receiver. End to end: `fakeroot id`, `makepkg` on Arch.
3. **Semaphores.** `SEM_UNDO` on exit and across exec, `semtimedop`.
   Tests: LTP `semget`/`semop`/`semctl`. End to end: `fakeroot` under
   concurrent clients, `dpkg-buildpackage` on Debian.
4. **SysV shm.** Attach table, fork re-registration, `IPC_RMID` at last
   detach. Tests: LTP `shmget`/`shmat`/`shmdt`/`shmctl`. End to end:
   PostgreSQL `initdb` + server start.
5. **POSIX shm on the broker.** Resolve the reopen question, move
   `shm.c` over. Tests: existing shm and browser tests, cross-sibling
   `shm_open`, Python `shared_memory` child-creates case, Postgres
   parallel query.
6. **Introspection.** `/proc/sysvipc`, limits sysctls, `ipcs`/`ipcrm`.
7. **Docs.** `notes/tawcroot/` page for the broker, `status.md`
   divergences, delete the resolved issues.

Run LTP natively and under tawcroot and compare, on the host and on
both device ABIs (`tawcroot/test.sh --device`).
