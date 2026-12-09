/* SysV message queues (include/ipc.h; notes/tawcroot/ipc-broker.md).
 * argv[1] names a case; each runs the same way natively and under
 * tawcroot (Android kernels have no SysV IPC: there only the latter).
 * Cases follow LTP's msgget/msgsnd/msgrcv/msgctl tests and the
 * kernel's ipc/msg.c. Every case removes the queues it made, so the
 * broker can exit after it.
 *
 * argv[2]: a key, for the cases that share one across invocations.
 *
 * Exit: 42 pass (skips print and pass), 1 a check failed (stderr says
 * which), 2 bad usage. A 10 s watchdog SIGKILLs a hung case. */

#include "fixture.h"

#include <linux/ipc.h>
#include <linux/msg.h>
#include <asm/msgbuf.h>

#define SIGKILL_ 9
#define SIGUSR1_ 10
#define SIGCONT_ 18
#define SIGSTOP_ 19
#define SA_RESTART_  0x10000000UL
#define SA_RESTORER_ 0x04000000UL

#define EPERM_  1
#define ENOENT_ 2
#define EINTR_  4
#define E2BIG_  7
#define EAGAIN_ 11
#define EACCES_ 13
#define EFAULT_ 14
#define EEXIST_ 17
#define EINVAL_ 22
#define ENOSYS_ 38
#define ENOMSG_ 42
#define EIDRM_  43

#ifndef MSG_COPY
# define MSG_COPY 040000
#endif
#ifndef MSG_STAT_ANY
# define MSG_STAT_ANY 13
#endif

/* Linux defaults (include/uapi/linux/msg.h); assumes untuned sysctls. */
#define L_MSGMAX  8192
#define L_MSGMNB  16384
#define L_MSGMNI  32000
#define L_MSGPOOL (L_MSGMNI * L_MSGMNB / 1024)
#define L_MNI     32768   /* IPCMNI: id = seq * L_MNI + index */

struct ksigaction {
	void (*handler)(int);
	unsigned long flags;
	void (*restorer)(void);
	uint64_t mask;
};
struct ts { long sec, nsec; };

void fx_restorer(void);
#if defined(__x86_64__)
__asm__(".text\n.globl fx_restorer\nfx_restorer:\n"
	"	mov $15, %eax\n	syscall\n	hlt\n");
#else
__asm__(".text\n.globl fx_restorer\nfx_restorer:\n"
	"	mov x8, #139\n	svc #0\n	brk #0\n");
#endif

/* ---- output ---- */

static const char *g_case = "?";

static unsigned long slen(const char *s)
{
	unsigned long n = 0;
	while (s[n]) n++;
	return n;
}

static void say(const char *s) { sys(__NR_write, 2, s, slen(s)); }

static void fmt_num(char *b, long v)
{
	char t[24];
	int i = 23;
	int neg = v < 0;
	unsigned long u = neg ? -(unsigned long)v : (unsigned long)v;
	t[i] = 0;
	do { t[--i] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) t[--i] = '-';
	int j = 0;
	while ((b[j] = t[i + j])) j++;
}

static void say_num(long v)
{
	char b[24];
	fmt_num(b, v);
	say(b);
}

static void fail_head(int line)
{
	say("sysv_msg: ");
	say(g_case);
	say(": line ");
	say_num(line);
	say(": ");
}

static void fail_true(int line, const char *what)
{
	fail_head(line);
	say(what);
	say("\n");
}

static void fail_eq(int line, const char *what, long got, long want)
{
	fail_head(line);
	say(what);
	say(" = ");
	say_num(got);
	say(", want ");
	say_num(want);
	say("\n");
}

