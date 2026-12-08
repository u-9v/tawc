/* The IPC broker (include/ipc.h, notes/tawcroot/ipc-broker.md).
 *
 * One single-threaded process per rootfs, running tawcroot code only.
 * It owns every SysV object and POSIX shm name of the rootfs and
 * answers each request at once; nothing ever blocks it on a client.
 *
 * Clients are grouped by process (the SO_PEERCRED tgid of each
 * connection): a process with no connection left has exited, which is
 * when its SEM_UNDO adjustments are applied and its SysV shm attaches
 * dropped. A waiter registers its thread's wake eventfd with the
 * object it waits on; any change to that object writes the eventfd and
 * drops the registration, and the waiter retries.
 *
 * Exits once it has no connection and no object. Memory comes from
 * mmap and is never returned: the process is short-lived. */

#include <stddef.h>
#include <stdint.h>

#include <linux/ipc.h>
#include <linux/msg.h>
#include <linux/sem.h>
#include <linux/shm.h>
#include <asm/msgbuf.h>
#include <asm/sembuf.h>
#include <asm/shmbuf.h>

#include "errno_neg.h"
#include "io.h"
#include "ipc.h"
#include "raw_sys.h"
#include "stack_budget.h"
#include "sysnr.h"
#include "tawc_uapi.h"

/* Never on a guest stack. */
TAWCROOT_FRAME_CAP_EXEMPT

#define B_PROT  0x3          /* PROT_READ | PROT_WRITE */
#define B_MAP   0x4022       /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE */
#define B_CLOEXEC 02000000
#define B_NONBLOCK 04000
#define MSG_DONTWAIT_ 0x40
#define MSG_NOSIGNAL_ 0x4000
#define MSG_CMSG_CLOEXEC_ 0x40000000
#define SOL_SOCKET_ 1
#define SO_PEERCRED_ 17
#define SCM_RIGHTS_ 1
#define EPOLLIN_ 1
#define EPOLLHUP_ 0x10
#define EPOLLERR_ 0x8
#define CLOCK_REALTIME_ 0
#define IPC_64_ 0x0100

/* struct epoll_event: packed on x86_64 only. */
struct b_epev {
	uint32_t events;
	uint64_t data;
}
#if defined(__x86_64__)
__attribute__((packed))
#endif
;

/* ---------- memory ---------- */

static void *map(size_t n)
{
	long p = tawc_mmap(0, n, B_PROT, B_MAP, -1, 0);
	if (p < 0 && p > -4096) {
		tawc_io_str("tawcroot-ipc: out of memory\n");
		tawc_exit_group(70);
	}
	return (void *)p;
}

/* Size classes 32 B .. 128 KiB, free lists; a header word keeps the
 * class. Larger blocks are their own mappings. */
#define N_CLASSES 13
static void *g_free[N_CLASSES];
static char *g_chunk, *g_chunk_end;

static int class_of(size_t n)
{
	size_t c = 32;
	for (int i = 0; i < N_CLASSES; i++, c <<= 1)
		if (n <= c) return i;
	return -1;
}

static void *b_alloc(size_t n)
{
	n += 16;
	int c = class_of(n);
	if (c < 0) {
		size_t sz = (n + 4095) & ~(size_t)4095;
		uint64_t *h = map(sz);
		h[0] = 0xffffffffffffffffULL;
		h[1] = sz;
		return h + 2;
	}
	uint64_t *h;
	if (g_free[c]) {
		h = g_free[c];
		g_free[c] = *(void **)(h + 2);
	} else {
		size_t sz = (size_t)32 << c;
		if (!g_chunk || (size_t)(g_chunk_end - g_chunk) < sz) {
			size_t chunk = sz > (1u << 20) ? sz : (1u << 20);
			g_chunk = map(chunk);
			g_chunk_end = g_chunk + chunk;
		}
		h = (uint64_t *)g_chunk;
		g_chunk += sz;
	}
	h[0] = (uint64_t)c;
	return h + 2;
}

static void b_free(void *p)
{
	if (!p) return;
	uint64_t *h = (uint64_t *)p - 2;
	if (h[0] == 0xffffffffffffffffULL) {
		tawc_munmap(h, (size_t)h[1]);
		return;
	}
	int c = (int)h[0];
	*(void **)(h + 2) = g_free[c];
	g_free[c] = h;
}

