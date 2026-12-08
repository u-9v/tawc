/* Signals vs blocking waits (wmww/tawc#27 and its siblings). argv[1]
 * names a case; each runs the same way natively and under tawcroot.
 * Handlers make a trapped syscall (getuid), so one run with SIGSYS
 * blocked dies by SIGSYS.
 *
 * Exit: 42 pass (skips print and pass), 2 bad usage, 3..9 setup,
 * 10..19 child/helper, 20..29 masked-wait reproducer, 30..39 NULL and
 * bad masks, 40..49 F_SETLKW, 50..59 SIGTERM kills, 90..99 accept,
 * 100..139 mask-table overflow (10 per stage). A 10 s watchdog
 * SIGKILLs a hung case. */

#include "fixture.h"

#define SIGKILL_  9
#define SIGUSR1_  10
#define SIGALRM_  14
#define SIGTERM_  15
#define SIGCONT_  18
#define SIGSTOP_  19
#define SIGURG_   23
#define SIGPROF_  27
#define SIGWINCH_ 28
#define SIGSYS_   31
#define BIT(s)    (1ULL << ((s) - 1))
#define ALL       (~0ULL)

#define SA_RESTART_  0x10000000UL
#define SA_RESTORER_ 0x04000000UL
#define EINTR_  4
#define ENOSYS_ 38

#ifndef __NR_epoll_pwait2
# define __NR_epoll_pwait2 441
#endif

struct ksigaction {
	void (*handler)(int);
	unsigned long flags;
	void (*restorer)(void);
	uint64_t mask;
};
struct ts { long sec, nsec; };
struct pollfd_ { int fd; short events, revents; };
struct pack { const uint64_t *p; unsigned long n; };
struct flock_ { short type, whence; long start, len; int pid; };
struct sun_ { unsigned short family; char path[108]; };

void fx_restorer(void);
#if defined(__x86_64__)
__asm__(".text\n.globl fx_restorer\nfx_restorer:\n"
	"	mov $15, %eax\n	syscall\n	hlt\n");
#else
__asm__(".text\n.globl fx_restorer\nfx_restorer:\n"
	"	mov x8, #139\n	svc #0\n	brk #0\n");
#endif

/* ---- small helpers ---- */

static unsigned long slen(const char *s)
{
	unsigned long n = 0;
	while (s[n]) n++;
	return n;
}

static void say(const char *s) { sys(__NR_write, 2, s, slen(s)); }

static void say_num(long v)
{
	char b[24];
	int i = 23;
	int neg = v < 0;
	unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
	b[i] = 0;
	do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) b[--i] = '-';
	say(b + i);
}

static void say_rv(const char *what, long rv)
{
	say("signal_waits: ");
	say(what);
	say(" rv=");
	say_num(rv);
	say("\n");
}

static void sleep_ms(long ms)
{
	struct ts t = { ms / 1000, (ms % 1000) * 1000000L };
	while (sys(__NR_nanosleep, &t, &t) == -EINTR_) {}
}

static volatile int g_hits;
static volatile long g_uid;

static void on_sig(int s)
{
	(void)s;
	g_uid = sys(__NR_getuid);
	g_hits++;
}

static long set_handler(int sig, void (*h)(int), unsigned long flags)
{
	struct ksigaction sa = { h, flags | SA_RESTORER_, fx_restorer, 0 };
	return sys(__NR_rt_sigaction, sig, &sa, 0, 8);
}

static long sigmask(int how, uint64_t set)
{
	return sys(__NR_rt_sigprocmask, how, &set, 0, 8);
}

static uint64_t cur_mask(void)
{
	uint64_t m = 0;
	sys(__NR_rt_sigprocmask, 0, 0, &m, 8);
	return m;
}

/* Child that sends `sig` to `target` after `ms`. */
static long signaller(long target, int sig, long ms)
{
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(ms);
		sys(__NR_kill, target, sig);
		fx_exit(0);
	}
	return pid;
}

/* ---- masked-wait reproducer (#27) ---- */

enum { K_PPOLL, K_PSELECT6, K_EPOLL_PWAIT, K_EPOLL_PWAIT2,
       K_RT_SIGSUSPEND, K_IO_PGETEVENTS };

