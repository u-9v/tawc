/* libc-level signals vs blocking waits (host glibc only; run natively
 * and under `tawcroot -r /`). argv[1] names a case:
 *
 *   cancel_ppoll       pthread_cancel of a thread in ppoll with a
 *                      sigfillset mask (SIGSYS in it)
 *   cancel_setlkw      pthread_cancel of a thread in F_SETLKW
 *   longjmp_accept     siglongjmp out of a SIGALRM handler that
 *                      interrupted a legacy accept; a second accept works
 *   fork_accept_eintr  a SIGUSR1 handler forks during accept (no
 *                      SA_RESTART): parent and child both see EINTR
 *   fork_accept_restart  same with SA_RESTART: the child exits from the
 *                      handler, the parent's accept completes
 *
 * Exit: 42 pass, 2 usage, 3..9 setup, 10..39 per-case failures. A 10 s
 * watchdog thread (all signals blocked) exits 99 if a case hangs. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__ANDROID__)
int main(void) { return 42; }
#else

static void sleep_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&t, &t) < 0 && errno == EINTR) {}
}

static void *watchdog(void *arg)
{
	(void)arg;
	sleep_ms(10000);
	fprintf(stderr, "dynamic_signal_waits: watchdog fired\n");
	_exit(99);
}

/* Join with a 3 s budget; 1 if it ended cancelled. */
static int joined_cancelled(pthread_t t)
{
	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += 3;
	void *rv = NULL;
	int e = pthread_timedjoin_np(t, &rv, &dl);
	if (e) {
		fprintf(stderr, "dynamic_signal_waits: join: %s\n",
			strerror(e));
		return 0;
	}
	return rv == PTHREAD_CANCELED;
}

static void *ppoll_thread(void *arg)
{
	(void)arg;
	sigset_t m;
	sigfillset(&m);
	ppoll(NULL, 0, NULL, &m);
	return NULL;
}

static int cancel_ppoll(void)
{
	pthread_t t;
	if (pthread_create(&t, NULL, ppoll_thread, NULL)) return 3;
	sleep_ms(100);
	pthread_cancel(t);
	return joined_cancelled(t) ? 42 : 10;
}

static int g_lock_fd;

static void *setlkw_thread(void *arg)
{
	(void)arg;
	struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	fcntl(g_lock_fd, F_SETLKW, &l);
	return NULL;
}

static int cancel_setlkw(void)
{
	g_lock_fd = memfd_create("signal-waits", 0);
	if (g_lock_fd < 0) return 3;
	int p[2];
	if (pipe(p)) return 4;
	pid_t holder = fork();
	if (holder == 0) {
		struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
		if (fcntl(g_lock_fd, F_SETLK, &l)) _exit(3);
		(void)!write(p[1], "x", 1);
		sleep_ms(5000);
		_exit(0);
	}
	char c;
	if (read(p[0], &c, 1) != 1) return 5;
	pthread_t t;
	if (pthread_create(&t, NULL, setlkw_thread, NULL)) return 6;
	sleep_ms(100);
	pthread_cancel(t);
	int ok = joined_cancelled(t);
	kill(holder, SIGKILL);
	waitpid(holder, NULL, 0);
	return ok ? 42 : 11;
}

/* ---- accept ---- */

static int listener(struct sockaddr_un *a, socklen_t *alen)
{
	int l = socket(AF_UNIX, SOCK_STREAM, 0);
	if (l < 0) return -1;
	struct sockaddr_un b = { .sun_family = AF_UNIX };
	if (bind(l, (struct sockaddr *)&b, sizeof(sa_family_t))) return -1;
	if (listen(l, 4)) return -1;
	*alen = sizeof *a;
	if (getsockname(l, (struct sockaddr *)a, alen)) return -1;
	return l;
}

/* Child: connect after `ms`, send 'x'. */
static pid_t client_after(const struct sockaddr_un *a, socklen_t alen,
			  long ms)
{
	pid_t pid = fork();
	if (pid == 0) {
		sleep_ms(ms);
		int c = socket(AF_UNIX, SOCK_STREAM, 0);
		if (c < 0 || connect(c, (const struct sockaddr *)a, alen))
			_exit(13);
		_exit(write(c, "x", 1) == 1 ? 0 : 14);
	}
	return pid;
}

