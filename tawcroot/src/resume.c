/* See include/resume.h. */

#include <stddef.h>
#include <stdint.h>

#include "arch.h"
#include "errno_neg.h"
#include "resume.h"
#include "usercopy.h"

long tawcroot_rewind(ucontext_t *uc)
{
	uintptr_t pc = tawcroot_arch_resume_pc(uc) -
		       TAWCROOT_ARCH_SYSCALL_INSN_LEN;
	unsigned char insn[TAWCROOT_ARCH_SYSCALL_INSN_LEN];
	/* The guest jumped here by trapping, so the bytes are its own
	 * code; still read them guarded (execute-only text faults). */
	if (tawc_copy_from_guest(insn, sizeof insn, (const void *)pc) < 0 ||
	    !tawcroot_arch_is_syscall_insn(insn))
		return TAWC_ENOSYS;
	tawcroot_arch_set_pc(uc, pc);
	return TAWCROOT_RV_RESUMED;
}

/* ---------- handoff ---------- */

#include "handoff_nr.h"
#include "path_scratch.h"

#define HANDOFF_MAGIC 0x74617763686f6666ULL   /* "tawchoff" */

struct handoff_hdr {
	uint64_t magic;       /* HANDOFF_MAGIC ^ block address */
	uint32_t post;
	uint32_t len;
	uint64_t args[6];
	uint64_t frame[TAWCROOT_ARCH_FRAME_WORDS];
};
#define HDR_SIZE ((sizeof(struct handoff_hdr) + 15) & ~(size_t)15)

static tawcroot_handoff_post_fn g_post[TAWC_HANDOFF_POST_COUNT_];

void tawcroot_handoff_register_post(int id, tawcroot_handoff_post_fn fn)
{
	if (id > 0 && id < TAWC_HANDOFF_POST_COUNT_) g_post[id] = fn;
}

static uintptr_t block_addr(const ucontext_t *uc, size_t len)
{
	uintptr_t top = tawcroot_arch_sp(uc) - TAWCROOT_ARCH_RED_ZONE;
	return (top - HDR_SIZE - ((len + 15) & ~(size_t)15)) & ~(uintptr_t)15;
}

uintptr_t tawcroot_handoff_scratch_addr(const ucontext_t *uc, size_t len)
{
	return block_addr(uc, len) + HDR_SIZE;
}

long tawcroot_handoff(ucontext_t *uc, long nr, const long args[6],
		      int post, const void *scratch, size_t len)
{
	if (len > TAWCROOT_HANDOFF_SCRATCH_MAX ||
	    post < 0 || post >= TAWC_HANDOFF_POST_COUNT_)
		return TAWC_EINVAL;
	tawcroot_syscall_args orig;
	tawcroot_arch_read_args(uc, &orig);
	uintptr_t b = block_addr(uc, len);
	struct handoff_hdr h;
	h.magic = HANDOFF_MAGIC ^ (uint64_t)b;
	h.post = (uint32_t)post;
	h.len = (uint32_t)len;
	h.args[0] = (uint64_t)orig.a;
	h.args[1] = (uint64_t)orig.b;
	h.args[2] = (uint64_t)orig.c;
	h.args[3] = (uint64_t)orig.d;
	h.args[4] = (uint64_t)orig.e;
	h.args[5] = (uint64_t)orig.f;
	tawcroot_arch_frame_save(uc, h.frame);
	/* Scratch first: the header's magic is what makes a block valid. */
	if ((len && tawc_copy_to_guest((void *)(b + HDR_SIZE), scratch,
				       len) < 0) ||
	    tawc_copy_to_guest((void *)b, &h, sizeof h) < 0)
		return TAWC_EFAULT;

	tawcroot_arch_set_nr(uc, nr);
	for (int i = 0; i < 6; i++) tawcroot_arch_set_arg(uc, i, args[i]);
	tawcroot_arch_set_sp(uc, b);
	tawcroot_arch_set_pc(uc, (uintptr_t)tawcroot_handoff_insn);
	return TAWCROOT_RV_RESUMED;
}

int tawcroot_handoff_finish(ucontext_t *uc)
{
	uintptr_t b = tawcroot_arch_sp(uc);
	struct handoff_hdr h;
	if ((b & 15) || tawc_copy_from_guest(&h, sizeof h, (void *)b) < 0 ||
	    h.magic != (HANDOFF_MAGIC ^ (uint64_t)b) ||
	    h.post >= TAWC_HANDOFF_POST_COUNT_ ||
	    h.len > TAWCROOT_HANDOFF_SCRATCH_MAX)
		return 0;
	long rv = tawcroot_arch_handoff_result(uc);
	/* A stale block below SP is harmless: the magic binds it to an
	 * address only a live handoff puts SP at. */
	tawcroot_arch_frame_restore(uc, h.frame);
	tawcroot_handoff_post_fn fn = h.post ? g_post[h.post] : 0;
	if (fn) {
		TAWCROOT_PATH_SCRATCH_AUTO(scratch);
		void *buf = scratch->buf[0];
		_Static_assert(TAWCROOT_HANDOFF_SCRATCH_MAX <=
			       TAWCROOT_PATH_SCRATCH_SIZE, "scratch fits");
		long args[6];
		for (int i = 0; i < 6; i++) args[i] = (long)h.args[i];
		if (h.len && tawc_copy_from_guest(buf, h.len,
						  (void *)(b + HDR_SIZE)) < 0)
			rv = TAWC_EFAULT;
		else
			rv = fn(uc, rv, args, buf, h.len);
	}
	if (rv != TAWCROOT_RV_RESUMED) tawcroot_arch_write_return(uc, rv);
	return 1;
}