static void bzero_(void *p, size_t n)
{
	volatile unsigned char *d = p;
	while (n--) *d++ = 0;
}

static void bcopy_(void *d, const void *s, size_t n)
{
	unsigned char *dd = d;
	const unsigned char *ss = s;
	while (n--) *dd++ = *ss++;
}

/* ---------- time ---------- */

static long now_sec(void)
{
	struct { long s, ns; } ts = { 0, 0 };
	TAWC_RAW(TAWC_SYS_clock_gettime, CLOCK_REALTIME_, (long)&ts, 0, 0, 0,
		 0);
	return ts.s;
}

/* ---------- processes and connections ---------- */

#define WAKE_SLOTS 32
#define MAX_CONNS  4096
#define MAX_PROCS  4096

enum { K_NONE, K_MSQ_SND, K_MSQ_RCV, K_SEM, K_COUNT };

struct wake {
	int efd;          /* -1: unregistered */
	int kind, idx;    /* what it waits on; K_NONE when not waiting */
};

struct conn {
	int used;
	int fd;
	int tgid;
	struct wake w[WAKE_SLOTS];
};

struct undo {             /* SEM_UNDO adjustment of one semaphore */
	struct undo *next;
	int idx;              /* set index */
	uint16_t seq;
	int num;
	int adj;
};

struct proc {
	int used;
	int tgid;
	int nconn;
	struct undo *undos;
};

static struct conn *g_conns;   /* [MAX_CONNS], by slot */
static struct proc *g_procs;   /* [MAX_PROCS] */
static int g_nconns;
static long g_nobjects;
static int g_epfd, g_listen = -1;

static struct proc *proc_find(int tgid, int create)
{
	struct proc *free = 0;
	for (int i = 0; i < MAX_PROCS; i++) {
		if (g_procs[i].used && g_procs[i].tgid == tgid)
			return &g_procs[i];
		if (!g_procs[i].used && !free) free = &g_procs[i];
	}
	if (!create || !free) return 0;
	bzero_(free, sizeof *free);
	free->used = 1;
	free->tgid = tgid;
	return free;
}

/* Wake every waiter on (kind, idx). kind K_NONE: all kinds of idx's
 * object family are handled by the callers. */
static void wake_all(int kind, int idx)
{
	static const uint64_t one = 1;
	for (int i = 0; i < MAX_CONNS && g_nconns; i++) {
		struct conn *c = &g_conns[i];
		if (!c->used) continue;
		for (int s = 0; s < WAKE_SLOTS; s++) {
			struct wake *w = &c->w[s];
			if (w->kind != kind || w->idx != idx) continue;
			w->kind = K_NONE;
			if (w->efd >= 0)
				(void)tawc_write(w->efd, &one, sizeof one);
		}
	}
}

static long wait_on(struct conn *c, long slot, int kind, int idx)
{
	if (slot < 0 || slot >= WAKE_SLOTS || c->w[slot].efd < 0)
		return TAWC_EAGAIN;
	c->w[slot].kind = kind;
	c->w[slot].idx = idx;
	return IPC_WOULD_BLOCK;
}

/* ---------- common object bookkeeping ---------- */

struct kperm {
	int32_t  key;
	uint32_t uid, gid, cuid, cgid;
	uint32_t mode;     /* low 9 bits + SHM_DEST/SHM_LOCKED */
	uint16_t seq;
};

struct caller {
	int tgid;
	uint32_t euid, egid;
};

static int capable(const struct caller *cl) { return cl->euid == 0; }

/* ipcperms(): `flag` holds the requested S_IRWXUGO-style bits. */
static int perm_ok(const struct caller *cl, const struct kperm *p, int flag)
{
	int requested = ((flag >> 6) | (flag >> 3) | flag) & 7;
	int granted = (int)p->mode;
	if (cl->euid == p->uid || cl->euid == p->cuid)
		granted >>= 6;
	else if (cl->egid == p->gid || cl->egid == p->cgid)
		granted >>= 3;
	return !(requested & ~granted & 7) || capable(cl);
}

static int owner_ok(const struct caller *cl, const struct kperm *p)
{
	return cl->euid == p->uid || cl->euid == p->cuid || capable(cl);
}

static void perm_init(struct kperm *p, const struct caller *cl, int key,
		      int flags)
{
	p->key = key;
	p->uid = p->cuid = cl->euid;
	p->gid = p->cgid = cl->egid;
	p->mode = (uint32_t)flags & 0777;
}