#define CHECK(c)                                             \
	do {                                                 \
		if (!(c)) { fail_true(__LINE__, #c); return 1; } \
	} while (0)
#define CHECK_EQ(a, b)                                               \
	do {                                                         \
		long a_ = (long)(a), b_ = (long)(b);                 \
		if (a_ != b_) { fail_eq(__LINE__, #a, a_, b_); return 1; } \
	} while (0)

static void skip(const char *why)
{
	say("sysv_msg: ");
	say(g_case);
	say(": skipping: ");
	say(why);
	say("\n");
}

/* ---- small helpers ---- */

static void sleep_ms(long ms)
{
	struct ts t = { ms / 1000, (ms % 1000) * 1000000L };
	while (sys(__NR_nanosleep, &t, &t) == -EINTR_) {}
}

static long mono_ms(void)
{
	struct ts t = { 0, 0 };
	sys(__NR_clock_gettime, 1 /* MONOTONIC */, &t);
	return t.sec * 1000 + t.nsec / 1000000;
}

static long real_sec(void)
{
	struct ts t = { 0, 0 };
	sys(__NR_clock_gettime, 0 /* REALTIME */, &t);
	return t.sec;
}

static int mem_eq(const void *a, const void *b, unsigned long n)
{
	const unsigned char *x = a, *y = b;
	while (n--) if (*x++ != *y++) return 0;
	return 1;
}

static long parse_long(const char *s)
{
	long v = 0;
	int neg = *s == '-';
	if (neg) s++;
	while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
	return neg ? -v : v;
}

static volatile int g_hits;
static volatile long g_uid;

static void on_sig(int s)
{
	(void)s;
	g_uid = sys(__NR_getuid);   /* a trapped call in the handler */
	g_hits++;
}

static long set_handler(int sig, void (*h)(int), unsigned long flags)
{
	struct ksigaction sa = { h, flags | SA_RESTORER_, fx_restorer, 0 };
	return sys(__NR_rt_sigaction, sig, &sa, 0, 8);
}

/* ---- msg wrappers ---- */

struct mbuf {
	long mtype;
	char mtext[L_MSGMAX + 64];
};

static long g_ids[16];
static int g_nids;

/* Remembered for the final IPC_RMID sweep. */
static long track(long id)
{
	if (id >= 0 && g_nids < 16) g_ids[g_nids++] = id;
	return id;
}

static void cleanup(void)
{
	for (int i = 0; i < g_nids; i++)
		sys(__NR_msgctl, g_ids[i], IPC_RMID, 0);
	g_nids = 0;
}

static long q_new(int mode) { return track(sys(__NR_msgget, IPC_PRIVATE, mode)); }
static long q_rm(long id) { return sys(__NR_msgctl, id, IPC_RMID, 0); }
static long q_stat(long id, struct msqid64_ds *ds)
{
	return sys(__NR_msgctl, id, IPC_STAT, ds);
}

static long q_set_qbytes(long id, unsigned long qbytes)
{
	struct msqid64_ds ds;
	long rv = q_stat(id, &ds);
	if (rv < 0) return rv;
	ds.msg_qbytes = qbytes;
	return sys(__NR_msgctl, id, IPC_SET, &ds);
}

static long snd(long id, long type, const char *text, long len, long flags)
{
	static struct mbuf b;
	b.mtype = type;
	for (long i = 0; i < len && i < (long)sizeof b.mtext; i++)
		b.mtext[i] = text ? text[i] : (char)('a' + i % 26);
	return sys(__NR_msgsnd, id, &b, len, flags);
}

static long rcv(long id, struct mbuf *b, long size, long type, long flags)
{
	b->mtype = -12345;
	return sys(__NR_msgrcv, id, b, size, type, flags);
}

static long q_qnum(long id)
{
	struct msqid64_ds ds;
	long rv = q_stat(id, &ds);
	return rv < 0 ? rv : (long)ds.msg_qnum;
}

static long my_key(void)
{
	return 0x5ac00000L | (sys(__NR_getpid) & 0xfffff);
}

/* Child that sends `type` with `text` to `id` after `ms`. */
static long sender(long id, long type, const char *text, long ms)
{
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(ms);
		fx_exit(snd(id, type, text, slen(text), 0) == 0 ? 0 : 10);
	}
	return pid;
}

/* ---------------- msgget ---------------- */

static int get_private(void)
{
	long t0 = real_sec();
	long a = q_new(IPC_CREAT | 0640), b = q_new(0600);
	CHECK(a >= 0);
	CHECK(b >= 0);
	CHECK(a != b);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(a, &ds), 0);
	CHECK_EQ(ds.msg_perm.key, IPC_PRIVATE);
	CHECK_EQ(ds.msg_perm.mode & 0777, 0640);
	CHECK_EQ(ds.msg_perm.uid, sys(__NR_geteuid));
	CHECK_EQ(ds.msg_perm.cuid, sys(__NR_geteuid));
	CHECK_EQ(ds.msg_perm.gid, sys(__NR_getegid));
	CHECK_EQ(ds.msg_perm.cgid, sys(__NR_getegid));
	CHECK_EQ(ds.msg_perm.seq, a / L_MNI);
	CHECK_EQ(ds.msg_qbytes, L_MSGMNB);
	CHECK_EQ(ds.msg_qnum, 0);
	CHECK_EQ(ds.msg_cbytes, 0);
	CHECK_EQ(ds.msg_lspid, 0);
	CHECK_EQ(ds.msg_lrpid, 0);
	CHECK_EQ(ds.msg_stime, 0);
	CHECK_EQ(ds.msg_rtime, 0);
	CHECK(ds.msg_ctime >= t0 && ds.msg_ctime <= real_sec() + 1);
	CHECK_EQ(q_stat(b, &ds), 0);
	CHECK_EQ(ds.msg_perm.mode & 0777, 0600);
	/* Bits outside 0777 in msgflg don't reach the mode. */
	long c = q_new(IPC_CREAT | 07777);
	CHECK(c >= 0);
	CHECK_EQ(q_stat(c, &ds), 0);
	CHECK_EQ(ds.msg_perm.mode & 07777, 0777);
	CHECK_EQ(q_rm(a), 0);
	CHECK_EQ(q_rm(b), 0);
	CHECK_EQ(q_rm(c), 0);
	return 42;
}

static int get_keyed(void)
{
	long key = my_key();
	long id = track(sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0600));
	CHECK(id >= 0);
	CHECK_EQ(sys(__NR_msgget, key, 0), id);
	CHECK_EQ(sys(__NR_msgget, key, 0600), id);
	CHECK_EQ(sys(__NR_msgget, key, IPC_CREAT | 0600), id);
	CHECK_EQ(sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0600), -EEXIST_);
	CHECK_EQ(sys(__NR_msgget, key, IPC_EXCL), id); /* EXCL alone: ignored */
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_perm.key, (int)key);
	/* A different key is a different queue. */
	CHECK_EQ(sys(__NR_msgget, key + 1, 0), -ENOENT_);
	CHECK_EQ(q_rm(id), 0);
	CHECK_EQ(sys(__NR_msgget, key, 0), -ENOENT_);
	CHECK_EQ(sys(__NR_msgget, key, IPC_EXCL | 0600), -ENOENT_);
	/* Recreated: a new id. */
	long id2 = track(sys(__NR_msgget, key, IPC_CREAT | 0600));
	CHECK(id2 >= 0);
	CHECK(id2 != id);
	CHECK_EQ(q_rm(id2), 0);
	return 42;
}

/* A removed id stays invalid. */
static int stale_id(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(q_rm(id), 0);
	long id2 = q_new(0600);
	CHECK(id2 >= 0);
	CHECK(id2 != id);
	struct msqid64_ds ds;
	struct mbuf b;
	CHECK_EQ(q_stat(id, &ds), -EINVAL_);
	CHECK_EQ(snd(id, 1, "x", 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(rcv(id, &b, 8, 0, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(q_rm(id), -EINVAL_);
	CHECK_EQ(q_qnum(id2), 0);
	CHECK_EQ(q_rm(id2), 0);
	return 42;
}

/* ---------------- permissions ---------------- */

/* As the owner of a mode-0 queue, unprivileged. */
static int owner_checks(void)
{
	long key = my_key() ^ 0x3000;
	long id = q_new(IPC_CREAT | 0);
	CHECK(id >= 0);
	struct msqid64_ds ds;
	struct mbuf b;
	CHECK_EQ(snd(id, 1, "x", 1, IPC_NOWAIT), -EACCES_);
	CHECK_EQ(rcv(id, &b, 8, 0, IPC_NOWAIT), -EACCES_);
	CHECK_EQ(q_stat(id, &ds), -EACCES_);
	CHECK_EQ(sys(__NR_msgctl, id % L_MNI, MSG_STAT, &ds), -EACCES_);
	CHECK_EQ(sys(__NR_msgctl, id % L_MNI, MSG_STAT_ANY, &ds), id);
	CHECK_EQ(ds.msg_perm.mode & 0777, 0);
	/* The owner may still IPC_SET and IPC_RMID. */
	ds.msg_perm.mode = 0600;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), 0);
	CHECK_EQ(snd(id, 1, "x", 1, IPC_NOWAIT), 0);
	CHECK_EQ(rcv(id, &b, 8, 0, IPC_NOWAIT), 1);
	/* Raising qbytes past msgmnb needs CAP_SYS_RESOURCE. */
	CHECK_EQ(q_set_qbytes(id, L_MSGMNB + 1), -EPERM_);
	CHECK_EQ(q_set_qbytes(id, 100), 0);
	CHECK_EQ(q_set_qbytes(id, L_MSGMNB), 0);
	CHECK_EQ(q_rm(id), 0);

	/* msgget checks the requested mode against the queue's. */
	long k = track(sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0400));
	CHECK(k >= 0);
	CHECK_EQ(sys(__NR_msgget, key, 0), k);
	CHECK_EQ(sys(__NR_msgget, key, 0400), k);
	CHECK_EQ(sys(__NR_msgget, key, 0200), -EACCES_);
	CHECK_EQ(sys(__NR_msgget, key, IPC_CREAT | 0600), -EACCES_);
	CHECK_EQ(q_rm(k), 0);
	return 42;
}

/* Unprivileged, not the owner of root's 0600 queue `id` (key `key`). */
static int other_checks(long id, long key)
{
	struct msqid64_ds ds;
	struct mbuf b;
	CHECK_EQ(sys(__NR_msgget, key, 0400), -EACCES_);
	CHECK_EQ(sys(__NR_msgget, key, 0), id);
	CHECK_EQ(snd(id, 1, "x", 1, IPC_NOWAIT), -EACCES_);
	CHECK_EQ(rcv(id, &b, 8, 0, IPC_NOWAIT), -EACCES_);
	CHECK_EQ(q_stat(id, &ds), -EACCES_);
	CHECK_EQ(sys(__NR_msgctl, id % L_MNI, MSG_STAT, &ds), -EACCES_);
	CHECK_EQ(sys(__NR_msgctl, id % L_MNI, MSG_STAT_ANY, &ds), id);
	ds.msg_perm.mode = 0666;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), -EPERM_);
	CHECK_EQ(q_rm(id), -EPERM_);
	return 42;
}

