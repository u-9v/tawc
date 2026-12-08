# tawcroot: every file stats as root-owned

`stat`/`statx` report uid/gid 0 for every file (`syscalls_stat.c`),
whoever the guest user is, and `chown` is faked for fake root. Daemons
that check ownership against their own uid refuse to start under their
service user. PostgreSQL's `initdb` (as `postgres`) fails at
bootstrap with:

    FATAL:  data directory "/tmp/pgdata" has wrong ownership
    HINT:  The server must be started by the user that owns the data directory.

and the server refuses to run as root, so PostgreSQL can't run at all
(seen 2026-12-07, emulator, Arch, postgresql 18.7). Same shape: sshd's
StrictModes, gpg's homedir checks, anything doing `st_uid ==
geteuid()`.

A fix needs per-file virtual ownership (recorded at chown/creat by a
non-root identity, e.g. in an xattr or a side table) reported back by
stat, the way fakeroot's faked does.
