/* POSIX /dev/shm names across processes (shm.h, ipc-broker.md). Runs
 * natively (host) and under tawcroot; argv[1] is the case, argv[2] the
 * path of this binary as the guest sees it (for re-exec). Exits 42 on
 * success, the failing line's number + 100 (mod 256, never 42) else.
 *
 *   cross        a child exec'd from here opens a name we created,
 *                sees our data and writes back; after unlink, ENOENT
 *   link_rename  link/rename/unlink act on names, a segment outlives
 *                its name while held; NOREPLACE; EXDEV off /dev/shm
 *   semopen      glibc sem_open's shape: create a temp name, link it
 *                into place, unlink the temp; another process opens it
 *   ro_reopen    an O_RDONLY reopen of our own segment is read-only
 *                and shares the data
 *   ro_shared    the same after another process opened it too: data is
 *                shared (on Android the fd may stay O_RDWR)
 *   stat         the mode given at create is the name's mode
 */

#include "fixture.h"

#define O_RDONLY_ 0
#define O_RDWR_   2
#define O_CREAT_  0100
#define O_EXCL_   0200
#define O_CLOEXEC_ 02000000
#define F_GETFL_  3
#define RENAME_NOREPLACE_ 1

static int g_line;
#define CHECK(c) do { if (!(c)) { g_line = __LINE__; return 0; } } while (0)

static char **g_argv;

static long sopen(const char *n, int flags, int mode)
{
	return sys(__NR_openat, -100, n, flags, mode);
}

static int sread(long fd, char *buf, int n, long off)
{
	return (int)sys(__NR_pread64, fd, buf, n, off);
}

static int eq(const char *a, const char *b, int n)
{
	for (int i = 0; i < n; i++) if (a[i] != b[i]) return 0;
	return 1;
}

/* Run this binary with `arg` in a child; its exit code. */
static int run_child(const char *arg)
{
	long pid = fx_fork();
	if (pid == 0) {
		char *argv[] = { g_argv[0], (char *)arg, g_argv[2], 0 };
		char *envp[] = { 0 };
		sys(__NR_execve, g_argv[2], argv, envp);
		fx_exit(99);
	}
	return fx_wait(pid);
}

static int c_child_rw(void)
{
	long fd = sopen("/dev/shm/tw-cross", O_RDWR_, 0);
	CHECK(fd >= 0);
	char b[5];
	CHECK(sread(fd, b, 5, 0) == 5 && eq(b, "hello", 5));
	CHECK(sys(__NR_pwrite64, fd, "world", 5, 0) == 5);
	return 1;
}

static int c_child_gone(void)
{
	CHECK(sopen("/dev/shm/tw-cross", O_RDWR_, 0) == -2);
	return 1;
}

static int c_cross(void)
{
	long fd = sopen("/dev/shm/tw-cross", O_RDWR_ | O_CREAT_ | O_EXCL_,
			0600);
	CHECK(fd >= 0);
	CHECK(sys(__NR_pwrite64, fd, "hello", 5, 0) == 5);
	CHECK(run_child("child_rw") == 42);
	char b[5];
	CHECK(sread(fd, b, 5, 0) == 5 && eq(b, "world", 5));
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/tw-cross", 0) == 0);
	CHECK(run_child("child_gone") == 42);
	return 1;
}

static int c_link_rename(void)
{
	long fd = sopen("/dev/shm/tw-l1", O_RDWR_ | O_CREAT_ | O_EXCL_, 0600);
	CHECK(fd >= 0);
	CHECK(sys(__NR_pwrite64, fd, "abc", 3, 0) == 3);
	CHECK(sys(__NR_linkat, -100, "/dev/shm/tw-l1", -100,
		  "/dev/shm/tw-l2", 0) == 0);
	CHECK(sys(__NR_linkat, -100, "/dev/shm/tw-l1", -100,
		  "/dev/shm/tw-l2", 0) == -17);
	CHECK(sys(__NR_renameat2, -100, "/dev/shm/tw-l2", -100,
		  "/dev/shm/tw-l3", 0) == 0);
	CHECK(sys(__NR_renameat2, -100, "/dev/shm/tw-l3", -100,
		  "/dev/shm/tw-l1", RENAME_NOREPLACE_) == -17);
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/tw-l1", 0) == 0);
	long f3 = sopen("/dev/shm/tw-l3", O_RDWR_, 0);
	CHECK(f3 >= 0);
	char b[3];
	CHECK(sread(f3, b, 3, 0) == 3 && eq(b, "abc", 3));
	CHECK(sys(__NR_renameat2, -100, "/dev/shm/tw-l3", -100,
		  "/tw-outside", 0) == -18);
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/tw-l3", 0) == 0);
	CHECK(sopen("/dev/shm/tw-l3", O_RDWR_, 0) == -2);
	CHECK(sread(fd, b, 3, 0) == 3);
	return 1;
}