static void perm_out(struct ipc64_perm *o, const struct kperm *p)
{
	bzero_(o, sizeof *o);
	o->key = p->key;
	o->uid = p->uid;
	o->gid = p->gid;
	o->cuid = p->cuid;
	o->cgid = p->cgid;
	o->mode = (__kernel_mode_t)p->mode;
	o->seq = p->seq;
}

static void perm_set(struct kperm *p, const struct ipc64_perm *in)
{
	p->uid = in->uid;
	p->gid = in->gid;
	p->mode = (p->mode & ~0777u) | (in->mode & 0777u);
}

static long make_id(int idx, uint16_t seq) { return (long)seq * IPC_MNI + idx; }

/* Shared id lookup over a table of objects whose first member is
 * `int used` and that embed `struct kperm perm` at `perm_off`. */
#define LOOKUP(tab, id, retry)                                          \
	({                                                              \
		long id_ = (id), r_;                                    \
		if (id_ < 0) r_ = TAWC_EINVAL;                         \
		else {                                                  \
			long ix_ = id_ % IPC_MNI;                        \
			if (!(tab)[ix_].used ||                         \
			    (tab)[ix_].perm.seq != (uint16_t)(id_ / IPC_MNI)) \
				r_ = (retry) ? TAWC_EIDRM : TAWC_EINVAL;\
			else r_ = ix_;                                  \
		}                                                       \
		r_;                                                     \
	})

/* ---------- message queues ---------- */

struct msg {
	struct msg *next;
	long mtype;
	size_t len;
	char text[];
};

struct msq {
	int used;
	struct kperm perm;
	long stime, rtime, ctime;
	unsigned long cbytes, qnum, qbytes;
	int lspid, lrpid;
	struct msg *head, *tail;
};

static struct msq *g_msq;  /* [IPC_MNI] */
static uint16_t g_msq_seq;

static void msq_free(int ix)
{
	struct msq *q = &g_msq[ix];
	for (struct msg *m = q->head; m;) {
		struct msg *n = m->next;
		b_free(m);
		m = n;
	}
	q->used = 0;
	g_nobjects--;
	wake_all(K_MSQ_SND, ix);
	wake_all(K_MSQ_RCV, ix);
}

static long msgget(const struct caller *cl, long key, long flags)
{
	int k = (int)key;
	if (k != IPC_PRIVATE) {
		for (int i = 0; i < IPC_MNI; i++) {
			struct msq *q = &g_msq[i];
			if (!q->used || q->perm.key != k) continue;
			if ((flags & IPC_CREAT) && (flags & IPC_EXCL))
				return TAWC_EEXIST;
			if (!perm_ok(cl, &q->perm, (int)flags & 0777))
				return TAWC_EACCES;
			return make_id(i, q->perm.seq);
		}
		if (!(flags & IPC_CREAT)) return TAWC_ENOENT;
	}
	for (int i = 0; i < IPC_MNI; i++) {
		struct msq *q = &g_msq[i];
		if (q->used) continue;
		bzero_(q, sizeof *q);
		q->used = 1;
		perm_init(&q->perm, cl, k, (int)flags);
		q->perm.seq = g_msq_seq++;
		q->qbytes = IPC_MSGMNB;
		q->ctime = now_sec();
		g_nobjects++;
		return make_id(i, q->perm.seq);
	}
	return TAWC_ENOSPC;
}

static long msgsnd(struct conn *c, const struct caller *cl,
		   const struct ipc_req *rq, const char *data)
{
	long id = rq->a[0], flags = rq->a[1], slot = rq->a[2];
	int retry = (int)rq->a[5];
	if (rq->data_len < sizeof(long)) return TAWC_EINVAL;
	size_t len = rq->data_len - sizeof(long);
	long mtype;
	bcopy_(&mtype, data, sizeof mtype);
	if (len > IPC_MSGMAX || id < 0) return TAWC_EINVAL;
	if (mtype < 1) return TAWC_EINVAL;
	long ix = LOOKUP(g_msq, id, retry);
	if (ix < 0) return ix;
	struct msq *q = &g_msq[ix];
	if (!perm_ok(cl, &q->perm, 0222)) return TAWC_EACCES;
	if (len + q->cbytes > q->qbytes || 1 + q->qnum > q->qbytes) {
		if (flags & IPC_NOWAIT) return TAWC_EAGAIN;
		return wait_on(c, slot, K_MSQ_SND, (int)ix);
	}
	struct msg *m = b_alloc(sizeof *m + len);
	m->next = 0;
	m->mtype = mtype;
	m->len = len;
	bcopy_(m->text, data + sizeof(long), len);
	if (q->tail) q->tail->next = m;
	else q->head = m;
	q->tail = m;
	q->cbytes += len;
	q->qnum++;
	q->lspid = cl->tgid;
	q->stime = now_sec();
	wake_all(K_MSQ_RCV, (int)ix);
	return 0;
}

