/* shim-accept.c — LD_PRELOAD shim: route legacy accept() to accept4().
 *
 * New tawcroot's seccomp filter follows Android's untrusted_app filter:
 * 它只放行 accept4 (syscall 242) and returns ENOSYS (errno 38,
 * "Function not implemented") for legacy accept (202). 旧 X11 服务端
 * (Xvfb / Xephyr / TigerVNC) call glibc's accept and die in an accept()
 * loop on aarch64 — syscalls_socket.c's handle_accept handoff used to be
 * x86_64-only.
 *
 * The app now compiles handle_accept for aarch64 too, so new APKs need
 * no shim.  For APKs built before that, preload this shim:
 *
 *     gcc -shared -o shim-accept.so shim-accept.c
 *     cp shim-accept.so /usr/local/lib/ ; chmod 755 /usr/local/lib/shim-accept.so
 *     export LD_PRELOAD=/usr/local/lib/shim-accept.so   # before Xvfb / x0vncserver
 *
 * (accept4 is accept() plus an int flags argument; pass 0.)
 */
extern int accept4(int fd, const void *addr, void *addr_len, int flags);

int accept(int fd, const void *addr, void *addr_len)
{
	return accept4(fd, addr, addr_len, 0);
}