static int repro(int kind, uint64_t mask)
{
	static const char *const names[] = { "ppoll", "pselect6",
		"epoll_pwait", "epoll_pwait2", "rt_sigsuspend",
		"io_pgetevents" };
	if (set_handler(SIGUSR1_, on_sig, 0) < 0) return 3;
	if (sigmask(0 /* SIG_BLOCK */, BIT(SIGUSR1_)) < 0) return 4;
	long ep = -1;
	unsigned long ctx = 0;
	if (kind == K_EPOLL_PWAIT || kind == K_EPOLL_PWAIT2) {
		ep = sys(__NR_epoll_create1, 0);
		if (ep < 0) return 5;
	}
	if (kind == K_IO_PGETEVENTS) {
		long rv = sys(__NR_io_setup, 1, &ctx);
		if (rv == -ENOSYS_) {
			say("signal_waits: io_setup ENOSYS, skipping\n");
			return 42;
		}
		if (rv < 0) { say_rv("io_setup", rv); return 6; }
	}
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = signaller(me, SIGUSR1_, 50);
	if (child < 0) return 7;

	struct ts t = { 5, 0 };
	struct pack pk = { &mask, 8 };
	char ev[64];
	long rv;
	switch (kind) {
	case K_PPOLL:
		rv = sys(__NR_ppoll, 0, 0, &t, &mask, 8);
		break;
	case K_PSELECT6:
		rv = sys(__NR_pselect6, 0, 0, 0, 0, &t, &pk);
		break;
	case K_EPOLL_PWAIT:
		rv = sys(__NR_epoll_pwait, ep, ev, 1, 5000, &mask, 8);
		break;
	case K_EPOLL_PWAIT2:
		rv = sys(__NR_epoll_pwait2, ep, ev, 1, &t, &mask, 8);
		break;
	case K_RT_SIGSUSPEND:
		rv = sys(__NR_rt_sigsuspend, &mask, 8);
		break;
	default:
		rv = sys(__NR_io_pgetevents, ctx, 1, 1, ev, &t, &pk);
		break;
	}
	int crc = fx_wait(child);
	if (ctx) sys(__NR_io_destroy, ctx);
	if (ep >= 0) sys(__NR_close, ep);
	if (rv == -ENOSYS_ &&
	    (kind == K_EPOLL_PWAIT2 || kind == K_IO_PGETEVENTS)) {
		say("signal_waits: ");
		say(names[kind]);
		say(" ENOSYS, skipping\n");
		return 42;
	}
	if (rv != -EINTR_) { say_rv(names[kind], rv); return 20; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 21; }
	if (g_uid < 0) return 22;
	uint64_t m = cur_mask();
	if (!(m & BIT(SIGUSR1_)) || (m & BIT(SIGSYS_))) return 23;
	if (crc != 0) return 10;
	return 42;
}

/* ---- NULL and bad masks ---- */

static int null_mask(void)
{
	struct ts zero = { 0, 0 };
	char ev[64];
	long ep = sys(__NR_epoll_create1, 0);
	if (ep < 0) return 5;
	long rv;
	if ((rv = sys(__NR_ppoll, 0, 0, &zero, 0, 8)) != 0) {
		say_rv("ppoll NULL", rv); return 30;
	}
	if ((rv = sys(__NR_epoll_pwait, ep, ev, 1, 0, 0, 8)) != 0) {
		say_rv("epoll_pwait NULL", rv); return 31;
	}
	if ((rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, 0)) != 0) {
		say_rv("pselect6 NULL pack", rv); return 32;
	}
	struct pack np = { 0, 8 };
	if ((rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, &np)) != 0) {
		say_rv("pselect6 {NULL,8}", rv); return 33;
	}
	rv = sys(__NR_epoll_pwait2, ep, ev, 1, &zero, 0, 8);
	if (rv != 0 && rv != -ENOSYS_) {
		say_rv("epoll_pwait2 NULL", rv); return 34;
	}
	/* A ready fd still reports through a masked wait. */
	int p[2];
	if (sys(__NR_pipe2, p, 0) < 0) return 6;
	sys(__NR_write, p[1], "x", 1);
	uint64_t m = BIT(SIGSYS_);
	struct pollfd_ pf = { p[0], 1 /* POLLIN */, 0 };
	if ((rv = sys(__NR_ppoll, &pf, 1, &zero, &m, 8)) != 1 ||
	    pf.revents != 1) {
		say_rv("ppoll ready", rv); return 35;
	}
	pf.revents = 0;
	if ((rv = sys(__NR_ppoll, &pf, 1, &zero, 0, 8)) != 1 ||
	    pf.revents != 1) {
		say_rv("ppoll ready NULL", rv); return 36;
	}
	return 42;
}

