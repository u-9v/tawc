/* SysV message queues through the IPC broker (include/ipc.h). Every
 * case runs one fixture natively (host only: Android has no SysV IPC;
 * that validates the fixture) and under production tawcroot, and both
 * must exit 42. Under tawcroot each case must also leave no broker
 * behind: every case removes its queues, so the broker exits once the
 * last process is gone. Cases are described in
 * programs/static_sysv_msg.c. */

#include <cleat/test.h>

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include "ipc.h"
#include "rootfs_helpers.h"

#ifndef TAWCROOT_TEST_TMPDIR
# define TAWCROOT_TEST_TMPDIR "/tmp"
#endif

#define FAKE_ROOTFS TAWCROOT_TEST_TMPDIR "/tawcroot-test-rootfs-sysv-msg"

static bool g_built;

static bool build_rootfs(void)
{
	if (g_built) return true;
	static const char *const bins[] = {
		TAWCROOT_STATIC_SYSV_MSG_BIN, NULL,
	};
	rh_rmrf(FAKE_ROOTFS);
	g_built = rh_build_rootfs(FAKE_ROOTFS, bins) &&
		  rh_mkdir_p(FAKE_ROOTFS "/proc", 0755);
	return g_built;
}

static int run_native(const char *c, const char *arg)
{
	const char *args[] = { c, arg, NULL };
	return rh_run(TAWCROOT_STATIC_SYSV_MSG_BIN, args);
}

/* Under tawcroot the guest's stdio goes to /dev/null and a file, not
 * our pipes: a broker spawned by the guest inherits them, and one left
 * running would hold cleat's capture pipe open forever. The file is
 * copied to our stderr. Binds /proc as production rootfs setups do. */
static int run_tawcroot(const char *c, const char *arg)
{
	const char *err = FAKE_ROOTFS "-stderr";
	pid_t pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_RDWR);
		int ef = open(err, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (dn < 0 || ef < 0) _exit(127);
		dup2(dn, 0);
		dup2(dn, 1);
		dup2(ef, 2);
		execl(TAWCROOT_PROD_BIN, TAWCROOT_PROD_BIN, "-r", FAKE_ROOTFS,
		      "-b", "/proc:proc", "--", "/bin/static_sysv_msg", c,
		      arg, (char *)NULL);
		_exit(127);
	}
	int st = 0;
	if (pid < 0 || waitpid(pid, &st, 0) != pid) return -1;
	FILE *f = fopen(err, "r");
	if (f) {
		char line[512];
		while (fgets(line, sizeof line, f)) fprintf(stderr, "    %s", line);
		fclose(f);
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Is a broker serving this rootfs? Connects to its abstract name,
 * "\0" IPC_SOCK_PREFIX "<uid>-<dev>-<ino>" (ipc_client.c sock_name). */
static bool broker_up(void)
{
	struct stat st;
	if (stat(FAKE_ROOTFS, &st) != 0) return false;
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	int n = snprintf(sa.sun_path + 1, sizeof sa.sun_path - 1,
			 IPC_SOCK_PREFIX "%ld-%ld-%ld", (long)getuid(),
			 (long)st.st_dev, (long)st.st_ino);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) return false;
	bool up = connect(fd, (struct sockaddr *)&sa,
			  (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
				      1 + n)) == 0;
	close(fd);
	return up;
}

/* The broker exits within ~2 s of the last process and object. */
static bool broker_gone(void)
{
	for (int i = 0; i < 200; i++) {
		if (!broker_up()) return true;
		struct timespec t = { 0, 10 * 1000 * 1000 };
		nanosleep(&t, NULL);
	}
	fprintf(stderr, "    IPC broker still up for " FAKE_ROOTFS "\n");
	return false;
}

#if defined(__ANDROID__)
# define NATIVE_EQ(c, a) ((void)0)
#else
# define NATIVE_EQ(c, a) test_int_eq(run_native(c, a), 42)
#endif

