# tawcroot: setresgid after setresuid under PR_SET_KEEPCAPS fails

The virtual identity treats privilege as euid == 0 (`identity.c`) and
doesn't model capabilities kept across a uid change. util-linux
`setpriv --reuid=U --regid=G ...` sets `PR_SET_KEEPCAPS`, `capset`s,
calls `setresuid(U)` and only then `setresgid(G)`; Linux allows the
second (CAP_SETGID kept), tawcroot returns EPERM:

    setpriv: setresgid failed: Operation not permitted

(host and emulator, also on main). Modelling KEEPCAPS (keep the fake
root's capability set across the uid change until it is dropped or an
exec clears it) would fix it.
