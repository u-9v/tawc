/* POSIX /dev/shm names across processes, through the IPC broker
 * (programs/static_shm_names.c). Each case runs natively (host only;
 * Android has no /dev/shm) and under production tawcroot, both must
 * exit 42. */

#include <cleat/test.h>

#include <stdio.h>
#include <unistd.h>

#include "rootfs_helpers.h"

#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif

#define FAKE_ROOTFS TAWCROOT_TEST_TMPDIR "/tawcroot-test-rootfs-shm-names"

static bool g_built;

static bool build_rootfs(void)
{
	if (g_built) return true;
	static const char *const bins[] = {
		TAWCROOT_STATIC_SHM_NAMES_BIN, NULL,
	};
	rh_rmrf(FAKE_ROOTFS);
	g_built = rh_build_rootfs(FAKE_ROOTFS, bins);
	return g_built;
}

static int run_native(const char *c)
{
	const char *args[] = { c, TAWCROOT_STATIC_SHM_NAMES_BIN, NULL };
	return rh_run(TAWCROOT_STATIC_SHM_NAMES_BIN, args);
}

static int run_tawcroot(const char *c)
{
	const char *args[] = { "-r", FAKE_ROOTFS, "--",
			       "/bin/static_shm_names", c,
			       "/bin/static_shm_names", NULL };
	return rh_run(TAWCROOT_PROD_BIN, args);
}

#if defined(__ANDROID__)
# define NATIVE_EQ(c) ((void)0)
#else
# define NATIVE_EQ(c) test_int_eq(run_native(c), 42)
#endif

#define CASE(c)                                     \
	test(shm_names_##c)                         \
	{                                           \
		test_true(build_rootfs());          \
		NATIVE_EQ(#c);                      \
		test_int_eq(run_tawcroot(#c), 42);  \
	}

CASE(cross)
CASE(link_rename)
CASE(semopen)
CASE(ro_reopen)
CASE(ro_shared)
CASE(stat)