#define MSG_NOERROR_ 010000
#define MSG_EXCEPT_  020000
#define MSG_COPY_    040000

static long msgrcv(struct conn *c, const struct caller *cl,
		   const struct ipc_req *rq, char *out, size_t *out_len)
{
	long id = rq->a[0], size = rq->a[1], type = rq->a[2];
	long flags = rq->a[3], slot = rq->a[4];
	int retry = (int)rq->a[5];
	if (id < 0 || size < 0) return TAWC_EINVAL;
	if (flags & MSG_COPY_) {
		if ((flags & MSG_EXCEPT_) || !(flags & IPC_NOWAIT))
			return TAWC_EINVAL;
	}
	long ix = LOOKUP(g_msq, id, retry);
	if (ix < 0) return ix;
	struct msq *q = &g_msq[ix];
	if (!perm_ok(cl, &q->perm, 0444)) return TAWC_EACCES;

	struct msg *found = 0, *prev_found = 0, *prev = 0;
	long n = 0;
	for (struct msg *m = q->head; m; prev = m, m = m->next, n++) {
		int hit;
		if (flags & MSG_COPY_) hit = n == type;
		else if (type == 0) hit = 1;
		else if (type > 0)
			hit = (flags & MSG_EXCEPT_) ? m->mtype != type
						    : m->mtype == type;
		else
			hit = m->mtype <= -type &&
			      (!found || m->mtype < found->mtype);
		if (!hit) continue;
		if (type < 0 && !(flags & MSG_COPY_)) {
			found = m;
			prev_found = prev;
			continue;    /* keep looking for a lower mtype */
		}
		found = m;
		prev_found = prev;
		break;
	}
	if (!found) {
		if (flags & IPC_NOWAIT) return TAWC_ENOMSG;
		return wait_on(c, slot, K_MSQ_RCV, (int)ix);
	}
	if ((long)found->len > size && !(flags & MSG_NOERROR_))
		return TAWC_E2BIG;
	size_t take = (long)found->len > size ? (size_t)size : found->len;
	bcopy_(out, &found->mtype, sizeof(long));
	bcopy_(out + sizeof(long), found->text, take);
	*out_len = sizeof(long) + take;
	if (flags & MSG_COPY_) return (long)take;
	if (prev_found) prev_found->next = found->next;
	else q->head = found->next;
	if (q->tail == found) q->tail = prev_found;
	q->cbytes -= found->len;
	q->qnum--;
	q->lrpid = cl->tgid;
	q->rtime = now_sec();
	b_free(found);
	wake_all(K_MSQ_SND, (int)ix);
	return (long)take;
}

static int max_used(const void *tab, size_t stride)
{
	int m = -1;
	for (int i = 0; i < IPC_MNI; i++)
		if (*(const int *)((const char *)tab + (size_t)i * stride))
			m = i;
	return m;
}