static int perm(void)
{
	if (sys(__NR_geteuid) != 0) return owner_checks();
	/* Root: capable, so a mode-0 queue is still usable... */
	long id = q_new(IPC_CREAT | 0);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 1, "x", 1, IPC_NOWAIT), 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(q_set_qbytes(id, L_MSGMNB * 2), 0);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qbytes, L_MSGMNB * 2);
	CHECK_EQ(q_rm(id), 0);
	/* ...and the rest runs as an unprivileged user. */
	long key = my_key() ^ 0x5000;
	long k = track(sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0600));
	CHECK(k >= 0);
	long pid = fx_fork();
	if (pid == 0) {
		if (sys(__NR_setresgid, 1000, 1000, 1000) < 0 ||
		    sys(__NR_setresuid, 1000, 1000, 1000) < 0)
			fx_exit(11);
		int rc = other_checks(k, key);
		if (rc == 42) rc = owner_checks();
		cleanup();
		fx_exit(rc);
	}
	CHECK_EQ(fx_wait(pid), 42);
	CHECK_EQ(q_rm(k), 0);
	return 42;
}

/* ---------------- msgsnd / msgrcv ---------------- */

static int fifo(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 1, "a", 1, 0), 0);
	CHECK_EQ(snd(id, 1, "bb", 2, 0), 0);
	CHECK_EQ(snd(id, 2, "ccc", 3, 0), 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 3);
	CHECK_EQ(ds.msg_cbytes, 6);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 1);
	CHECK_EQ(b.mtype, 1);
	CHECK(mem_eq(b.mtext, "a", 1));
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 2);
	CHECK_EQ(b.mtype, 1);
	CHECK(mem_eq(b.mtext, "bb", 2));
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 3);
	CHECK_EQ(b.mtype, 2);
	CHECK(mem_eq(b.mtext, "ccc", 3));
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 0);
	CHECK_EQ(ds.msg_cbytes, 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* Type selection: 0 any, >0 exact, >0 with MSG_EXCEPT anything else,
 * <0 the first of the lowest types <= |type|. */
static int types(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	static const long ts[] = { 3, 5, 1, 2, 3, 1, 4 };
	static const char *const tx[] = { "A", "B", "C", "D", "E", "F", "G" };
	for (int i = 0; i < 7; i++) CHECK_EQ(snd(id, ts[i], tx[i], 1, 0), 0);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 8, 3, 0), 1);          /* first 3 */
	CHECK_EQ(b.mtext[0], 'A');
	CHECK_EQ(rcv(id, &b, 8, 3, 0), 1);          /* second 3 */
	CHECK_EQ(b.mtext[0], 'E');
	CHECK_EQ(rcv(id, &b, 8, 3, IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 8, -4, 0), 1);         /* lowest <= 4: C(1) */
	CHECK_EQ(b.mtype, 1);
	CHECK_EQ(b.mtext[0], 'C');
	CHECK_EQ(rcv(id, &b, 8, 5, MSG_EXCEPT), 1); /* first not 5: D(2) */
	CHECK_EQ(b.mtype, 2);
	CHECK_EQ(b.mtext[0], 'D');
	CHECK_EQ(rcv(id, &b, 8, 0, MSG_EXCEPT), 1); /* type 0: any, B */
	CHECK_EQ(b.mtext[0], 'B');
	/* Left: F(1) G(4). */
	CHECK_EQ(rcv(id, &b, 8, -4, MSG_EXCEPT), 1); /* <0 ignores EXCEPT */
	CHECK_EQ(b.mtext[0], 'F');
	CHECK_EQ(rcv(id, &b, 8, -3, IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 8, 4, MSG_EXCEPT | IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 8, 0, 0), 1);
	CHECK_EQ(b.mtext[0], 'G');
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* <0: equal lowest types come out in FIFO order. */
static int type_neg_order(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	static const long ts[] = { 5, 2, 4, 2, 1 };
	static const char *const tx[] = { "a", "b", "c", "d", "e" };
	for (int i = 0; i < 5; i++) CHECK_EQ(snd(id, ts[i], tx[i], 1, 0), 0);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 8, -4, 0), 1);
	CHECK_EQ(b.mtext[0], 'e');
	CHECK_EQ(rcv(id, &b, 8, -4, 0), 1);
	CHECK_EQ(b.mtext[0], 'b');
	CHECK_EQ(rcv(id, &b, 8, -4, 0), 1);
	CHECK_EQ(b.mtext[0], 'd');
	CHECK_EQ(rcv(id, &b, 8, -4, 0), 1);
	CHECK_EQ(b.mtext[0], 'c');
	CHECK_EQ(rcv(id, &b, 8, -4, IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 8, -5, 0), 1);
	CHECK_EQ(b.mtext[0], 'a');
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* type LONG_MIN means "any type, lowest first" (convert_mode()). */
static int type_long_min(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 7, "x", 1, 0), 0);
	CHECK_EQ(snd(id, 0x7fffffffffffffffL, "y", 1, 0), 0);
	CHECK_EQ(snd(id, 3, "z", 1, 0), 0);
	struct mbuf b;
	long lmin = -0x7fffffffffffffffL - 1;
	CHECK_EQ(rcv(id, &b, 8, lmin, IPC_NOWAIT), 1);
	CHECK_EQ(b.mtype, 3);
	CHECK_EQ(rcv(id, &b, 8, lmin, IPC_NOWAIT), 1);
	CHECK_EQ(b.mtype, 7);
	CHECK_EQ(rcv(id, &b, 8, lmin, IPC_NOWAIT), 1);
	CHECK_EQ(b.mtype, 0x7fffffffffffffffL);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* Too small a buffer: E2BIG and the message stays; MSG_NOERROR
 * truncates and drops the rest. */
