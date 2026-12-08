/* Signals vs blocking waits (wmww/tawc#27; notes/tawcroot/sigsys-
 * handler.md "Blocking calls"). Every case runs one fixture natively
 * (host only: that validates the fixture) and under production
 * tawcroot, and both must exit 42. Cases are described in
 * programs/static_signal_waits.c and programs/dynamic_signal_waits.c. */

#include <cleat/test.h>

#include <stdio.h>
#include <sys/stat.h>

#include "rootfs_helpers.h"

#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif

#define FAKE_ROOTFS TAWCROOT_TEST_TMPDIR "/tawcroot-test-rootfs-signal-waits"

static bool g_built;

static bool build_rootfs(void)
{
	if (g_built) return true;
	static const char *const bins[] = {
		TAWCROOT_STATIC_SIGNAL_WAITS_BIN, NULL,
	};
	rh_rmrf(FAKE_ROOTFS);
	g_built = rh_build_rootfs(FAKE_ROOTFS, bins) &&
		  rh_mkdir_p(FAKE_ROOTFS "/dev", 0755) &&
		  mkfifo(FAKE_ROOTFS "/fifo", 0755) == 0 &&
		  chmod(FAKE_ROOTFS "/fifo", 0755) == 0;
	return g_built;
}

/* argv[2]: the file the F_SETLKW cases lock, in the rootfs root;
 * argv[3]: the rootfs root as the fixture sees it (its FIFO and socket
 * names). /dev is bound for the termios2 case's pty. */
static int run_native(const char *c)
{
	const char *args[] = { c, FAKE_ROOTFS "/lock", FAKE_ROOTFS, NULL };
	return rh_run(TAWCROOT_STATIC_SIGNAL_WAITS_BIN, args);
}

static int run_tawcroot(const char *c)
{
	const char *args[] = { "-r", FAKE_ROOTFS, "-b", "/dev:dev", "--",
			       "/bin/static_signal_waits", c, "/lock", "",
			       NULL };
	return rh_run(TAWCROOT_PROD_BIN, args);
}

#if defined(__ANDROID__)
# define NATIVE_EQ(c) ((void)0)
#else
# define NATIVE_EQ(c) test_int_eq(run_native(c), 42)
#endif

#define CASE(c)                                     \
	test(signal_waits_##c)                      \
	{                                           \
		test_true(build_rootfs());          \
		NATIVE_EQ(#c);                      \
		test_int_eq(run_tawcroot(#c), 42);  \
	}

CASE(ppoll)
CASE(pselect6)
CASE(epoll_pwait)
CASE(epoll_pwait2)
CASE(rt_sigsuspend)
CASE(io_pgetevents)
CASE(null_mask)
CASE(mask_errors)
CASE(mask_overflow)
CASE(setlkw_eintr)
CASE(setlkw_restart)
CASE(term_setlkw)
CASE(term_accept4)
CASE(term_ppoll)
CASE(term_accept)
CASE(accept4_eintr)
CASE(accept4_restart)
CASE(accept4_stopcont)
CASE(accept_eintr)
CASE(accept_restart)
CASE(accept_stopcont)
CASE(fifo_eintr)
CASE(fifo_restart)
CASE(fifo_nonblock)
CASE(term_fifo)
CASE(exec_fifo)
CASE(connect_eintr)
CASE(connect_restart)
CASE(connect_abstract_eintr)
CASE(term_connect)
CASE(sendto_eintr)
CASE(sendto_restart)
CASE(sendmsg_eintr)
CASE(sendmsg_restart)
CASE(legacy_select)
CASE(legacy_poll)
CASE(legacy_pause)
CASE(legacy_epoll_wait)
CASE(termios2)
CASE(clone_stack)
CASE(fork_handler_fifo)
CASE(setlkw_high_fd)

/* glibc-level: host only, `-r /` with the host binary. */
#define LIBC_CASE(c)                                                    \
	test(signal_waits_libc_##c)                                     \
	{                                                               \
		LIBC_SKIP;                                              \
		const char *nat[] = { #c, NULL };                       \
		test_int_eq(rh_run(TAWCROOT_DYNAMIC_SIGNAL_WAITS_BIN,   \
				   nat), 42);                           \
		const char *tc[] = { "-r", "/", "--",                   \
				     TAWCROOT_DYNAMIC_SIGNAL_WAITS_BIN, \
				     #c, NULL };                        \
		test_int_eq(rh_run(TAWCROOT_PROD_BIN, tc), 42);         \
	}

#if defined(__ANDROID__)
# define LIBC_SKIP                                                    \
	do {                                                          \
		printf("    skipping (host-only: glibc, -r /)\n");    \
		return;                                               \
	} while (0)
#else
# define LIBC_SKIP ((void)0)
#endif

LIBC_CASE(cancel_ppoll)
LIBC_CASE(cancel_setlkw)
LIBC_CASE(longjmp_accept)
LIBC_CASE(fork_accept_eintr)
LIBC_CASE(fork_accept_restart)