static long msgctl(const struct caller *cl, const struct ipc_req *rq,
		   const char *data, char *out, size_t *out_len)
{
	long id = rq->a[0];
	long cmd = rq->a[1] & ~IPC_64_;
	if (cmd == IPC_INFO || cmd == MSG_INFO) {
		struct msginfo mi;
		bzero_(&mi, sizeof mi);
		mi.msgmni = IPC_MNI;
		mi.msgmax = IPC_MSGMAX;
		mi.msgmnb = IPC_MSGMNB;
		mi.msgssz = 16;
		mi.msgseg = 0xffff;
		if (cmd == MSG_INFO) {
			int nq = 0, nm = 0, nb = 0;
			for (int i = 0; i < IPC_MNI; i++) {
				if (!g_msq[i].used) continue;
				nq++;
				nm += (int)g_msq[i].qnum;
				nb += (int)g_msq[i].cbytes;
			}
			mi.msgpool = nq;
			mi.msgmap = nm;
			mi.msgtql = nb;
		} else {
			mi.msgpool = 1 << 15;
			mi.msgmap = IPC_MSGMNB;
			mi.msgtql = IPC_MSGMNB;
		}
		bcopy_(out, &mi, sizeof mi);
		*out_len = sizeof mi;
		int m = max_used(g_msq, sizeof *g_msq);
		return m < 0 ? 0 : m;
	}
	long ix;
	if (cmd == MSG_STAT || cmd == MSG_STAT_ANY) {
		if (id < 0 || id >= IPC_MNI || !g_msq[id].used)
			return TAWC_EINVAL;
		ix = id;
	} else {
		ix = LOOKUP(g_msq, id, 0);
		if (ix < 0) return ix;
	}
	struct msq *q = &g_msq[ix];
	switch (cmd) {
	case IPC_STAT:
	case MSG_STAT:
	case MSG_STAT_ANY: {
		if (cmd != MSG_STAT_ANY && !perm_ok(cl, &q->perm, 0444))
			return TAWC_EACCES;
		struct msqid64_ds ds;
		bzero_(&ds, sizeof ds);
		perm_out(&ds.msg_perm, &q->perm);
		ds.msg_stime = q->stime;
		ds.msg_rtime = q->rtime;
		ds.msg_ctime = q->ctime;
		ds.msg_cbytes = q->cbytes;
		ds.msg_qnum = q->qnum;
		ds.msg_qbytes = q->qbytes;
		ds.msg_lspid = q->lspid;
		ds.msg_lrpid = q->lrpid;
		bcopy_(out, &ds, sizeof ds);
		*out_len = sizeof ds;
		return cmd == IPC_STAT ? 0 : make_id((int)ix, q->perm.seq);
	}
	case IPC_SET: {
		if (rq->data_len < sizeof(struct msqid64_ds)) return TAWC_EFAULT;
		struct msqid64_ds ds;
		bcopy_(&ds, data, sizeof ds);
		if (!owner_ok(cl, &q->perm)) return TAWC_EPERM;
		if (ds.msg_qbytes > IPC_MSGMNB && !capable(cl))
			return TAWC_EPERM;
		q->qbytes = ds.msg_qbytes;
		perm_set(&q->perm, &ds.msg_perm);
		q->ctime = now_sec();
		wake_all(K_MSQ_SND, (int)ix);
		wake_all(K_MSQ_RCV, (int)ix);
		return 0;
	}
	case IPC_RMID:
		if (!owner_ok(cl, &q->perm)) return TAWC_EPERM;
		msq_free((int)ix);
		return 0;
	}
	return TAWC_EINVAL;
}

/* ---------- semaphores, shm: filled in by the next phases ---------- */

static void proc_exit(struct proc *p)
{
	for (struct undo *u = p->undos; u;) {
		struct undo *n = u->next;
		b_free(u);
		u = n;
	}
	p->used = 0;
}

/* ---------- requests ---------- */

static char *g_in, *g_out;   /* [IPC_MAX_PAYLOAD + header] */

static long dispatch(struct conn *c, const struct ipc_req *rq,
		     const char *data, int in_fd, char *out, size_t *out_len,
		     int *out_fd)
{
	struct caller cl = { c->tgid, rq->euid, rq->egid };
	*out_len = 0;
	*out_fd = -1;
	switch (rq->op) {
	case IPC_OP_HELLO:
		return 0;
	case IPC_OP_WAKE_REGISTER: {
		if (in_fd < 0) return TAWC_EINVAL;
		for (int s = 0; s < WAKE_SLOTS; s++) {
			if (c->w[s].efd >= 0) continue;
			c->w[s].efd = in_fd;
			c->w[s].kind = K_NONE;
			return s;
		}
		return TAWC_ENOSPC;
	}
	case IPC_OP_WAKE_DROP: {
		long sl = rq->a[0];
		if (sl < 0 || sl >= WAKE_SLOTS || c->w[sl].efd < 0)
			return TAWC_EINVAL;
		tawc_close(c->w[sl].efd);
		c->w[sl].efd = -1;
		c->w[sl].kind = K_NONE;
		return 0;
	}
	case IPC_OP_EXEC:
		/* The image's threads and their wake fds are gone. */
		for (int s = 0; s < WAKE_SLOTS; s++) {
			if (c->w[s].efd >= 0) tawc_close(c->w[s].efd);
			c->w[s].efd = -1;
			c->w[s].kind = K_NONE;
		}
		return 0;
	case IPC_OP_MSGGET:
		return msgget(&cl, rq->a[0], rq->a[1]);
	case IPC_OP_MSGSND:
		return msgsnd(c, &cl, rq, data);
	case IPC_OP_MSGRCV:
		return msgrcv(c, &cl, rq, out, out_len);
	case IPC_OP_MSGCTL:
		return msgctl(&cl, rq, data, out, out_len);
	}
	return TAWC_ENOSYS;
}