static int noerror(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	char t[100];
	for (int i = 0; i < 100; i++) t[i] = (char)i;
	CHECK_EQ(snd(id, 9, t, 100, 0), 0);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 10, 0, 0), -E2BIG_);
	CHECK_EQ(rcv(id, &b, 99, 9, IPC_NOWAIT), -E2BIG_);
	CHECK_EQ(q_qnum(id), 1);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_cbytes, 100);
	CHECK_EQ(ds.msg_lrpid, 0);
	CHECK_EQ(rcv(id, &b, 10, 0, MSG_NOERROR), 10);
	CHECK_EQ(b.mtype, 9);
	CHECK(mem_eq(b.mtext, t, 10));
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 0);
	CHECK_EQ(ds.msg_cbytes, 0);
	/* Exact fit and a larger-than-msgmax buffer are fine. */
	CHECK_EQ(snd(id, 9, t, 100, 0), 0);
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 100);
	CHECK_EQ(snd(id, 9, t, 100, 0), 0);
	CHECK_EQ(rcv(id, &b, L_MSGMAX + 64, 0, 0), 100);
	CHECK(mem_eq(b.mtext, t, 100));
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int nowait(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 8, 0, IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(snd(id, 1, "x", 1, 0), 0);
	CHECK_EQ(rcv(id, &b, 8, 5, IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 8, 1, MSG_EXCEPT | IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 8, 1, IPC_NOWAIT), 1);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* Queue full: bytes (msg_qbytes) and, as Linux counts it, messages
 * (qnum + 1 > qbytes). */
static int full(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(q_set_qbytes(id, 100), 0);
	CHECK_EQ(snd(id, 1, 0, 60, IPC_NOWAIT), 0);
	CHECK_EQ(snd(id, 1, 0, 60, IPC_NOWAIT), -EAGAIN_);
	CHECK_EQ(snd(id, 1, 0, 40, IPC_NOWAIT), 0);
	CHECK_EQ(snd(id, 1, 0, 1, IPC_NOWAIT), -EAGAIN_);
	CHECK_EQ(snd(id, 1, 0, 101, IPC_NOWAIT), -EAGAIN_);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 2);
	CHECK_EQ(ds.msg_cbytes, 100);
	CHECK_EQ(ds.msg_qbytes, 100);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 60);
	CHECK_EQ(snd(id, 1, 0, 60, IPC_NOWAIT), 0);
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 40);
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 60);
	/* Message count limit: 3 zero-length messages fill qbytes 3. */
	CHECK_EQ(q_set_qbytes(id, 3), 0);
	for (int i = 0; i < 3; i++) CHECK_EQ(snd(id, 1, 0, 0, IPC_NOWAIT), 0);
	CHECK_EQ(snd(id, 1, 0, 0, IPC_NOWAIT), -EAGAIN_);
	CHECK_EQ(q_qnum(id), 3);
	CHECK_EQ(rcv(id, &b, 8, 0, 0), 0);
	CHECK_EQ(b.mtype, 1);
	CHECK_EQ(snd(id, 1, 0, 0, IPC_NOWAIT), 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int snd_einval(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 0, "x", 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(snd(id, -1, "x", 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(snd(id, 1, 0, L_MSGMAX + 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(snd(id, 1, "x", -1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(snd(-1, 1, "x", 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(snd(id + 1, 1, "x", 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(q_qnum(id), 0);
	/* msgmax itself is fine. */
	CHECK_EQ(snd(id, 1, 0, L_MSGMAX, IPC_NOWAIT), 0);
	static struct mbuf b;
	CHECK_EQ(rcv(id, &b, L_MSGMAX, 0, 0), L_MSGMAX);
	for (int i = 0; i < L_MSGMAX; i++)
		if (b.mtext[i] != (char)('a' + i % 26)) CHECK_EQ(i, -1);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int rcv_einval(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct mbuf b;
	CHECK_EQ(rcv(-1, &b, 8, 0, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(rcv(id, &b, -1, 0, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(rcv(id + 1, &b, 8, 0, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(rcv(id, &b, 8, 0, MSG_COPY), -EINVAL_);
	CHECK_EQ(rcv(id, &b, 8, 0, MSG_COPY | MSG_EXCEPT | IPC_NOWAIT),
		 -EINVAL_);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* A buffer with only its mtype mapped. */
static char *edge_buf(void)
{
	long p = sys(__NR_mmap, 0, 8192, 3 /* RW */, 0x22 /* PRIV|ANON */,
		     -1, 0);
	if (p < 0 && p > -4096) return 0;
	sys(__NR_munmap, p + 4096, 4096);
	return (char *)p + 4096 - sizeof(long);
}

static int efault(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	char *eb = edge_buf();
	CHECK(eb);
	*(long *)eb = 1;
	CHECK_EQ(sys(__NR_msgsnd, id, 1, 4, IPC_NOWAIT), -EFAULT_);
	CHECK_EQ(sys(__NR_msgsnd, id, eb, 16, IPC_NOWAIT), -EFAULT_);
	CHECK_EQ(q_qnum(id), 0);
	/* Zero-length text: only the mtype is read. */
	CHECK_EQ(sys(__NR_msgsnd, id, eb, 0, IPC_NOWAIT), 0);
	CHECK_EQ(sys(__NR_msgrcv, id, eb, 0, 0, IPC_NOWAIT), 0);
	CHECK_EQ(*(long *)eb, 1);
	/* No message: the buffer isn't touched. */
	CHECK_EQ(sys(__NR_msgrcv, id, 1, 8, 0, IPC_NOWAIT), -ENOMSG_);
	/* A message that can't be copied out is lost. */
	CHECK_EQ(snd(id, 1, "hello", 5, 0), 0);
	CHECK_EQ(sys(__NR_msgrcv, id, 1, 8, 0, IPC_NOWAIT), -EFAULT_);
	CHECK_EQ(q_qnum(id), 0);
	CHECK_EQ(snd(id, 1, "hello", 5, 0), 0);
	CHECK_EQ(sys(__NR_msgrcv, id, eb, 8, 0, IPC_NOWAIT), -EFAULT_);
	CHECK_EQ(q_qnum(id), 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* msgsnd checks msgsz and mtype before it reads the text
 * (do_msgsnd()): a bad mtype wins over a bad text pointer. */
static int snd_einval_first(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	char *eb = edge_buf();
	CHECK(eb);
	*(long *)eb = 0;
	CHECK_EQ(sys(__NR_msgsnd, id, eb, 16, IPC_NOWAIT), -EINVAL_);
	*(long *)eb = 1;
	CHECK_EQ(sys(__NR_msgsnd, id, eb, L_MSGMAX + 1, IPC_NOWAIT), -EINVAL_);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* MSG_COPY: a copy of the message at an index; needs IPC_NOWAIT. */
static int copy(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 5, "one", 3, 0), 0);
	CHECK_EQ(snd(id, 6, "two!", 4, 0), 0);
	CHECK_EQ(snd(id, 7, "three", 5, 0), 0);
	struct mbuf b;
	long rv = rcv(id, &b, 100, 1, MSG_COPY | IPC_NOWAIT);
	if (rv == -ENOSYS_) {
		skip("no MSG_COPY (CONFIG_CHECKPOINT_RESTORE)");
		CHECK_EQ(q_rm(id), 0);
		return 42;
	}
	CHECK_EQ(rv, 4);
	CHECK_EQ(b.mtype, 6);
	CHECK(mem_eq(b.mtext, "two!", 4));
	CHECK_EQ(rcv(id, &b, 100, 0, MSG_COPY | IPC_NOWAIT), 3);
	CHECK_EQ(b.mtype, 5);
	CHECK_EQ(rcv(id, &b, 100, 2, MSG_COPY | IPC_NOWAIT), 5);
	CHECK_EQ(rcv(id, &b, 100, 3, MSG_COPY | IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 100, -1, MSG_COPY | IPC_NOWAIT), -ENOMSG_);
	CHECK_EQ(rcv(id, &b, 2, 0, MSG_COPY | IPC_NOWAIT), -E2BIG_);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 3);
	CHECK_EQ(ds.msg_lrpid, 0);
	CHECK_EQ(ds.msg_rtime, 0);
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 3);
	CHECK(mem_eq(b.mtext, "one", 3));
	CHECK_EQ(rcv(id, &b, 100, 0, MSG_COPY | IPC_NOWAIT), 4);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* MSG_COPY | MSG_NOERROR with a short buffer: copy_msg() refuses a
 * message longer than the buffer, EINVAL. */
static int copy_noerror(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 5, "hello", 5, 0), 0);
	struct mbuf b;
	long rv = rcv(id, &b, 2, 0, MSG_COPY | MSG_NOERROR | IPC_NOWAIT);
	if (rv == -ENOSYS_) {
		skip("no MSG_COPY (CONFIG_CHECKPOINT_RESTORE)");
		CHECK_EQ(q_rm(id), 0);
		return 42;
	}
	CHECK_EQ(rv, -EINVAL_);
	CHECK_EQ(q_qnum(id), 1);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* ---------------- blocking ---------------- */

static int block_rcv(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	long t0 = mono_ms();
	long child = sender(id, 3, "late", 150);
	CHECK(child > 0);
	struct mbuf b;
	long rv = rcv(id, &b, 100, 0, 0);
	long dt = mono_ms() - t0;
	CHECK_EQ(fx_wait(child), 0);
	CHECK_EQ(rv, 4);
	CHECK_EQ(b.mtype, 3);
	CHECK(mem_eq(b.mtext, "late", 4));
	CHECK(dt >= 100);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_lspid, child);
	CHECK_EQ(ds.msg_lrpid, sys(__NR_getpid));
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* A message of the wrong type wakes nobody up for good. */
static int block_rcv_type(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(80);
		if (snd(id, 1, "wrong", 5, 0) != 0) fx_exit(10);
		sleep_ms(80);
		if (snd(id, 1, "wrong", 5, 0) != 0) fx_exit(11);
		sleep_ms(80);
		fx_exit(snd(id, 2, "right", 5, 0) == 0 ? 0 : 12);
	}
	CHECK(pid > 0);
	long t0 = mono_ms();
	struct mbuf b;
	long rv = rcv(id, &b, 100, 2, 0);
	long dt = mono_ms() - t0;
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(rv, 5);
	CHECK_EQ(b.mtype, 2);
	CHECK(dt >= 200);
	CHECK_EQ(q_qnum(id), 2);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* A sender blocked on a full queue goes on once a child receives. */
static int block_snd(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(q_set_qbytes(id, 10), 0);
	CHECK_EQ(snd(id, 1, "0123456789", 10, 0), 0);
	long pid = fx_fork();
	if (pid == 0) {
		struct mbuf cb;
		sleep_ms(150);
		fx_exit(rcv(id, &cb, 100, 0, 0) == 10 ? 0 : 10);
	}
	CHECK(pid > 0);
	long t0 = mono_ms();
	long rv = snd(id, 2, "abcde", 5, 0);
	long dt = mono_ms() - t0;
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(rv, 0);
	CHECK(dt >= 100);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 1);
	CHECK_EQ(ds.msg_cbytes, 5);
	CHECK_EQ(ds.msg_lspid, sys(__NR_getpid));
	CHECK_EQ(ds.msg_lrpid, pid);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* IPC_SET raising qbytes lets a blocked sender go on. */
static int block_snd_set(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(q_set_qbytes(id, 10), 0);
	CHECK_EQ(snd(id, 1, "0123456789", 10, 0), 0);
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(150);
		fx_exit(q_set_qbytes(id, 100) == 0 ? 0 : 10);
	}
	CHECK(pid > 0);
	long rv = snd(id, 2, "abcde", 5, 0);
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(rv, 0);
	CHECK_EQ(q_qnum(id), 2);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* Three children block in msgrcv; three messages wake them all. */
static int multi_rcv(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	long kids[3];
	for (int i = 0; i < 3; i++) {
		kids[i] = fx_fork();
		if (kids[i] == 0) {
			struct mbuf cb;
			long rv = rcv(id, &cb, 100, 0, 0);
			fx_exit(rv == 1 ? (int)cb.mtype : 20);
		}
		CHECK(kids[i] > 0);
	}
	sleep_ms(150);
	CHECK_EQ(snd(id, 1, "x", 1, 0), 0);
	CHECK_EQ(snd(id, 2, "y", 1, 0), 0);
	CHECK_EQ(snd(id, 4, "z", 1, 0), 0);
	int seen = 0;
	for (int i = 0; i < 3; i++) {
		int rc = fx_wait(kids[i]);
		CHECK(rc == 1 || rc == 2 || rc == 4);
		seen |= rc;
	}
	CHECK_EQ(seen, 7);
	CHECK_EQ(q_qnum(id), 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* A handled signal ends a blocked msgrcv/msgsnd with EINTR, SA_RESTART
 * or not: Linux never restarts them after a handler. */
static int eintr(int is_snd, unsigned long flags)
{
	CHECK_EQ(set_handler(SIGUSR1_, on_sig, flags), 0);
	long id = q_new(0600);
	CHECK(id >= 0);
	if (is_snd) {
		CHECK_EQ(q_set_qbytes(id, 4), 0);
		CHECK_EQ(snd(id, 1, "full", 4, 0), 0);
	}
	g_hits = 0;
	long me = sys(__NR_getpid);
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(100);
		sys(__NR_kill, me, SIGUSR1_);
		fx_exit(0);
	}
	CHECK(pid > 0);
	struct mbuf b;
	long rv = is_snd ? snd(id, 1, "more", 4, 0) : rcv(id, &b, 100, 0, 0);
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(rv, -EINTR_);
	CHECK_EQ(g_hits, 1);
	CHECK_EQ(g_uid, sys(__NR_getuid));
	CHECK_EQ(q_qnum(id), is_snd ? 1 : 0);
	/* The queue still works after the interrupted wait. */
	if (is_snd) CHECK_EQ(rcv(id, &b, 100, 0, 0), 4);
	CHECK_EQ(snd(id, 1, "ok", 2, 0), 0);
	CHECK_EQ(rcv(id, &b, 100, 0, 0), 2);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* Stop/continue without a handler: the wait goes on. */
static int stopcont(int is_snd)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	if (is_snd) {
		CHECK_EQ(q_set_qbytes(id, 4), 0);
		CHECK_EQ(snd(id, 1, "full", 4, 0), 0);
	}
	long me = sys(__NR_getpid);
	long pid = fx_fork();
	if (pid == 0) {
		struct mbuf cb;
		sleep_ms(80);
		sys(__NR_kill, me, SIGSTOP_);
		sleep_ms(80);
		sys(__NR_kill, me, SIGCONT_);
		sleep_ms(80);
		if (is_snd)
			fx_exit(rcv(id, &cb, 100, 0, 0) == 4 ? 0 : 10);
		fx_exit(snd(id, 1, "done", 4, 0) == 0 ? 0 : 11);
	}
	CHECK(pid > 0);
	struct mbuf b;
	long rv = is_snd ? snd(id, 2, "more", 4, 0) : rcv(id, &b, 100, 0, 0);
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(rv, is_snd ? 0 : 4);
	CHECK_EQ(q_qnum(id), is_snd ? 1 : 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* IPC_RMID from a child wakes a blocked receiver/sender with EIDRM. */
static int rmid_wakes(int is_snd)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	if (is_snd) {
		CHECK_EQ(q_set_qbytes(id, 4), 0);
		CHECK_EQ(snd(id, 1, "full", 4, 0), 0);
	}
	long pid = fx_fork();
	if (pid == 0) {
		sleep_ms(150);
		fx_exit(q_rm(id) == 0 ? 0 : 10);
	}
	CHECK(pid > 0);
	struct mbuf b;
	long rv = is_snd ? snd(id, 1, "more", 4, 0) : rcv(id, &b, 100, 0, 0);
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(rv, -EIDRM_);
	CHECK_EQ(q_rm(id), -EINVAL_);
	return 42;
}

/* ---------------- msgctl ---------------- */

static int stat_fields(void)
{
	long t0 = real_sec();
	long id = q_new(0640);
	CHECK(id >= 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	long ctime0 = ds.msg_ctime;
	CHECK(ctime0 >= t0 && ctime0 <= real_sec() + 1);
	CHECK_EQ(snd(id, 1, 0, 10, 0), 0);
	CHECK_EQ(snd(id, 2, 0, 20, 0), 0);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 2);
	CHECK_EQ(ds.msg_cbytes, 30);
	CHECK_EQ(ds.msg_qbytes, L_MSGMNB);
	CHECK_EQ(ds.msg_lspid, sys(__NR_getpid));
	CHECK_EQ(ds.msg_lrpid, 0);
	CHECK(ds.msg_stime >= t0 && ds.msg_stime <= real_sec() + 1);
	CHECK_EQ(ds.msg_rtime, 0);
	CHECK_EQ(ds.msg_ctime, ctime0);   /* send/receive don't touch it */
	long pid = fx_fork();
	if (pid == 0) {
		struct mbuf cb;
		fx_exit(rcv(id, &cb, 100, 2, 0) == 20 ? 0 : 10);
	}
	CHECK(pid > 0);
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 1);
	CHECK_EQ(ds.msg_cbytes, 10);
	CHECK_EQ(ds.msg_lrpid, pid);
	CHECK_EQ(ds.msg_lspid, sys(__NR_getpid));
	CHECK(ds.msg_rtime >= t0 && ds.msg_rtime <= real_sec() + 1);
	CHECK_EQ(ds.msg_ctime, ctime0);
	CHECK_EQ(ds.msg_perm.mode & 0777, 0640);
	/* A child's send. */
	pid = fx_fork();
	if (pid == 0) fx_exit(snd(id, 3, 0, 1, 0) == 0 ? 0 : 10);
	CHECK(pid > 0);
	CHECK_EQ(fx_wait(pid), 0);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_lspid, pid);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int set(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	long ctime0 = ds.msg_ctime;
	sleep_ms(1100);     /* so ctime visibly moves */
	ds.msg_perm.mode = 01640;   /* only 0777 is taken */
	ds.msg_qbytes = 1000;
	ds.msg_perm.cuid = 4321;    /* not settable */
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), 0);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_perm.mode & 07777, 0640);
	CHECK_EQ(ds.msg_qbytes, 1000);
	CHECK_EQ(ds.msg_perm.cuid, sys(__NR_geteuid));
	CHECK(ds.msg_ctime > ctime0);
	/* Give it away: uid/gid change, the creator keeps control. */
	long me = sys(__NR_geteuid);
	ds.msg_perm.uid = me + 1;
	ds.msg_perm.gid = sys(__NR_getegid) + 1;
	ds.msg_perm.mode = 0606;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), 0);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_perm.uid, me + 1);
	CHECK_EQ(ds.msg_perm.gid, sys(__NR_getegid) + 1);
	CHECK_EQ(ds.msg_perm.cuid, me);
	CHECK_EQ(ds.msg_perm.cgid, sys(__NR_getegid));
	CHECK_EQ(snd(id, 1, "x", 1, IPC_NOWAIT), 0);
	ds.msg_perm.uid = me;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* An unmappable uid or gid is refused (ipc_update_perm()). */
static int set_bad_uid(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	ds.msg_perm.uid = (__kernel_uid32_t)-1;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), -EINVAL_);
	CHECK_EQ(q_stat(id, &ds), 0);
	ds.msg_perm.gid = (__kernel_gid32_t)-1;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, &ds), -EINVAL_);
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_perm.uid, sys(__NR_geteuid));
	CHECK_EQ(ds.msg_perm.gid, sys(__NR_getegid));
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int rmid(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 1, "x", 1, 0), 0);
	CHECK_EQ(q_rm(id), 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), -EINVAL_);
	CHECK_EQ(q_rm(id), -EINVAL_);
	return 42;
}

static int ctl_einval(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct msqid64_ds ds;
	CHECK_EQ(sys(__NR_msgctl, id, 1234, &ds), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, id, -1, &ds), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, -1, IPC_STAT, &ds), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, -1, IPC_RMID, 0), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, id, IPC_STAT, 1), -EFAULT_);
	CHECK_EQ(sys(__NR_msgctl, id, IPC_SET, 1), -EFAULT_);
	CHECK_EQ(sys(__NR_msgctl, 0, IPC_INFO, 1), -EFAULT_);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* 64-bit kernels take no IPC_64 flag in cmd (no
 * ARCH_WANT_IPC_PARSE_VERSION): it is just an unknown command. */
static int ctl_ipc64(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct msqid64_ds ds;
	CHECK_EQ(sys(__NR_msgctl, id, IPC_STAT | 0x100, &ds), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, id, IPC_RMID | 0x100, 0), -EINVAL_);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* A negative id fails before the command is looked at, even for the
 * id-less IPC_INFO/MSG_INFO (ksys_msgctl()). */
static int ctl_info_negid(void)
{
	struct msginfo mi;
	CHECK_EQ(sys(__NR_msgctl, -1, IPC_INFO, &mi), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, -1, MSG_INFO, &mi), -EINVAL_);
	CHECK(sys(__NR_msgctl, 12345, IPC_INFO, &mi) >= 0);
	return 42;
}

/* IPC_INFO: the limits (LTP msgctl12 uses the returned index). */
static int info(void)
{
	long id = q_new(0600);
	CHECK(id >= 0);
	struct msginfo mi;
	long rv = sys(__NR_msgctl, 0, IPC_INFO, &mi);
	CHECK(rv >= id % L_MNI);
	CHECK_EQ(mi.msgmax, L_MSGMAX);
	CHECK_EQ(mi.msgmnb, L_MSGMNB);
	CHECK_EQ(mi.msgssz, 16);
	CHECK_EQ(mi.msgseg, 0xffff);
	CHECK_EQ(mi.msgmap, L_MSGMNB);
	CHECK_EQ(mi.msgtql, L_MSGMNB);
	CHECK_EQ(mi.msgmni, L_MSGMNI);
	CHECK_EQ(mi.msgpool, L_MSGPOOL);
	struct msqid64_ds ds;
	CHECK(sys(__NR_msgctl, rv, MSG_STAT, &ds) >= 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* MSG_INFO: queues, messages and bytes in use (LTP msgctl06). */
static int msg_info(void)
{
	struct msginfo m0, m1;
	CHECK(sys(__NR_msgctl, 0, MSG_INFO, &m0) >= 0);
	long id = q_new(0600);
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 1, 0, 10, 0), 0);
	CHECK_EQ(snd(id, 1, 0, 20, 0), 0);
	long rv = sys(__NR_msgctl, 0, MSG_INFO, &m1);
	CHECK(rv >= id % L_MNI);
	CHECK_EQ(m1.msgpool, m0.msgpool + 1);
	CHECK_EQ(m1.msgmap, m0.msgmap + 2);
	CHECK_EQ(m1.msgtql, m0.msgtql + 30);
	CHECK_EQ(m1.msgmax, L_MSGMAX);
	CHECK_EQ(m1.msgmnb, L_MSGMNB);
	CHECK_EQ(m1.msgssz, 16);
	CHECK_EQ(m1.msgseg, 0xffff);
	/* The returned index is a live queue. */
	struct msqid64_ds ds;
	CHECK(sys(__NR_msgctl, rv, MSG_STAT_ANY, &ds) >= 0);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int msg_stat(void)
{
	long key = my_key() ^ 0x7000;
	long id = track(sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0640));
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 1, 0, 7, 0), 0);
	struct msginfo mi;
	long maxidx = sys(__NR_msgctl, 0, IPC_INFO, &mi);
	long idx = id % L_MNI;
	CHECK(maxidx >= idx);
	struct msqid64_ds ds;
	CHECK_EQ(sys(__NR_msgctl, idx, MSG_STAT, &ds), id);
	CHECK_EQ(ds.msg_perm.key, (int)key);
	CHECK_EQ(ds.msg_perm.mode & 0777, 0640);
	CHECK_EQ(ds.msg_qnum, 1);
	CHECK_EQ(ds.msg_cbytes, 7);
	CHECK_EQ(sys(__NR_msgctl, idx, MSG_STAT_ANY, &ds), id);
	/* As ipcs does: walk 0..maxidx. */
	int found = 0;
	for (long i = 0; i <= maxidx; i++)
		if (sys(__NR_msgctl, i, MSG_STAT, &ds) == id) found++;
	CHECK_EQ(found, 1);
	if (maxidx + 1 < L_MNI)
		CHECK_EQ(sys(__NR_msgctl, maxidx + 1, MSG_STAT, &ds), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, -1, MSG_STAT, &ds), -EINVAL_);
	CHECK_EQ(sys(__NR_msgctl, idx, MSG_STAT, 1), -EFAULT_);
	CHECK_EQ(q_rm(id), 0);
	CHECK_EQ(sys(__NR_msgctl, idx, MSG_STAT, &ds) == id, 0);
	return 42;
}