static int c_child_sem(void)
{
	long fd = sopen("/dev/shm/sem.tw-final", O_RDWR_, 0);
	CHECK(fd >= 0);
	char b[4];
	CHECK(sread(fd, b, 4, 0) == 4 && eq(b, "sem!", 4));
	return 1;
}

static int c_semopen(void)
{
	long fd = sopen("/dev/shm/sem.tw-tmp", O_RDWR_ | O_CREAT_ | O_EXCL_,
			0600);
	CHECK(fd >= 0);
	CHECK(sys(__NR_pwrite64, fd, "sem!", 4, 0) == 4);
	CHECK(sys(__NR_linkat, -100, "/dev/shm/sem.tw-tmp", -100,
		  "/dev/shm/sem.tw-final", 0) == 0);
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/sem.tw-tmp", 0) == 0);
	CHECK(run_child("child_sem") == 42);
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/sem.tw-final", 0) == 0);
	return 1;
}

static int c_ro_reopen(void)
{
	long a = sopen("/dev/shm/tw-ro", O_RDWR_ | O_CREAT_ | O_EXCL_, 0600);
	CHECK(a >= 0);
	CHECK(sys(__NR_pwrite64, a, "data", 4, 0) == 4);
	long b = sopen("/dev/shm/tw-ro", O_RDONLY_, 0);
	CHECK(b >= 0);
	CHECK((sys(__NR_fcntl, b, F_GETFL_) & 3) == O_RDONLY_);
	CHECK(sys(__NR_write, b, "x", 1) == -9);
	CHECK(sys(__NR_pwrite64, a, "DA", 2, 0) == 2);
	char buf[4];
	CHECK(sread(b, buf, 4, 0) == 4 && eq(buf, "DAta", 4));
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/tw-ro", 0) == 0);
	return 1;
}

static int c_child_hold(void)
{
	long fd = sopen("/dev/shm/tw-sh", O_RDWR_, 0);
	CHECK(fd >= 0);
	CHECK(sys(__NR_pwrite64, fd, "kid", 3, 0) == 3);
	return 1;
}

static int c_ro_shared(void)
{
	long a = sopen("/dev/shm/tw-sh", O_RDWR_ | O_CREAT_ | O_EXCL_, 0600);
	CHECK(a >= 0);
	CHECK(run_child("child_hold") == 42);
	long b = sopen("/dev/shm/tw-sh", O_RDONLY_, 0);
	CHECK(b >= 0);
	char buf[3];
	CHECK(sread(b, buf, 3, 0) == 3 && eq(buf, "kid", 3));
	CHECK(sys(__NR_pwrite64, a, "mom", 3, 0) == 3);
	CHECK(sread(b, buf, 3, 0) == 3 && eq(buf, "mom", 3));
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/tw-sh", 0) == 0);
	return 1;
}

struct kstat_mode { char pad[16]; unsigned int mode_x86; };

static int c_stat(void)
{
	long a = sopen("/dev/shm/tw-st", O_RDWR_ | O_CREAT_ | O_EXCL_ |
		       O_CLOEXEC_, 0640);
	CHECK(a >= 0);
	/* statx: mode at offset 28 (u16), the same on both arches. */
	unsigned char sx[256];
	CHECK(sys(__NR_statx, -100, "/dev/shm/tw-st", 0, 0x2 /* MODE */,
		  sx) == 0);
	unsigned int mode = (unsigned int)sx[28] | (unsigned int)sx[29] << 8;
	CHECK((mode & 07777) == 0640);
	CHECK((mode & 0170000) == 0100000);
	CHECK(sys(__NR_unlinkat, -100, "/dev/shm/tw-st", 0) == 0);
	return 1;
}

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 3) return 2;
	g_argv = argv;
	static const struct { const char *n; int (*f)(void); } cases[] = {
		{ "cross", c_cross }, { "child_rw", c_child_rw },
		{ "child_gone", c_child_gone },
		{ "link_rename", c_link_rename }, { "semopen", c_semopen },
		{ "child_sem", c_child_sem }, { "ro_reopen", c_ro_reopen },
		{ "ro_shared", c_ro_shared }, { "child_hold", c_child_hold },
		{ "stat", c_stat },
	};
	for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		if (!fx_streq(argv[1], cases[i].n)) continue;
		if (cases[i].f()) return 42;
		int code = 100 + g_line % 150;
		return code == 42 ? 43 : code;
	}
	return 3;
}