static int mask_errors(void)
{
	struct ts zero = { 0, 0 };
	uint64_t m = BIT(SIGSYS_);
	long rv;
	if ((rv = sys(__NR_ppoll, 0, 0, &zero, 8, 8)) != -14 /* EFAULT */) {
		say_rv("ppoll bad mask", rv); return 37;
	}
	if ((rv = sys(__NR_ppoll, 0, 0, &zero, &m, 4)) != -22 /* EINVAL */) {
		say_rv("ppoll bad size", rv); return 38;
	}
	struct pack bp = { &m, 4 };
	if ((rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, &bp)) != -22) {
		say_rv("pselect6 bad size", rv); return 39;
	}
	return 42;
}

/* ---- mask table overflow: >127 distinct masks, then handoffs ---- */

static int mask_overflow(void)
{
	struct ts zero = { 0, 0 };
	for (uint64_t i = 1; i <= 140; i++) {
		uint64_t m = BIT(SIGSYS_) | (i << 34);
		long rv = sys(__NR_ppoll, 0, 0, &zero, &m, 8);
		if (rv != 0) { say_rv("overflow ppoll", rv); return 100; }
	}
	struct pack np = { 0, 8 };
	long rv = sys(__NR_pselect6, 0, 0, 0, 0, &zero, &np);
	if (rv != 0) { say_rv("overflow pselect6 {NULL,8}", rv); return 101; }
	static const struct { int kind; uint64_t extra; } st[] = {
		{ K_PPOLL, 0 },
		{ K_PSELECT6, BIT(SIGURG_) },
		{ K_EPOLL_PWAIT, BIT(SIGWINCH_) },
		{ K_RT_SIGSUSPEND, BIT(SIGPROF_) },
	};
	for (int s = 0; s < 4; s++) {
		int r = repro(st[s].kind, ALL & ~BIT(SIGUSR1_) & ~st[s].extra);
		if (r == 42) continue;
		say_rv("overflow stage", s);
		return r >= 20 && r < 30 ? 100 + 10 * (s + 1) + (r - 20) : r;
	}
	return 42;
}

/* ---- F_SETLKW ---- */

/* A regular file to lock (argv[2]): Android's shell domain may not
 * lock memfds. */
static const char *g_lock_path;

static long make_memfd(void)
{
	if (!g_lock_path) return -2;
	return fx_open(g_lock_path, O_RDWR | O_CREAT, 0600);
}

static int setlkw(unsigned long flags)
{
	long fd = make_memfd();
	if (fd < 0) { say_rv("open lock file", fd); return 3; }
	int p[2];
	if (sys(__NR_pipe2, p, 0) < 0) return 4;
	long child = fx_fork();
	if (child == 0) {
		struct flock_ l = { 1 /* F_WRLCK */, 0, 0, 0, 0 };
		if (sys(__NR_fcntl, fd, 6 /* F_SETLK */, &l) < 0) fx_exit(3);
		sys(__NR_write, p[1], "x", 1);
		sleep_ms(300);
		fx_exit(0);
	}
	char c;
	if (sys(__NR_read, p[0], &c, 1) != 1) return 11;
	if (set_handler(SIGALRM_, on_sig, flags) < 0) return 5;
	g_hits = 0;
	long it[4] = { 0, 0, 0, 50000 };
	if (sys(__NR_setitimer, 0 /* ITIMER_REAL */, it, 0) < 0) return 6;
	struct flock_ l = { 1, 0, 0, 0, 0 };
	long rv = sys(__NR_fcntl, fd, 7 /* F_SETLKW */, &l);
	long off[4] = { 0 };
	sys(__NR_setitimer, 0, off, 0);
	int crc = fx_wait(child);
	long want = flags & SA_RESTART_ ? 0 : -EINTR_;
	if (rv != want) { say_rv("F_SETLKW", rv); return 40; }
	if (g_hits != 1) { say_rv("handler hits", g_hits); return 41; }
	if (crc != 0) return 12;
	return 42;
}