/* /proc/sysvipc/msg lists the queue (ipcs reads it). */
static int proc_sysvipc(void)
{
	long key = my_key() ^ 0x9000;
	long id = track(sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0600));
	CHECK(id >= 0);
	CHECK_EQ(snd(id, 1, 0, 5, 0), 0);
	long fd = fx_open("/proc/sysvipc/msg", O_RDONLY, 0);
	CHECK(fd >= 0);
	static char buf[65536];
	long n = 0, r;
	while (n < (long)sizeof buf - 1 &&
	       (r = sys(__NR_read, fd, buf + n, sizeof buf - 1 - n)) > 0)
		n += r;
	sys(__NR_close, fd);
	buf[n] = 0;
	/* Lines: key msqid perms cbytes qnum ... */
	int found = 0;
	for (char *p = buf; *p;) {
		long f[5];
		int nf = 0;
		while (*p && *p != '\n' && nf < 5) {
			while (*p == ' ') p++;
			if ((*p >= '0' && *p <= '9') || *p == '-') {
				f[nf++] = parse_long(p);
				while (*p && *p != ' ' && *p != '\n') p++;
			} else {
				while (*p && *p != ' ' && *p != '\n') p++;
			}
		}
		if (nf == 5 && f[0] == (int)key && f[1] == id) {
			CHECK_EQ(f[2], 600);   /* perms, %o read as decimal */
			CHECK_EQ(f[3], 5);
			CHECK_EQ(f[4], 1);
			found = 1;
		}
		while (*p && *p != '\n') p++;
		if (*p) p++;
	}
	CHECK(found);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* ---------------- processes ---------------- */

