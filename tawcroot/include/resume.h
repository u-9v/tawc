/* Finishing a trapped call in guest context instead of in the handler
 * (notes/tawcroot/sigsys-handler.md "Blocking calls"). A dispatch
 * handler that set the saved frame up itself returns
 * TAWCROOT_RV_RESUMED, and the SIGSYS handler then leaves the return
 * register alone. */

#pragma once

#include <limits.h>
#include <ucontext.h>

#include "arch.h"

/* Never a syscall result: not -errno, and in the kernel half on both
 * arches. */
#define TAWCROOT_RV_RESUMED LONG_MIN

/* Rewind: move the saved PC back onto the guest's own syscall
 * instruction, so sigreturn re-executes it with the frame's (possibly
 * rewritten) argument registers, the guest's mask and stack. The
 * kernel's seccomp rollback already restored the number and first
 * argument. Only argument registers within the syscall's arity may
 * have been changed, and only to point at byte-identical, immutable
 * memory (the register rule). Returns TAWCROOT_RV_RESUMED, or -errno
 * when the instruction before the PC is not a syscall (nothing is
 * changed then). */
long tawcroot_rewind(ucontext_t *uc);

/* Handoff: run a (possibly rewritten) call from a trampoline in guest
 * context, then finish it in the handler.
 *
 *  1. tawcroot_handoff writes a save block below the guest SP (past the
 *     red zone): the guest's registers, its original arguments, a
 *     post-phase id and a scratch area. It points the saved PC at the
 *     trampoline, SP at the block, and loads `nr`/`args` into the
 *     syscall registers.
 *  2. sigreturn runs the call at tawcroot_handoff_insn, an allowlisted
 *     IP, with the guest's own mask and stack: signals, SA_RESTART,
 *     stop/continue and nesting behave as the kernel makes them.
 *  3. A marker syscall traps back; tawcroot_handoff_finish runs the post
 *     phase, restores the registers and returns the result at the
 *     guest's resume PC.
 *
 * Rule: nothing tawcroot owns lives across the wait except the block
 * itself. A guest handler may siglongjmp away, fork, or exit the
 * thread during the call, and nothing then needs cleaning up.
 *
 * Divergence: during the wait the guest's async handlers see a
 * tawcroot PC and registers (pthread_cancel of a thread blocked there
 * acts when the call returns). */

#define TAWCROOT_HANDOFF_SCRATCH_MAX 4096

enum {
	TAWC_HANDOFF_POST_NONE = 0,
	TAWC_HANDOFF_POST_SELECT,     /* syscalls_legacy_x86.c */
	TAWC_HANDOFF_POST_OPEN,       /* syscalls_fs.c */
	TAWC_HANDOFF_POST_TCSETS2,    /* syscalls_ioctl.c */
	TAWC_HANDOFF_POST_COUNT_ = 16,
};

/* Post phase, at the marker, with `uc` already restored to the guest's
 * original trap frame: `rv` is the trampoline call's result, `args` the
 * guest's original arguments, `scratch` a handler-side copy of the
 * scratch area (only 4-byte aligned). Returns the guest's result, or chains: starts another
 * handoff from `uc` and returns its TAWCROOT_RV_RESUMED (a fallback
 * that must wait too). Must not block. The block lives in guest
 * memory, so a post phase must cope with any contents. */
typedef long (*tawcroot_handoff_post_fn)(ucontext_t *uc, long rv,
					 const long args[6], void *scratch,
					 size_t len);

/* Init-time registration of post phase `id` (1..COUNT_-1). */
void tawcroot_handoff_register_post(int id, tawcroot_handoff_post_fn fn);

/* The guest address the scratch area of a `len`-byte handoff from this
 * frame will have, so arguments can point into it. */
uintptr_t tawcroot_handoff_scratch_addr(const ucontext_t *uc, size_t len);

/* Start a handoff. Returns TAWCROOT_RV_RESUMED, or -errno with nothing
 * changed (guest stack unwritable, scratch too big): the caller then
 * completes the call some other way. */
long tawcroot_handoff(ucontext_t *uc, long nr, const long args[6],
		      int post, const void *scratch, size_t len);

/* At a trap from tawcroot_handoff_marker_ret: finish the handoff whose
 * block is at SP. Returns 0 when there is no valid block there (a
 * guest jumped to the marker), and the trap is then dispatched as an
 * ordinary call. */
int tawcroot_handoff_finish(ucontext_t *uc);

extern char tawcroot_handoff_insn[];
extern char tawcroot_handoff_ret[];
extern char tawcroot_handoff_marker_ret[];
