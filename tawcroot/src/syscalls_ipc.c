/* SysV IPC syscalls, answered by the IPC broker (include/ipc.h), and the
 * fork hook the broker's process accounting needs.
 *
 * Blocking calls get IPC_WOULD_BLOCK from the broker and wait in guest
 * context (tawcroot_ipc_wait); their post phase drains the wakeup and
 * retries, with a[5] = 1 so an object removed meanwhile reads -EIDRM,
 * as for the kernel's sleepers. */

#include <stddef.h>
#include <stdint.h>

#include <linux/ipc.h>
#include <linux/msg.h>
#include <asm/msgbuf.h>

#include "arch.h"
#include "dispatch.h"
#include "errno_neg.h"
#include "ipc.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "resume.h"
#include "sysnr.h"
#include "usercopy.h"

#define IPC_64_ 0x0100
#define CLONE_VM_ 0x100

void tawcroot_socket_after_fork(void);

/* ---------- waits ---------- */

/* `rv` from a call that may have to wait: start the wait, or report a
 * missing wake slot as an early return. */
static long maybe_wait(ucontext_t *uc, long rv, int slot, int post,
		       uint64_t deadline)
{
	if (rv == IPC_WOULD_BLOCK) {
		long w = tawcroot_ipc_wait(uc, slot, post, deadline);
		return w == TAWC_EAGAIN ? TAWC_EINTR : w;
	}
	return rv;
}

/* The trampoline's ppoll ended: a signal (-EINTR, the call's result) or
 * a wakeup/timeout (retry). */
static int wait_interrupted(long rv, void *scratch, size_t len)
{
	uint64_t deadline;
	(void)tawcroot_ipc_wait_expired(scratch, len, &deadline);
	return rv == TAWC_EINTR;
}

/* ---------- msg ---------- */

static long handle_msgget(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	const int64_t a[6] = { args->a, args->b, 0, 0, 0, 0 };
	struct ipc_rep rep;
	return tawcroot_ipc_call(IPC_OP_MSGGET, a, 0, 0, 0, 0, &rep, 0);
}

static long do_msgsnd(ucontext_t *uc, const tawcroot_syscall_args *x,
		      int retry)
{
	long id = x->a, sz = x->c, flg = x->d;
	if (sz < 0 || sz > IPC_MSGMAX || id < 0) return TAWC_EINVAL;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[0];
	_Static_assert(sizeof scratch->buf >= IPC_MSGMAX + sizeof(long),
		       "msg buffer");
	if (tawc_copy_from_guest(buf, sizeof(long) + (size_t)sz,
				 (const void *)(uintptr_t)x->b) < 0)
		return TAWC_EFAULT;
	int slot = (flg & IPC_NOWAIT) ? IPC_NO_WAKE : tawcroot_ipc_wake_slot();
	const int64_t a[6] = { id, flg, slot, 0, 0, retry };
	struct ipc_rep rep;
	long rv = tawcroot_ipc_call(IPC_OP_MSGSND, a, buf,
				    sizeof(long) + (size_t)sz, 0, 0, &rep, 0);
	if (rv == TAWC_EAGAIN && slot == IPC_NO_WAKE && !(flg & IPC_NOWAIT))
		return TAWC_EINTR;
	return maybe_wait(uc, rv, slot, TAWC_HANDOFF_POST_MSGSND, 0);
}

static long msgsnd_post(ucontext_t *uc, long rv,
			const tawcroot_syscall_args *orig, void *scratch,
			size_t len)
{
	if (wait_interrupted(rv, scratch, len)) return TAWC_EINTR;
	return do_msgsnd(uc, orig, 1);
}

static long handle_msgsnd(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	return do_msgsnd(uc, args, 0);
}

static long do_msgrcv(ucontext_t *uc, const tawcroot_syscall_args *x,
		      int retry)
{
	long id = x->a, sz = x->c, type = x->d, flg = x->e;
	if (sz < 0 || id < 0) return TAWC_EINVAL;
	TAWCROOT_PATH_SCRATCH_AUTO(scratch);
	char *buf = scratch->buf[0];
	size_t cap = sizeof(long) + (size_t)(sz > IPC_MSGMAX ? IPC_MSGMAX : sz);
	int slot = (flg & IPC_NOWAIT) ? IPC_NO_WAKE : tawcroot_ipc_wake_slot();
	const int64_t a[6] = { id, sz, type, flg, slot, retry };
	struct ipc_rep rep;
	long rv = tawcroot_ipc_call(IPC_OP_MSGRCV, a, 0, 0, buf, cap, &rep, 0);
	if (rv >= 0) {
		/* Like the kernel, a message that can't be copied out is
		 * lost. */
		if (tawc_copy_to_guest((void *)(uintptr_t)x->b, buf,
				       sizeof(long) + (size_t)rv) < 0)
			return TAWC_EFAULT;
		return rv;
	}
	if (rv == TAWC_EAGAIN && slot == IPC_NO_WAKE && !(flg & IPC_NOWAIT))
		return TAWC_EINTR;
	return maybe_wait(uc, rv, slot, TAWC_HANDOFF_POST_MSGRCV, 0);
}