/* A queue outlives the process that made it, killed or not. */
static int persist(int kill_it)
{
	int p[2];
	CHECK_EQ(sys(__NR_pipe2, p, 0), 0);
	long pid = fx_fork();
	if (pid == 0) {
		long id = sys(__NR_msgget, IPC_PRIVATE, 0600);
		if (id < 0 || snd(id, 4, "kept", 4, 0) != 0) fx_exit(10);
		sys(__NR_write, p[1], &id, sizeof id);
		if (kill_it) for (;;) sleep_ms(1000);
		fx_exit(0);
	}
	CHECK(pid > 0);
	sys(__NR_close, p[1]);
	long id = -1;
	CHECK_EQ(sys(__NR_read, p[0], &id, sizeof id), sizeof id);
	track(id);
	if (kill_it) sys(__NR_kill, pid, SIGKILL_);
	CHECK_EQ(fx_wait(pid), kill_it ? 72 : 0);
	sleep_ms(100);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 1);
	CHECK_EQ(ds.msg_lspid, pid);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 100, 0, IPC_NOWAIT), 4);
	CHECK(mem_eq(b.mtext, "kept", 4));
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* Two separate invocations share a keyed queue: argv[2] is the key. */
struct xmsg { long pid; char text[8]; };

static int xproc_create(long key)
{
	long id = sys(__NR_msgget, key, IPC_CREAT | IPC_EXCL | 0600);
	CHECK(id >= 0);
	struct xmsg m = { sys(__NR_getpid), "xproc" };
	if (snd(id, 7, (const char *)&m, sizeof m, 0) != 0) {
		q_rm(id);
		CHECK(0);
	}
	return 42;  /* the queue stays for xproc_open */
}

