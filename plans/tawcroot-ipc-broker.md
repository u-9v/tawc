# tawcroot IPC broker: shared POSIX `/dev/shm` names

The broker (notes/tawcroot/ipc-broker.md) serves SysV message queues,
semaphores and shared memory. What is left is moving POSIX shm names
into it, so `shm_open` names are system-wide instead of reaching only
descendants (issues/tawcroot-dev-shm-not-shared.md: PostgreSQL parallel
query, Python `multiprocessing.shared_memory` when a child creates,
PulseAudio without memfd).

**Status: open; needs a decision first** (the read-only reopen question
below).

## Shape

- The broker owns name → fd. `shm_open` always asks it (the source of
  truth: a name another process unlinked or recreated must not be
  served from a stale local entry) and gets the fd over `SCM_RIGHTS`;
  `shm_unlink` removes the name for everyone; stat of
  `/dev/shm/<name>` asks it too. `mmap`/`ftruncate` stay native.
- The per-process table in `shm.c` becomes a cache of the internal
  fds; the exec-state ferrying of names can go.
- No broker (spawn failure) falls back to today's per-process table.

## Open question: narrower-mode reopens

SELinux denies opening the app's own memfds, and an fd's access mode is
fixed at open, so a memfd yields only one (RDWR) description. Chromium
(create `O_RDWR|O_EXCL`, reopen `O_RDONLY`, unlink) and Firefox
(read-only `/proc/self/fd/<memfd>` reopen) `CHECK` that the second fd
really is read-only. Today `shm.c` moves a segment that is still
private to the creating process to an unnamed `O_TMPFILE` (which can be
reopened read-only) and retries (bootstrap-and-modules.md
§"Narrower-mode reopens on Android"). With names shared through the
broker, "private" is no longer a per-process fact. Options:

1. **Keep every segment in an `O_TMPFILE` from the start** (broker-held,
   reopenable read-only by anyone). Simple and exact, but every shm
   page is file-backed under the app data dir: writeback to flash for
   browsers' render and IPC memory.
2. **Migrate on the first read-only open while the requester is the
   sole holder**, as today, with the broker deciding solely-held (no
   other process ever received the fd from it) and the migration done
   as one broker operation (opens by others wait on the name meanwhile)
   that swaps the broker's fd. Keeps memfds for ordinary memory; as
   blind as today to fds passed by `SCM_RIGHTS` or inherited by fork.
3. **Hand out the RDWR fd for read-only opens of shared names** (only
   the creator's own reopen keeps today's migration). Smallest change;
   a read-only `shm_open` of a name another process created would get a
   writable fd (`F_GETFL` says `O_RDWR`, a `PROT_WRITE` mapping works).

Decide with the Chromium and Firefox tests on a device before
implementing. 2 is the recommended starting point.

## Tests

Existing shm and browser tests; cross-sibling `shm_open`; Python
`shared_memory` child-creates; PostgreSQL parallel query; a read-only
reopen of a name another process created.