#define CASE(c)                                           \
	test(sysv_msg_##c)                                \
	{                                                 \
		test_true(build_rootfs());                \
		NATIVE_EQ(#c, NULL);                      \
		test_int_eq(run_tawcroot(#c, NULL), 42);  \
		test_true(broker_gone());                 \
	}

/* msgget */
CASE(get_private)
CASE(get_keyed)
CASE(stale_id)
CASE(perm)
/* msgsnd / msgrcv */
CASE(fifo)
CASE(types)
CASE(type_neg_order)
CASE(type_long_min)
CASE(noerror)
CASE(nowait)
CASE(full)
CASE(snd_einval)
CASE(rcv_einval)
CASE(efault)
CASE(snd_einval_first)
CASE(copy)
CASE(copy_noerror)
/* blocking */
CASE(block_rcv)
CASE(block_rcv_type)
CASE(block_snd)
CASE(block_snd_set)
CASE(multi_rcv)
CASE(eintr_rcv)
CASE(eintr_rcv_restart)
CASE(eintr_snd)
CASE(eintr_snd_restart)
CASE(stopcont_rcv)
CASE(stopcont_snd)
CASE(rmid_wakes_rcv)
CASE(rmid_wakes_snd)
/* msgctl */
CASE(stat_fields)
CASE(set)
CASE(set_bad_uid)
CASE(rmid)
CASE(ctl_einval)
CASE(ctl_ipc64)
CASE(ctl_info_negid)
CASE(info)
CASE(msg_info)
CASE(msg_stat)
CASE(proc_sysvipc)
/* processes */
CASE(persist_exit)
CASE(persist_kill)
CASE(exec_keep)

/* Two unrelated invocations share a keyed queue; the broker holds it
 * in between, and exits once the second removes it. */
test(sysv_msg_xproc)
{
	test_true(build_rootfs());
	char key[24];
	snprintf(key, sizeof key, "%ld", 0x5ad00000L | (getpid() & 0xfffff));
	int c, o;
#if !defined(__ANDROID__)
	c = run_native("xproc_create", key);
	o = run_native("xproc_open", key);
	run_native("rm_key", key);
	test_int_eq(c, 42);
	test_int_eq(o, 42);
#endif
	test_true(broker_gone());
	c = run_tawcroot("xproc_create", key);
	bool up = broker_up();
	o = run_tawcroot("xproc_open", key);
	if (c != 42 || o != 42) run_tawcroot("rm_key", key);
	test_int_eq(c, 42);
	test_true(up);
	test_int_eq(o, 42);
	test_true(broker_gone());
}

/* The broker a guest spawns keeps none of the guest's fds: with stdout
 * and an extra inheritable fd on pipes, a guest that leaves a queue
 * behind (so the broker stays up) must still let both pipes reach EOF
 * when it exits. Otherwise `$(cmd)`, ssh sessions or test.sh's lock fd
 * stay held for as long as the broker lives. */
test(sysv_msg_broker_fds)
{
	test_true(build_rootfs());
	test_true(broker_gone());
	char key[24];
	snprintf(key, sizeof key, "%ld", 0x5ae00000L | (getpid() & 0xfffff));
	int out[2], extra[2];
	test_int_eq(pipe2(out, O_CLOEXEC), 0);
	test_int_eq(pipe2(extra, O_CLOEXEC), 0);
	pid_t pid = fork();
	if (pid == 0) {
		int dn = open("/dev/null", O_RDWR);
		dup2(dn, 0);
		dup2(out[1], 1);
		dup2(dn, 2);
		dup2(extra[1], 9);   /* no CLOEXEC: the guest inherits it */
		execl(TAWCROOT_PROD_BIN, TAWCROOT_PROD_BIN, "-r", FAKE_ROOTFS,
		      "--", "/bin/static_sysv_msg", "xproc_create", key,
		      (char *)NULL);
		_exit(127);
	}
	close(out[1]);
	close(extra[1]);
	int st = 0;
	bool waited = waitpid(pid, &st, 0) == pid;
	bool up = broker_up();
	bool hup[2] = { false, false };
	int rfd[2] = { out[0], extra[0] };
	for (int i = 0; i < 2; i++) {
		struct pollfd p = { rfd[i], POLLIN, 0 };
		char b;
		hup[i] = poll(&p, 1, 1000) == 1 && read(rfd[i], &b, 1) == 0;
		close(rfd[i]);
	}
	int o = run_tawcroot("xproc_open", key);
	if (o != 42) run_tawcroot("rm_key", key);
	test_true(waited && WIFEXITED(st) && WEXITSTATUS(st) == 42);
	test_true(up);
	test_true(hup[0]);
	test_true(hup[1]);
	test_int_eq(o, 42);
	test_true(broker_gone());
}
