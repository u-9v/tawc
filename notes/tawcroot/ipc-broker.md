# tawcroot — IPC broker (SysV IPC)

Android kernels are built without `CONFIG_SYSVIPC`, and tawcroot's
handler only ever sees one process. So SysV message queues, semaphores
and shared memory, and the POSIX `/dev/shm` namespace, come from a
per-rootfs broker: a tawcroot process
(`tawcroot --ipc-broker <fd>`) that holds every object of the rootfs
and answers requests from the guest processes' handlers. Nothing in it
is specific to a client program: fakeroot (msg queues plus a semaphore),
`ipcs`, and Python's `multiprocessing` (`SharedMemory` from a child,
`Lock`/`Semaphore` through glibc's `sem_open`) work because the
syscalls do.

Code: `include/ipc.h` (protocol, limits), `src/ipc_broker.c` (the
broker), `src/ipc_client.c` (connection, spawn, waits, fork/exec
hooks), `src/syscalls_ipc.c` (the syscall handlers, the fork hook),
`src/shm.c` (the `/dev/shm` client). Tests: integration `test_sysv_*`
and `test_shm_names`, hosted `test_shm`, plus the lockstep and
`/proc/sysvipc` checks.

## Rendezvous and lifetime

- **Name:** the abstract socket `\0tawcroot-ipc<N>-<uid>-<dev>-<ino>`,
  from the top-level rootfs dir (`tawcroot_rootfs_init`), carried in
  the exec state and kept across guest `chroot`, like an IPC namespace.
  `N` is the protocol version: bump it with any protocol change so
  differing builds (an app update mid-session, parallel worktrees on
  `-r /`) never share a broker. Guest `bind`/`connect`/`sendto` to the
  prefix get `EADDRINUSE`/`ECONNREFUSED`; the broker also drops peers
  whose `SO_PEERCRED` uid isn't its own.
- **Start:** a client whose connect is refused forks a middle child
  (no exit signal, so the guest never sees a `SIGCHLD`), which binds
  the name, listens, forks again and execs `tawcroot_self_host_path` on
  the listener in a session of its own; a close-on-exec pipe tells it
  whether the exec happened, and its exit status tells the client,
  which then connects. The guest process never holds the listener (a
  concurrent fork child would keep the name bound with nobody
  accepting). A failed start, and any failure to reach a broker, reads
  as a kernel without SysV: `-ENOSYS`. Two first clients race on the
  bind; the loser's middle child exits and it connects to the winner.
  The broker gives its first client a few seconds to connect before it
  can idle out.
- **Fds:** the broker points 0/1/2 at `/dev/null` and closes every
  other fd it inherited, keeping only the listener. Holding its
  spawner's pipes hung `$(...)` around `faked` and the adb shell that
  started it.
- **Exit:** when it has no connection and no object. It closes the
  listener; a client that connected since its last accept sees a reset
  and starts a new broker. Objects nobody removes keep it alive, as on
  Linux. On a phone it is reparented to init but stays in the app's
  cgroup, so it dies with the app session (Linux's "until reboot"),
  and adbd doesn't kill it when an `adb shell` ends.

## Protocol

`SOCK_SEQPACKET`, one request → one reply (`struct ipc_req` /
`struct ipc_rep` + payload, an fd by `SCM_RIGHTS` for wake registration
and `shmat`). The broker is single-threaded and never blocks on a
client: replies go out `MSG_DONTWAIT`, and a client that can't take one
loses its connection.

**Processes.** One connection per process, a reserved fd, used under a
futex lock (bounded: the broker answers at once). The broker groups
connections by `SO_PEERCRED` tgid; a tgid with no connection left has
exited, which is when its `SEM_UNDO` adjustments are applied (clamped
to `[0, SEMVMX]`) and its shm attaches dropped. So a process must never
leave its connection to a child:

- **fork:** fork-like `clone` (no `CLONE_VM`; the filter's
  `BITS_CLEAR` predicate) and x86's `fork` are handoffs; the child's
  post phase closes the inherited connection and wake fds, adopts the
  forking thread's handoff slots, resets locks a parent thread may have
  held, and re-registers inherited SysV shm attaches (`SHM_INHERIT`).
- **exec:** the connection is carried (non-CLOEXEC only around the
  `execveat`), so `SEM_UNDO` survives exec as on Linux; the new image's
  `IPC_OP_EXEC` drops the old image's wake fds and shm attaches.
- **CLONE_VM children** (vfork, posix_spawn) share our memory but not
  our process (told apart by a pid recorded at init, fork and exec):
  each call opens a connection of its own, so to the broker each call
  is a process that exits right after (its `SEM_UNDO` applies at once),
  and its waits poll.
- **CLONE_FILES forks** share the parent's fd table: the child forgets
  the connection instead of closing it.
- Fds a fork child can't know about yet (a connection being set up, a
  new wake eventfd) are recorded while pending and closed in the child.