struct b_iov { void *base; size_t len; };
struct b_msghdr {
	void *name;
	uint32_t namelen, pad;
	struct b_iov *iov;
	size_t iovlen;
	void *control;
	size_t controllen;
	int flags, pad2;
};
struct b_cmsg {
	size_t len;
	int level, type;
	int fd;
	int pad;
};

static void conn_close(struct conn *c)
{
	struct proc *p = proc_find(c->tgid, 0);
	for (int s = 0; s < WAKE_SLOTS; s++)
		if (c->w[s].efd >= 0) tawc_close(c->w[s].efd);
	TAWC_RAW(TAWC_SYS_epoll_ctl, g_epfd, 2 /* DEL */, c->fd, 0, 0, 0);
	tawc_close(c->fd);
	c->used = 0;
	g_nconns--;
	if (p && --p->nconn == 0) proc_exit(p);
}

static void conn_serve(struct conn *c)
{
	struct b_iov iov = { g_in, sizeof(struct ipc_req) + IPC_MAX_PAYLOAD };
	struct b_cmsg cm;
	struct b_msghdr mh = { 0, 0, 0, &iov, 1, &cm, sizeof cm, 0, 0 };
	bzero_(&cm, sizeof cm);
	long n = TAWC_RAW(TAWC_SYS_recvmsg, c->fd, (long)&mh,
			  MSG_DONTWAIT_ | MSG_CMSG_CLOEXEC_, 0, 0, 0);
	if (n == TAWC_EAGAIN || n == TAWC_EINTR) return;
	int in_fd = -1;
	if (n > 0 && mh.controllen >= sizeof cm && cm.level == SOL_SOCKET_ &&
	    cm.type == SCM_RIGHTS_)
		in_fd = cm.fd;
	if (n < (long)sizeof(struct ipc_req)) {
		if (in_fd >= 0) tawc_close(in_fd);
		conn_close(c);
		return;
	}
	const struct ipc_req *rq = (const struct ipc_req *)g_in;
	if ((long)(sizeof *rq + rq->data_len) != n) {
		if (in_fd >= 0) tawc_close(in_fd);
		conn_close(c);
		return;
	}
	struct ipc_rep *rp = (struct ipc_rep *)g_out;
	size_t out_len = 0;
	int out_fd = -1;
	long rv = dispatch(c, rq, g_in + sizeof *rq, in_fd,
			   g_out + sizeof *rp, &out_len, &out_fd);
	if (in_fd >= 0 && rq->op != IPC_OP_WAKE_REGISTER) tawc_close(in_fd);
	if (rq->op == IPC_OP_WAKE_REGISTER && rv < 0 && in_fd >= 0)
		tawc_close(in_fd);
	bzero_(rp, sizeof *rp);
	rp->seq = rq->seq;
	rp->rv = rv;
	rp->data_len = (uint32_t)out_len;
	struct b_iov oiov = { g_out, sizeof *rp + out_len };
	struct b_cmsg ocm = { sizeof(size_t) + 2 * sizeof(int) + sizeof(int),
			      SOL_SOCKET_, SCM_RIGHTS_, out_fd, 0 };
	struct b_msghdr omh = { 0, 0, 0, &oiov, 1, 0, 0, 0, 0 };
	if (out_fd >= 0) {
		omh.control = &ocm;
		omh.controllen = sizeof ocm;
	}
	long s = TAWC_RAW(TAWC_SYS_sendmsg, c->fd, (long)&omh,
			  MSG_DONTWAIT_ | MSG_NOSIGNAL_, 0, 0, 0);
	if (out_fd >= 0) tawc_close(out_fd);
	if (s < 0) conn_close(c);
}