static int child_rc(pid_t pid)
{
	int st;
	if (waitpid(pid, &st, 0) != pid) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static long raw_accept(int l)
{
#if defined(SYS_accept)
	return syscall(SYS_accept, l, NULL, NULL);
#else
	return accept4(l, NULL, NULL, 0);
#endif
}

/* An accepted fd reads 'x'. */
static int reads_x(long fd)
{
	char b = 0;
	int ok = fd >= 0 && read((int)fd, &b, 1) == 1 && b == 'x';
	if (fd >= 0) close((int)fd);
	return ok;
}

static sigjmp_buf g_jb;
static volatile sig_atomic_t g_hits;

static void on_alrm_jump(int s)
{
	(void)s;
	(void)getuid();
	g_hits++;
	siglongjmp(g_jb, 1);
}

static int longjmp_accept(void)
{
	struct sockaddr_un a;
	socklen_t alen;
	int l = listener(&a, &alen);
	if (l < 0) return 3;
	struct sigaction sa = { .sa_handler = on_alrm_jump };
	sigaction(SIGALRM, &sa, NULL);
	if (sigsetjmp(g_jb, 1) == 0) {
		struct itimerval it = { .it_value = { 0, 50000 } };
		setitimer(ITIMER_REAL, &it, NULL);
		long rv = raw_accept(l);
		fprintf(stderr, "dynamic_signal_waits: accept returned %ld\n",
			rv);
		return 20;
	}
	if (g_hits != 1) return 21;
	sigset_t cur;
	sigprocmask(SIG_BLOCK, NULL, &cur);
	if (sigismember(&cur, SIGALRM) || sigismember(&cur, SIGSYS))
		return 22;
	pid_t c = client_after(&a, alen, 50);
	if (c < 0) return 4;
	long fd = raw_accept(l);
	int ok = reads_x(fd);
	int crc = child_rc(c);
	if (!ok) {
		fprintf(stderr, "dynamic_signal_waits: 2nd accept %ld errno %d\n",
			fd, errno);
		return 23;
	}
	return crc ? 24 : 42;
}

static volatile int g_in_child;
static volatile pid_t g_forked;
static int g_child_exits_in_handler;

static void on_usr1_fork(int s)
{
	(void)s;
	(void)getuid();
	g_hits++;
	pid_t pid = fork();
	if (pid == 0) {
		g_in_child = 1;
		if (g_child_exits_in_handler) _exit(7);
		return;
	}
	g_forked = pid;
}

static int fork_accept(int restart)
{
	struct sockaddr_un a;
	socklen_t alen;
	int l = listener(&a, &alen);
	if (l < 0) return 3;
	g_child_exits_in_handler = restart;
	struct sigaction sa = { .sa_handler = on_usr1_fork,
				.sa_flags = restart ? SA_RESTART : 0 };
	sigaction(SIGUSR1, &sa, NULL);
	pid_t me = getpid();
	pid_t sig = fork();
	if (sig == 0) {
		sleep_ms(50);
		kill(me, SIGUSR1);
		_exit(0);
	}
	pid_t c = restart ? client_after(&a, alen, 200) : 0;
	long rv = raw_accept(l);
	int e = errno;
	if (g_in_child)
		_exit(rv == -1 && e == EINTR ? 7 : 8);
	child_rc(sig);
	int frc = g_forked > 0 ? child_rc(g_forked) : -1;
	if (g_hits != 1) return 30;
	if (frc != 7) {
		fprintf(stderr, "dynamic_signal_waits: forked child rc %d\n",
			frc);
		return 31;
	}
	if (!restart) {
		if (rv != -1 || e != EINTR) {
			fprintf(stderr, "dynamic_signal_waits: accept %ld"
				" errno %d\n", rv, e);
			return 32;
		}
		return 42;
	}
	int ok = reads_x(rv);
	int crc = child_rc(c);
	if (!ok) {
		fprintf(stderr, "dynamic_signal_waits: accept %ld errno %d\n",
			rv, e);
		return 33;
	}
	return crc ? 34 : 42;
}

int main(int argc, char **argv)
{
	if (argc < 2) return 2;
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &old);
	pthread_t wd;
	if (pthread_create(&wd, NULL, watchdog, NULL)) return 9;
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	const char *c = argv[1];
	if (!strcmp(c, "cancel_ppoll")) return cancel_ppoll();
	if (!strcmp(c, "cancel_setlkw")) return cancel_setlkw();
	if (!strcmp(c, "longjmp_accept")) return longjmp_accept();
	if (!strcmp(c, "fork_accept_eintr")) return fork_accept(0);
	if (!strcmp(c, "fork_accept_restart")) return fork_accept(1);
	return 2;
}

#endif