**Waits.** Each thread that waits has a wake eventfd (reserved fd),
registered once (`WAKE_REGISTER`, `SCM_RIGHTS`) into one of 32 slots
of the connection; slots of exited threads are reclaimed when the table
is full. A blocking op the broker can't complete registers that slot
with the object and replies `IPC_WOULD_BLOCK`; any change to the object
writes every registered eventfd and drops the registrations. The client
then waits with a handoff (`ppoll` on the eventfd in guest context,
or, with no wake slot — more than 32 waiting threads, a CLONE_VM child
— a 10 ms `ppoll` sleep and retry;
sigsys-handler.md §"Blocking calls"), whose post phase drains the
eventfd and retries with `a[5] = 1`, so an object removed meanwhile
reads `-EIDRM`. The broker only ever notifies a waiter, never commits
an operation to one, so a waiter that leaves (signal, `siglongjmp`,
thread exit) loses nothing. `ppoll`'s restart behaviour is exactly
`msgrcv`/`semop`'s: `-EINTR` after a handler ran, restarted otherwise.
`semtimedop` keeps a `CLOCK_MONOTONIC` deadline across retries and
reports `EAGAIN` once it has passed. Wakeups go to every waiter on the
object (no FIFO handoff to the oldest). The broker accepts only
eventfds as wake fds and writes them non-blocking; if it dies, the
client writes every wake fd before closing it, so waiters retry and see
`-EIDRM`.

## Objects

Kernel limits and structure layouts (`msqid64_ds`, `semid64_ds`,
`shmid64_ds`, `ipc64_perm`, `msginfo`, `seminfo`, `shminfo64`,
`shm_info` from the uapi headers, so each arch gets its own). Ids are
`seq * 32768 + index`; a stale id is `EINVAL`. Permissions follow
`ipcperms()` against the caller's virtual euid/egid (sent with every
request), fake root counting as `CAP_IPC_OWNER`/`CAP_SYS_ADMIN`;
supplementary groups are not consulted. `IPC_64` in a cmd is ignored.

- **Message queues:** `msgsnd`/`msgrcv` with type 0/>0/<0,
  `MSG_EXCEPT`, `MSG_NOERROR`, `E2BIG` leaving the message queued,
  `MSG_COPY`, `IPC_NOWAIT`; `msgctl` `IPC_STAT/SET/RMID`, `MSG_STAT`,
  `MSG_STAT_ANY`, `IPC_INFO`, `MSG_INFO`.
- **Semaphores:** `semop` is all-or-nothing on a copy, with earlier ops
  of the same call on the same semaphore counted; `SEM_UNDO` bounds
  (`ERANGE`); `semctl` `GETVAL/GETPID/GETNCNT/GETZCNT/GETALL`,
  `SETVAL/SETALL` (which clear every process's adjustment, as Linux),
  `IPC_STAT/SET/RMID`, `SEM_STAT(_ANY)`, `IPC_INFO`, `SEM_INFO`.
- **Shared memory:** each segment is a broker-held memfd; `shmat` gets
  it by `SCM_RIGHTS` and maps it `MAP_SHARED` (`SHM_RND` to the host
  page size, `SHM_RDONLY`, `SHM_EXEC`, `SHM_REMAP`; without `SHM_REMAP`
  a fixed address uses `MAP_FIXED_NOREPLACE` and checks the result).
  The client keeps an attach table (address → id) for `shmdt` and fork.
  `IPC_RMID` makes the key private and sets `SHM_DEST`; the segment
  lives until the last detach. `SHM_LOCK/UNLOCK` only flip the flag.

## POSIX `/dev/shm` names

The broker keeps name → segment (a memfd, or the file a read-only
reopen migrated it to; bootstrap-and-modules.md §"`/dev/shm`
emulation") with the creator's mode and the processes that received it
(`PSHM_OPEN`, by `SCM_RIGHTS`); `PSHM_PEEK` hands it out for stat
without counting. `PSHM_UNLINK`, `PSHM_LINK` (a dup'd fd under a second
name) and `PSHM_RENAME` act on names. Names count as objects: the
broker stays up while one exists, as `/dev/shm` keeps names until
unlink.

Migration is two requests around the client's fd swap (the content
copy is made before, and the client aborts if the segment changed
meanwhile): begin (the segment is still the one the client
fstat'ed, and the caller is the only process that received it, under
every name sharing it) holds those names and returns a token; any
request on a held name gets `IPC_BUSY` and retries; end presents the
token and swaps the client's file in for every held name, or keeps the
memfd when none comes. A connection that closes releases its holds,
leaving the old segment in place. Every segment's memfd is named
`tawcroot-shm`, so the client can tell one and never migrates it
locally.

`/proc/sysvipc/{msg,sem,shm}` are proc shadows filled from the broker
(`IPC_OP_PROC_LIST`) in the kernel's layout, and `kernel.msgmax`,
`msgmnb`, `msgmni`, `sem`, `shmmax`, `shmall`, `shmmni` from the
constants, so `ipcs` lists the rootfs's objects, not the host kernel's.

## Divergences

Also listed in status.md:

- Objects last until the app session ends, not until reboot. A broker
  crash loses them, like a kernel crash would.
- A guest `munmap` of a SysV attach isn't seen (`munmap` isn't
  trapped): it stays in `shm_nattch` until `shmdt` or exit.
- `GETNCNT`/`GETZCNT` count every waiter registered on the set: the
  broker doesn't keep each waiter's blocking op.
- No FIFO fairness between waiters; `semop` sleepers all retry.
- `pthread_cancel` of a thread blocked in a SysV wait acts when the
  wait returns (handoff divergence).
- `msgsnd`/`semop` re-read the guest's buffer on each retry (Linux
  copies it once).
- A fork child registers its inherited shm attaches right after the
  fork; a parent that exits first and held the last attach of an
  `IPC_RMID`'d segment destroys it under the child.
- `/proc/sysvipc` can be opened but not listed (no directory shadow);
  its tables are cut at the reply size (~500 rows).
- A read-only open of a `/dev/shm` name another process also opened
  gets an `O_RDWR` description on Android (a shared segment isn't
  migrated); its openers are tracked per name, not per fd, and a
  CLONE_VM child's opens don't count (its per-call connection closes
  at once), so a segment only it still holds can be migrated.