static void conn_accept(void)
{
	for (;;) {
		long fd = TAWC_RAW(TAWC_SYS_accept4, g_listen, 0, 0,
				   B_CLOEXEC, 0, 0);
		if (fd < 0) return;
		struct { int32_t pid; uint32_t uid, gid; } cr = { 0, 0, 0 };
		uint32_t crl = sizeof cr;
		int slot = -1;
		for (int i = 0; i < MAX_CONNS; i++)
			if (!g_conns[i].used) { slot = i; break; }
		struct proc *p = 0;
		if (slot < 0 ||
		    TAWC_RAW(TAWC_SYS_getsockopt, fd, SOL_SOCKET_, SO_PEERCRED_,
			     (long)&cr, (long)&crl, 0) < 0 ||
		    cr.uid != (uint32_t)tawc_getuid() ||
		    !(p = proc_find(cr.pid, 1))) {
			tawc_close((int)fd);
			continue;
		}
		struct conn *c = &g_conns[slot];
		bzero_(c, sizeof *c);
		c->used = 1;
		c->fd = (int)fd;
		c->tgid = cr.pid;
		for (int s = 0; s < WAKE_SLOTS; s++) c->w[s].efd = -1;
		p->nconn++;
		g_nconns++;
		struct b_epev ev = { EPOLLIN_, (uint64_t)slot };
		TAWC_RAW(TAWC_SYS_epoll_ctl, g_epfd, 1 /* ADD */, fd, (long)&ev,
			 0, 0);
	}
}

void tawcroot_ipc_broker_main(int listen_fd)
{
	/* A clean slate: nothing blocked, the terminal's signals ignored
	 * (setsid'd already, but stray pgrp signals), SIGPIPE ignored. */
	uint64_t none = 0;
	TAWC_RAW(TAWC_SYS_rt_sigprocmask, 2 /* SET */, (long)&none, 0, 8, 0, 0);
	struct { unsigned long handler, flags, restorer, mask; } ign =
		{ 1 /* SIG_IGN */, 0, 0, 0 };
	(void)tawc_rt_sigaction(1 /* SIGHUP */, &ign, 0, 8);
	(void)tawc_rt_sigaction(2 /* SIGINT */, &ign, 0, 8);
	(void)tawc_rt_sigaction(13 /* SIGPIPE */, &ign, 0, 8);

	g_listen = listen_fd;
	long fl = tawc_fcntl(listen_fd, 3 /* F_GETFL */, 0);
	tawc_fcntl(listen_fd, 4 /* F_SETFL */, fl | B_NONBLOCK);
	tawc_fcntl(listen_fd, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */);

	g_conns = map(sizeof *g_conns * MAX_CONNS);
	g_procs = map(sizeof *g_procs * MAX_PROCS);
	g_msq = map(sizeof *g_msq * IPC_MNI);
	g_in = map(sizeof(struct ipc_req) + IPC_MAX_PAYLOAD);
	g_out = map(sizeof(struct ipc_rep) + IPC_MAX_PAYLOAD);

	g_epfd = (int)TAWC_RAW(TAWC_SYS_epoll_create1, B_CLOEXEC, 0, 0, 0, 0,
			       0);
	if (g_epfd < 0) tawc_exit_group(71);
	struct b_epev lev = { EPOLLIN_, 0xffffffffULL };
	TAWC_RAW(TAWC_SYS_epoll_ctl, g_epfd, 1, listen_fd, (long)&lev, 0, 0);

	for (;;) {
		conn_accept();
		if (g_nconns == 0 && g_nobjects == 0) {
			/* Idle: give the name up. A client that connected
			 * since the last accept sees a reset and, like one
			 * refused after the close, starts a new broker. */
			tawc_close(g_listen);
			g_listen = -1;
			tawc_exit_group(0);
		}
		struct b_epev evs[64];
		long n = TAWC_RAW(TAWC_SYS_epoll_pwait, g_epfd, (long)evs, 64,
				  -1, 0, 8);
		for (long i = 0; i < n; i++) {
			if (evs[i].data == 0xffffffffULL) continue;
			struct conn *c = &g_conns[evs[i].data];
			if (!c->used) continue;
			if (evs[i].events & EPOLLIN_) conn_serve(c);
			else if (evs[i].events & (EPOLLHUP_ | EPOLLERR_))
				conn_close(c);
		}
	}
}
