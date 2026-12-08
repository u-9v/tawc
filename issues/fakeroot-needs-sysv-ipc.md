# fakeroot (and so makepkg) fails: no SysV IPC

Arch's `fakeroot` uses SysV message queues to reach its `faked`
daemon. Android kernels are built without `CONFIG_SYSVIPC`, so
`msgget` returns ENOSYS and every `fakeroot` run, and every
`makepkg` package step, fails. tawcroot passes the syscall through
with no emulation. Reproduced 2026-12-07 on the emulator (Arch x86_64,
tawcroot, fakeroot 2:1.37.2-1, Android 15 kernel 6.6):

    $ makepkg -f
    ==> Entering fakeroot environment...
    fakeroot, while creating message channels: Function not implemented
    This may be due to a lack of SYSV IPC support.
    fakeroot: error while starting the `faked' daemon.

`/proc/sysvipc` doesn't exist either. A plain `fakeroot id` fails the
same way. ALARM is expected to fail identically, since it's the same
kernel feature. Debian is untested: it also ships `fakeroot-tcp`
(`update-alternatives --set fakeroot /usr/bin/fakeroot-tcp`), which
should avoid the problem.

## Fix

Plan: [plans/tawcroot-ipc-broker.md](../plans/tawcroot-ipc-broker.md),
a per-rootfs broker implementing SysV IPC (fakeroot needs msg queues
plus one semaphore). It depends on the rung-3 handoff in
[plans/tawcroot-blocking-syscalls-and-signals.md](../plans/tawcroot-blocking-syscalls-and-signals.md):
`faked` sits in `msgrcv` until fakeroot signals it.

Rejected as one-program workarounds: shipping a `--with-ipc=tcp`
fakeroot build (Arch's IPC mode is compile-time, and makepkg has no
knob for which fakeroot to run), and a tawcroot-native `fakeroot` shim
that only sets virtual uid 0.
