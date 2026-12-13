/*
 * pg_clsel_detour.c - EXPERIMENTAL PoC, test stand only.
 *
 * Inline hook (detour) of clauselist_selectivity_ext() in a binary we
 * cannot rebuild.  The vendor build uses -flto, so every caller calls
 * clauselist_selectivity_ext() directly; patching the wrapper
 * clauselist_selectivity() would intercept nothing.
 *
 * x86-64 only.  Overwrites the first 14 bytes of the target with
 * "jmp [rip+0]; .quad detour" and keeps a trampoline holding the stolen
 * instructions followed by a jump back to target+14.  The stolen bytes
 * are compared against an expected pattern; on mismatch nothing is patched.
 */
#include "postgres.h"

#include <dlfcn.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "nodes/pathnodes.h"
#include "optimizer/optimizer.h"
#include "utils/guc.h"

PG_MODULE_MAGIC;

typedef Selectivity (*clsel_fn) (PlannerInfo *root, List *clauses,
								 int varRelid, JoinType jointype,
								 SpecialJoinInfo *sjinfo,
								 bool use_extended_stats);

/* endbr64; push %rbp; mov %rsp,%rbp; push %r15; push %r14; push %r13 */
static const unsigned char expected_prologue[] = {
	0xf3, 0x0f, 0x1e, 0xfa, 0x55, 0x48, 0x89, 0xe5,
	0x41, 0x57, 0x41, 0x56, 0x41, 0x55
};
#define STOLEN_BYTES	14		/* == sizeof(expected_prologue) == abs jmp */

static clsel_fn orig_clsel = NULL;	/* trampoline */
static bool clsel_notice = false;
static double clsel_force = -1.0;

void		_PG_init(void);

/* jmp *0(%rip) ; .quad dest  -- 14 bytes, no register clobbered */
static void
write_abs_jmp(unsigned char *at, const void *dest)
{
	at[0] = 0xff;
	at[1] = 0x25;
	at[2] = at[3] = at[4] = at[5] = 0;
	memcpy(at + 6, &dest, sizeof(dest));
}

/*
 * The detour.  It only observes, unless clsel_detour.force_sel >= 0, in
 * which case a clause list of >= 2 two-relation clauses over the same pair
 * of relations gets that selectivity.  This is enough to see whether the
 * override reaches both the parameterized scan and the join size estimate.
 */
static Selectivity
clsel_detour(PlannerInfo *root, List *clauses, int varRelid,
			 JoinType jointype, SpecialJoinInfo *sjinfo,
			 bool use_extended_stats)
{
	Selectivity s;
	Selectivity ret;
	Relids		rels = NULL;
	int			njc = 0;
	ListCell   *lc;

	foreach(lc, clauses)
	{
		Node	   *c = (Node *) lfirst(lc);

		if (IsA(c, RestrictInfo) &&
			bms_num_members(((RestrictInfo *) c)->clause_relids) == 2)
		{
			njc++;
			rels = bms_add_members(rels, ((RestrictInfo *) c)->clause_relids);
		}
	}

	s = orig_clsel(root, clauses, varRelid, jointype, sjinfo,
				   use_extended_stats);
	ret = s;

	if (njc >= 2 && bms_num_members(rels) == 2)
	{
		if (clsel_force >= 0.0)
			ret = clsel_force;
		if (clsel_notice)
			elog(NOTICE, "clsel_detour[%s]: varRelid=%d jointype=%d "
				 "nclauses=%d joinclauses=%d use_ext=%d orig=%g ret=%g",
				 varRelid != 0 ? "param-scan" : "join",
				 varRelid, (int) jointype, list_length(clauses), njc,
				 (int) use_extended_stats, s, ret);
	}
	bms_free(rels);
	return ret;
}

static void
install_detour(void)
{
	unsigned char *target;
	unsigned char *tramp;
	unsigned char patch[STOLEN_BYTES];
	long		pg = sysconf(_SC_PAGESIZE);
	uintptr_t	start;
	uintptr_t	end;

	target = (unsigned char *) dlsym(RTLD_DEFAULT, "clauselist_selectivity_ext");
	if (target == NULL)
		target = (unsigned char *) &clauselist_selectivity_ext;

	if (memcmp(target, expected_prologue, STOLEN_BYTES) != 0)
	{
		ereport(WARNING,
				(errmsg("clsel_detour: unexpected prologue at %p, not patching",
						target),
				 errdetail("first bytes: %02x %02x %02x %02x %02x %02x %02x %02x",
						   target[0], target[1], target[2], target[3],
						   target[4], target[5], target[6], target[7])));
		return;
	}

	/* trampoline: stolen instructions + jump back past them */
	tramp = mmap(NULL, pg, PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (tramp == MAP_FAILED)
		elog(ERROR, "clsel_detour: mmap failed: %m");
	memcpy(tramp, target, STOLEN_BYTES);
	write_abs_jmp(tramp + STOLEN_BYTES, target + STOLEN_BYTES);
	if (mprotect(tramp, pg, PROT_READ | PROT_EXEC) != 0)
		elog(ERROR, "clsel_detour: mprotect(trampoline) failed: %m");
	orig_clsel = (clsel_fn) tramp;

	/* overwrite the target's first 14 bytes with a jump to the detour */
	start = (uintptr_t) target & ~((uintptr_t) pg - 1);
	end = ((uintptr_t) target + STOLEN_BYTES + pg - 1) & ~((uintptr_t) pg - 1);
	if (mprotect((void *) start, end - start,
				 PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
	{
		ereport(WARNING,
				(errmsg("clsel_detour: cannot make text writable: %m"),
				 errhint("W^X policy (SELinux execmod, MDWE, hardened kernel)?")));
		orig_clsel = NULL;
		return;
	}
	write_abs_jmp(patch, (const void *) clsel_detour);
	memcpy(target, patch, STOLEN_BYTES);
	(void) mprotect((void *) start, end - start, PROT_READ | PROT_EXEC);
	__builtin___clear_cache((char *) target, (char *) target + STOLEN_BYTES);

	elog(LOG, "clsel_detour: clauselist_selectivity_ext at %p patched, "
		 "trampoline at %p, pid %d", target, tramp, MyProcPid);
}

void
_PG_init(void)
{
	DefineCustomBoolVariable("clsel_detour.notice",
							 "Emit a NOTICE for multi-clause two-relation lists.",
							 NULL, &clsel_notice, false, PGC_USERSET, 0,
							 NULL, NULL, NULL);
	DefineCustomRealVariable("clsel_detour.force_sel",
							 "If >= 0, force this selectivity for such lists.",
							 NULL, &clsel_force, -1.0, -1.0, 1.0, PGC_USERSET, 0,
							 NULL, NULL, NULL);
	MarkGUCPrefixReserved("clsel_detour");

	install_detour();
}