static int xproc_open(long key)
{
	long id = track(sys(__NR_msgget, key, 0));
	CHECK(id >= 0);
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_qnum, 1);
	CHECK_EQ(ds.msg_perm.key, (int)key);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 100, 7, IPC_NOWAIT), sizeof(struct xmsg));
	struct xmsg m;
	memcpy(&m, b.mtext, sizeof m);
	CHECK(mem_eq(m.text, "xproc", 6));
	CHECK(m.pid != sys(__NR_getpid));
	CHECK_EQ(ds.msg_lspid, m.pid);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

static int rm_key(long key)
{
	long id = sys(__NR_msgget, key, 0);
	if (id >= 0) q_rm(id);
	return 42;
}

/* exec keeps the process's queues and its broker connection. */
static int exec_keep(char **argv, char **envp, long wd)
{
	long id = sys(__NR_msgget, IPC_PRIVATE, 0600);
	CHECK(id >= 0);
	/* A wake slot before the exec: block once. */
	long child = sender(id, 1, "pre", 50);
	CHECK(child > 0);
	struct mbuf b;
	long rv = rcv(id, &b, 100, 0, 0);
	CHECK_EQ(fx_wait(child), 0);
	CHECK_EQ(rv, 3);
	CHECK_EQ(snd(id, 2, "before", 6, 0), 0);
	char ids[24], pids[24];
	fmt_num(ids, id);
	fmt_num(pids, sys(__NR_getpid));
	char *nargv[] = { argv[0], "exec_child", ids, pids, 0 };
	if (wd > 0) {        /* the new image starts its own */
		sys(__NR_kill, wd, SIGKILL_);
		sys(__NR_wait4, wd, 0, 0, 0);
	}
	rv = sys(__NR_execve, argv[0], nargv, envp);
	q_rm(id);
	CHECK_EQ(rv, 0);
	return 1;
}