static long msgrcv_post(ucontext_t *uc, long rv,
			const tawcroot_syscall_args *orig, void *scratch,
			size_t len)
{
	if (wait_interrupted(rv, scratch, len)) return TAWC_EINTR;
	return do_msgrcv(uc, orig, 1);
}

static long handle_msgrcv(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	return do_msgrcv(uc, args, 0);
}

static long handle_msgctl(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)uc;
	long cmd = args->b & ~IPC_64_;
	void *gbuf = (void *)(uintptr_t)args->c;
	struct msqid64_ds ds;
	const void *in = 0;
	size_t in_len = 0, out_len = 0;
	switch (cmd) {
	case IPC_SET:
		if (tawc_copy_from_guest(&ds, sizeof ds, gbuf) < 0)
			return TAWC_EFAULT;
		in = &ds;
		in_len = sizeof ds;
		break;
	case IPC_STAT: case MSG_STAT: case MSG_STAT_ANY:
		out_len = sizeof(struct msqid64_ds);
		break;
	case IPC_INFO: case MSG_INFO:
		out_len = sizeof(struct msginfo);
		break;
	}
	union { struct msqid64_ds ds; struct msginfo mi; } out;
	const int64_t a[6] = { args->a, cmd, 0, 0, 0, 0 };
	struct ipc_rep rep;
	long rv = tawcroot_ipc_call(IPC_OP_MSGCTL, a, in, in_len, &out,
				    sizeof out, &rep, 0);
	if (rv >= 0 && out_len && rep.data_len >= out_len &&
	    tawc_copy_to_guest(gbuf, &out, out_len) < 0)
		return TAWC_EFAULT;
	return rv;
}

/* ---------- SysV shm attach table (filled in with shm support) ---------- */

size_t tawcroot_ipc_shm_attached_ids(int *out, size_t cap)
{
	(void)out;
	(void)cap;
	return 0;
}

void tawcroot_ipc_shm_forget_all(void) {}

/* ---------- fork ---------- */

/* A fork-like clone (no CLONE_VM) runs as a handoff so that the child
 * passes through here before any guest code: it drops the copies of
 * its parent's broker connection, wake fds and handoff slots, and
 * resets locks a parent thread may have held at the fork. A child with
 * a stack of its own resumes on it. */
static void child_reset(int parent_tid)
{
	tawcroot_handoff_fork_child(parent_tid);
	tawcroot_socket_after_fork();
	tawcroot_ipc_after_fork();
}

static long clone_post(ucontext_t *uc, long rv,
		       const tawcroot_syscall_args *orig, void *scratch,
		       size_t len)
{
	(void)scratch;
	(void)len;
	if (rv != 0) return rv;
	child_reset(tawcroot_handoff_finishing_tid());
	if (orig->nr == TAWC_SYS_clone && orig->b)
		tawcroot_arch_set_sp(uc, (uintptr_t)orig->b);
	return 0;
}

static long clone_handoff(ucontext_t *uc, const long a[6])
{
	long rv = tawcroot_handoff(uc, TAWC_SYS_clone, a,
				   TAWC_HANDOFF_POST_CLONE, 0, 0);
	if (rv != TAWC_EAGAIN) return rv;
	/* No slot: a stackless fork can still run here (the child
	 * returns through this frame); one with a new stack can't. */
	if (a[1]) return TAWC_EAGAIN;
	int tid = (int)TAWC_RAW(TAWC_SYS_gettid, 0, 0, 0, 0, 0, 0);
	rv = TAWC_RAW(TAWC_SYS_clone, a[0], a[1], a[2], a[3], a[4], a[5]);
	if (rv == 0) child_reset(tid);
	return rv;
}

static long handle_clone(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	const long a[6] = { args->a, args->b, args->c, args->d, args->e,
			    args->f };
	return clone_handoff(uc, a);
}

#if defined(__x86_64__)
static long handle_fork(const tawcroot_syscall_args *args, ucontext_t *uc)
{
	(void)args;
	const long a[6] = { 17 /* SIGCHLD */, 0, 0, 0, 0, 0 };
	return clone_handoff(uc, a);
}
#endif

void tawcroot_ipc_register(void)
{
	tawcroot_dispatch_install(TAWC_SYS_msgget, handle_msgget);
	tawcroot_dispatch_install(TAWC_SYS_msgsnd, handle_msgsnd);
	tawcroot_dispatch_install(TAWC_SYS_msgrcv, handle_msgrcv);
	tawcroot_dispatch_install(TAWC_SYS_msgctl, handle_msgctl);
	tawcroot_handoff_register_post(TAWC_HANDOFF_POST_MSGSND, msgsnd_post);
	tawcroot_handoff_register_post(TAWC_HANDOFF_POST_MSGRCV, msgrcv_post);

	tawcroot_dispatch_install(TAWC_SYS_clone, handle_clone);
	tawcroot_dispatch_trap_if(TAWC_SYS_clone, TAWC_TRAP_ARG_BITS_CLEAR, 0,
				  CLONE_VM_);
#if defined(__x86_64__)
	tawcroot_dispatch_install(TAWC_SYS_fork, handle_fork);
#endif
	tawcroot_handoff_register_post(TAWC_HANDOFF_POST_CLONE, clone_post);
}