/* ---- listening socket ---- */

static long listener(struct sun_ *addr, long *alen)
{
	long l = sys(__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
	if (l < 0) return l;
	struct sun_ a = { 1, { 0 } };
	long rv = sys(__NR_bind, l, &a, 2);   /* autobind */
	if (rv < 0) return rv;
	if ((rv = sys(__NR_listen, l, 4)) < 0) return rv;
	int n = sizeof *addr;
	if ((rv = sys(__NR_getsockname, l, addr, &n)) < 0) return rv;
	*alen = n;
	return l;
}

/* Client child: connect, send 'x', expect 'y'. */
static int client(const struct sun_ *addr, long alen)
{
	long c = sys(__NR_socket, 1, 1, 0);
	if (c < 0) return 13;
	if (sys(__NR_connect, c, addr, alen) < 0) return 14;
	if (sys(__NR_write, c, "x", 1) != 1) return 15;
	char b = 0;
	if (sys(__NR_read, c, &b, 1) != 1 || b != 'y') return 16;
	return 0;
}

/* ---- SIGTERM default action vs a blocked call ---- */

enum { B_SETLKW, B_ACCEPT4, B_PPOLL, B_ACCEPT };

static int term_kill(int kind)
{
	long fd = -1, l = -1;
	struct sun_ addr;
	long alen;
	if (kind == B_SETLKW) {
		fd = make_memfd();
		if (fd < 0) { say_rv("open lock file", fd); return 3; }
		struct flock_ lk = { 1, 0, 0, 0, 0 };
		if (sys(__NR_fcntl, fd, 6, &lk) < 0) return 4;
	}
	if (kind == B_ACCEPT4 || kind == B_ACCEPT) {
		l = listener(&addr, &alen);
		if (l < 0) { say_rv("listener", l); return 5; }
	}
	long child = fx_fork();
	if (child == 0) {
		struct flock_ lk = { 1, 0, 0, 0, 0 };
		uint64_t m = BIT(SIGSYS_) | BIT(SIGUSR1_);
		switch (kind) {
		case B_SETLKW: sys(__NR_fcntl, fd, 7, &lk); break;
		case B_ACCEPT4: sys(__NR_accept4, l, 0, 0, 0); break;
		case B_PPOLL: sys(__NR_ppoll, 0, 0, 0, &m, 8); break;
#if defined(__NR_accept)
		case B_ACCEPT: sys(__NR_accept, l, 0, 0); break;
#endif
		}
		fx_exit(9);
	}
	if (child < 0) return 6;
	sleep_ms(150);
	sys(__NR_kill, child, SIGTERM_);
	int st = 0;
	for (int i = 0; i < 40; i++) {
		long r = sys(__NR_wait4, child, &st, 1 /* WNOHANG */, 0);
		if (r == child) {
			if ((st & 0x7f) == SIGTERM_) return 42;
			say_rv("blocker status", st);
			return (st & 0x7f) ? 52 : 51;
		}
		sleep_ms(50);
	}
	say("signal_waits: blocker ignored SIGTERM\n");
	sys(__NR_kill, child, SIGKILL_);
	sys(__NR_wait4, child, &st, 0, 0);
	return 50;
}

/* ---- accept / accept4 vs signals ---- */

static long do_accept(int legacy, long l, void *addr, int *alen)
{
#if defined(__NR_accept)
	if (legacy) return sys(__NR_accept, l, addr, alen);
#else
	(void)legacy;
#endif
	return sys(__NR_accept4, l, addr, alen, 0);
}

enum { A_EINTR, A_RESTART, A_STOPCONT };

static int accept_case(int legacy, int mode)
{
#if !defined(__NR_accept)
	if (legacy) {
		say("signal_waits: no legacy accept here, skipping\n");
		return 42;
	}
#endif
	struct sun_ addr;
	long alen;
	long l = listener(&addr, &alen);
	if (l < 0) { say_rv("listener", l); return 3; }
	if (set_handler(SIGUSR1_, on_sig, mode == A_RESTART ? SA_RESTART_ : 0)
	    < 0)
		return 4;
	g_hits = 0;
	long me = sys(__NR_getpid);
	long child = fx_fork();
	if (child == 0) {
		sleep_ms(50);
		if (mode == A_STOPCONT) {
			sys(__NR_kill, me, SIGSTOP_);
			sleep_ms(100);
			sys(__NR_kill, me, SIGCONT_);
		} else {
			sys(__NR_kill, me, SIGUSR1_);
		}
		if (mode == A_EINTR) fx_exit(0);
		sleep_ms(100);
		fx_exit(client(&addr, alen));
	}
	if (child < 0) return 5;
	struct sun_ peer;
	int plen = sizeof peer;
	peer.family = 0xffff;
	long rv = do_accept(legacy, l, &peer, &plen);
	if (mode == A_EINTR) {
		int crc = fx_wait(child);
		if (rv != -EINTR_) { say_rv("accept", rv); return 90; }
		if (g_hits != 1) return 91;
		return crc ? 10 : 42;
	}
	if (rv < 0) {
		say_rv("accept", rv);
		sys(__NR_kill, child, SIGKILL_);
		fx_wait(child);
		return 92;
	}
	char b = 0;
	long n = sys(__NR_read, rv, &b, 1);
	sys(__NR_write, rv, "y", 1);
	int crc = fx_wait(child);
	if (n != 1 || b != 'x') return 93;
	if (crc) { say_rv("client", crc); return 94; }
	if (g_hits != (mode == A_RESTART)) { say_rv("hits", g_hits); return 95; }
	if (peer.family != 1 || plen != 2) {
		say_rv("peer family", peer.family);
		say_rv("peer len", plen);
		return 96;
	}
	return 42;
}

/* ---- driver ---- */

static int run(const char *c)
{
	if (fx_streq(c, "ppoll")) return repro(K_PPOLL, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "pselect6"))
		return repro(K_PSELECT6, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "epoll_pwait"))
		return repro(K_EPOLL_PWAIT, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "epoll_pwait2"))
		return repro(K_EPOLL_PWAIT2, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "rt_sigsuspend"))
		return repro(K_RT_SIGSUSPEND, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "io_pgetevents"))
		return repro(K_IO_PGETEVENTS, ALL & ~BIT(SIGUSR1_));
	if (fx_streq(c, "null_mask")) return null_mask();
	if (fx_streq(c, "mask_errors")) return mask_errors();
	if (fx_streq(c, "mask_overflow")) return mask_overflow();
	if (fx_streq(c, "setlkw_eintr")) return setlkw(0);
	if (fx_streq(c, "setlkw_restart")) return setlkw(SA_RESTART_);
	if (fx_streq(c, "term_setlkw")) return term_kill(B_SETLKW);
	if (fx_streq(c, "term_accept4")) return term_kill(B_ACCEPT4);
	if (fx_streq(c, "term_ppoll")) return term_kill(B_PPOLL);
	if (fx_streq(c, "term_accept")) {
#if defined(__NR_accept)
		return term_kill(B_ACCEPT);
#else
		say("signal_waits: no legacy accept here, skipping\n");
		return 42;
#endif
	}
	if (fx_streq(c, "accept4_eintr")) return accept_case(0, A_EINTR);
	if (fx_streq(c, "accept4_restart")) return accept_case(0, A_RESTART);
	if (fx_streq(c, "accept4_stopcont")) return accept_case(0, A_STOPCONT);
	if (fx_streq(c, "accept_eintr")) return accept_case(1, A_EINTR);
	if (fx_streq(c, "accept_restart")) return accept_case(1, A_RESTART);
	if (fx_streq(c, "accept_stopcont")) return accept_case(1, A_STOPCONT);
	return 2;
}

int fixture(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc < 2) return 2;
	if (argc >= 3) g_lock_path = argv[2];
	long me = sys(__NR_getpid);
	long wd = fx_fork();
	if (wd == 0) {
		sleep_ms(10000);
		say("signal_waits: watchdog fired\n");
		sys(__NR_kill, me, SIGKILL_);
		fx_exit(0);
	}
	int rc = run(argv[1]);
	if (wd > 0) {
		sys(__NR_kill, wd, SIGKILL_);
		sys(__NR_wait4, wd, 0, 0, 0);
	}
	return rc;
}