static int exec_child(long id, long pid)
{
	track(id);
	CHECK_EQ(sys(__NR_getpid), pid);
	struct mbuf b;
	CHECK_EQ(rcv(id, &b, 100, 0, IPC_NOWAIT), 6);
	CHECK(mem_eq(b.mtext, "before", 6));
	struct msqid64_ds ds;
	CHECK_EQ(q_stat(id, &ds), 0);
	CHECK_EQ(ds.msg_lspid, pid);
	CHECK_EQ(ds.msg_lrpid, pid);
	/* Blocking waits still work in the new image. */
	long child = sender(id, 3, "after", 100);
	CHECK(child > 0);
	long rv = rcv(id, &b, 100, 0, 0);
	CHECK_EQ(fx_wait(child), 0);
	CHECK_EQ(rv, 5);
	CHECK_EQ(q_rm(id), 0);
	return 42;
}

/* ---- driver ---- */

static int run(int argc, char **argv, char **envp, long wd)
{
	const char *c = argv[1];
	long key = argc >= 3 ? parse_long(argv[2]) : 0;
	if (fx_streq(c, "get_private")) return get_private();
	if (fx_streq(c, "get_keyed")) return get_keyed();
	if (fx_streq(c, "stale_id")) return stale_id();
	if (fx_streq(c, "perm")) return perm();
	if (fx_streq(c, "fifo")) return fifo();
	if (fx_streq(c, "types")) return types();
	if (fx_streq(c, "type_neg_order")) return type_neg_order();
	if (fx_streq(c, "type_long_min")) return type_long_min();
	if (fx_streq(c, "noerror")) return noerror();
	if (fx_streq(c, "nowait")) return nowait();
	if (fx_streq(c, "full")) return full();
	if (fx_streq(c, "snd_einval")) return snd_einval();
	if (fx_streq(c, "rcv_einval")) return rcv_einval();
	if (fx_streq(c, "efault")) return efault();
	if (fx_streq(c, "snd_einval_first")) return snd_einval_first();
	if (fx_streq(c, "copy")) return copy();
	if (fx_streq(c, "copy_noerror")) return copy_noerror();
	if (fx_streq(c, "block_rcv")) return block_rcv();
	if (fx_streq(c, "block_rcv_type")) return block_rcv_type();
	if (fx_streq(c, "block_snd")) return block_snd();
	if (fx_streq(c, "block_snd_set")) return block_snd_set();
	if (fx_streq(c, "multi_rcv")) return multi_rcv();
	if (fx_streq(c, "eintr_rcv")) return eintr(0, 0);
	if (fx_streq(c, "eintr_rcv_restart")) return eintr(0, SA_RESTART_);
	if (fx_streq(c, "eintr_snd")) return eintr(1, 0);
	if (fx_streq(c, "eintr_snd_restart")) return eintr(1, SA_RESTART_);
	if (fx_streq(c, "stopcont_rcv")) return stopcont(0);
	if (fx_streq(c, "stopcont_snd")) return stopcont(1);
	if (fx_streq(c, "rmid_wakes_rcv")) return rmid_wakes(0);
	if (fx_streq(c, "rmid_wakes_snd")) return rmid_wakes(1);
	if (fx_streq(c, "stat_fields")) return stat_fields();
	if (fx_streq(c, "set")) return set();
	if (fx_streq(c, "set_bad_uid")) return set_bad_uid();
	if (fx_streq(c, "rmid")) return rmid();
	if (fx_streq(c, "ctl_einval")) return ctl_einval();
	if (fx_streq(c, "ctl_ipc64")) return ctl_ipc64();
	if (fx_streq(c, "ctl_info_negid")) return ctl_info_negid();
	if (fx_streq(c, "info")) return info();
	if (fx_streq(c, "msg_info")) return msg_info();
	if (fx_streq(c, "msg_stat")) return msg_stat();
	if (fx_streq(c, "proc_sysvipc")) return proc_sysvipc();
	if (fx_streq(c, "persist_exit")) return persist(0);
	if (fx_streq(c, "persist_kill")) return persist(1);
	if (fx_streq(c, "xproc_create") && argc >= 3) return xproc_create(key);
	if (fx_streq(c, "xproc_open") && argc >= 3) return xproc_open(key);
	if (fx_streq(c, "rm_key") && argc >= 3) return rm_key(key);
	if (fx_streq(c, "exec_keep")) return exec_keep(argv, envp, wd);
	if (fx_streq(c, "exec_child") && argc >= 4)
		return exec_child(parse_long(argv[2]), parse_long(argv[3]));
	return 2;
}

int fixture(int argc, char **argv, char **envp)
{
	if (argc < 2) return 2;
	g_case = argv[1];
	long me = sys(__NR_getpid);
	long wd = fx_fork();
	if (wd == 0) {
		sleep_ms(10000);
		say("sysv_msg: watchdog fired\n");
		sys(__NR_kill, me, SIGKILL_);
		fx_exit(0);
	}
	int rc = run(argc, argv, envp, wd);
	cleanup();
	if (wd > 0) {
		sys(__NR_kill, wd, SIGKILL_);
		sys(__NR_wait4, wd, 0, 0, 0);
	}
	return rc;
}
