/*
 * report.c - SIGSEGV handler and structured bug report, timestamp build only.
 *
 * On a fault the handler works out what the faulting address belonged to,
 * replays that page's event log, and prints:
 *   - the fault address and whether the access was a read or a write
 *   - the program counter of the faulting instruction, resolved to
 *     function+offset and, when addr2line and debug info exist, file:line
 *   - the call site (a return address inside the caller of malloc/free),
 *     thread and time of the allocation and of the free
 *   - the bug type: Type 1 clean use after free, or Type 2 reuse
 *
 * Only the first faulting thread reports. Others block until it exits.
 */
#ifdef MJOLNIR_TIMESTAMP

#define _GNU_SOURCE
#include "efence.h"
#include "mjolnir.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/wait.h>

static atomic_flag reportInProgress = ATOMIC_FLAG_INIT;

/* Calibration pair taken at install time: cycles to nanoseconds later. */
static uint64_t tsc0;
static uint64_t ns0;

static uint64_t
nowNs(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Cycles per nanosecond measured since install, or 0 when too soon to say. */
static double
cyclesPerNs(void)
{
	uint64_t dn = nowNs() - ns0;
	uint64_t dt = Mj_Tsc() - tsc0;

	if ( dn < 1000000ull )		/* under 1 ms of baseline: not reliable */
		return 0.0;
	return (double)dt / (double)dn;
}

/* ------------------------------------------------------------------------
 * Program counter resolution.
 * ------------------------------------------------------------------------ */

/* Ask addr2line for "file:line". Best effort, returns 1 on success. */
static int
lineLookup(const char *path, uintptr_t addr, char *out, size_t outSize)
{
	int   fds[2];
	pid_t pid;
	char  hex[32], buf[512];
	ssize_t got, total = 0;
	char *nl, *loc;

	if ( pipe(fds) != 0 )
		return 0;
	snprintf(hex, sizeof(hex), "0x%lx", (unsigned long)addr);

	pid = vfork();
	if ( pid < 0 ) {
		close(fds[0]);
		close(fds[1]);
		return 0;
	}
	if ( pid == 0 ) {
		int nul;

		dup2(fds[1], 1);
		nul = open("/dev/null", O_WRONLY);
		if ( nul >= 0 )
			dup2(nul, 2);
		close(fds[0]);
		close(fds[1]);
		execlp("addr2line", "addr2line", "-f", "-C", "-s", "-e", path, hex,
		       (char *)0);
		_exit(127);
	}
	close(fds[1]);
	while ( total < (ssize_t)sizeof(buf) - 1
	     && (got = read(fds[0], buf + total, sizeof(buf) - 1 - total)) > 0 )
		total += got;
	close(fds[0]);
	waitpid(pid, 0, 0);
	buf[total] = 0;

	nl = strchr(buf, '\n');		/* first line: function name */
	if ( !nl )
		return 0;
	loc = nl + 1;
	if ( (nl = strchr(loc, '\n')) != 0 )
		*nl = 0;
	if ( loc[0] == '?' || loc[0] == 0 )
		return 0;
	snprintf(out, outSize, "%s", loc);
	return 1;
}

/*
 * Describe a code address as "function+0xoff (file:line)". Return addresses
 * point just after a call, so isReturn backs up one byte to land inside the
 * call instruction and therefore on the right source line.
 */
static void
describePc(const void *pc, int isReturn, char *out, size_t n)
{
	Dl_info     dli;
	uintptr_t   a = (uintptr_t)pc - (isReturn ? 1u : 0u);
	char        line[256];
	const char *path;
	uintptr_t   lookupAddr;

	if ( !pc ) {
		snprintf(out, n, "(unknown)");
		return;
	}
	if ( !dladdr((void *)a, &dli) || !dli.dli_fname ) {
		snprintf(out, n, "%p", pc);
		return;
	}

	if ( dli.dli_sname )
		snprintf(out, n, "%s+0x%lx", dli.dli_sname,
		         (unsigned long)(a - (uintptr_t)dli.dli_saddr));
	else
		snprintf(out, n, "%p", pc);

	path = dli.dli_fname;
	if ( access(path, 0) != 0 )
		path = "/proc/self/exe";
	/* Position independent images want an offset, fixed ones the address. */
	lookupAddr = ((uintptr_t)dli.dli_fbase < 0x10000000ul)
	             ? a : a - (uintptr_t)dli.dli_fbase;
	if ( lineLookup(path, lookupAddr, line, sizeof(line)) ) {
		size_t len = strlen(out);
		snprintf(out + len, n - len, " (%s)", line);
	}
}

static void
printSite(const char *label, const EvLogEntry *e, double cpn, uint64_t refTsc)
{
	char where[400];

	describePc(e->pc, 1, where, sizeof(where));
	fprintf(stderr, "%s thread %lu at %s", label, (unsigned long)e->tid, where);
	if ( cpn > 0.0 && refTsc >= e->tsc )
		fprintf(stderr, ", %.1f us before the fault",
		        (double)(refTsc - e->tsc) / cpn / 1000.0);
	fprintf(stderr, "\n");
}

/* ------------------------------------------------------------------------
 * Fault info from the signal context.
 * ------------------------------------------------------------------------ */
static void
readContext(void *ucArg, FaultInfo *fi)
{
	fi->pc      = 0;
	fi->isWrite = -1;
#if defined(__x86_64__)
	{
		ucontext_t *uc = (ucontext_t *)ucArg;

		fi->pc      = (void *)uc->uc_mcontext.gregs[REG_RIP];
		fi->isWrite = (uc->uc_mcontext.gregs[REG_ERR] & 2) ? 1 : 0;
	}
#elif defined(__aarch64__)
	{
		ucontext_t *uc = (ucontext_t *)ucArg;

		fi->pc = (void *)uc->uc_mcontext.pc;
	}
#else
	(void)ucArg;
#endif
}

/* ------------------------------------------------------------------------
 * Classification from 2-level per-thread logs.
 * ------------------------------------------------------------------------ */
#define MAX_REPLAY_EVENTS 4096

typedef struct {
	const EvLogEntry *lastFree;
	const EvLogEntry *allocBeforeFree;
	const EvLogEntry *newestAlloc;
	unsigned          allocs;	/* allocs seen for this block in the ring */
	int               wrapped;	/* older history has been pruned          */
} History;

static void
replayEvents(const EvLogEntry *events, size_t count, int wrapped, History *h)
{
	size_t i;

	memset(h, 0, sizeof(*h));
	h->wrapped = wrapped;

	/* Walk oldest to newest according to coordinated logical sequence */
	for ( i = 0; i < count; i++ ) {
		const EvLogEntry *e = &events[i];

		if ( e->type == MJ_EV_FREE ) {
			h->lastFree = e;
			h->allocBeforeFree = h->newestAlloc;
		}
		else {
			h->allocs++;
			h->newestAlloc = e;
		}
	}
}

static void
printHistory(const History *h, double cpn, uint64_t fault_tsc)
{
	if ( h->allocBeforeFree )
		printSite("Allocated by", h->allocBeforeFree, cpn, fault_tsc);
	else
		fprintf(stderr, "Allocated by: not in the log%s\n",
		        h->wrapped ? " (older history was pruned)" : "");
	if ( h->lastFree )
		printSite("Freed by    ", h->lastFree, cpn, fault_tsc);
	else
		fprintf(stderr, "Freed by:     no free in the log%s\n",
		        h->wrapped ? " (older history was pruned)" : "");
}

static void
printSlabReport(const SlabHit *hit, const FaultInfo *fi, double cpn)
{
	uintptr_t         pageKey = MJ_TAG_ADDR(hit->pageTag, MJ_PAGE_FLAG_MASK);
	static EvLogEntry events[MAX_REPLAY_EVENTS];
	int               wrapped = 0;
	size_t            count;
	History           h;
	int               reused = (hit->slotTag & MJ_SLOT_REUSED) != 0;
	int               freed  = (hit->slotTag & MJ_SLOT_PROTECTED) != 0;

	count = EvLog_Collect(pageKey, hit->firstSlot, hit->nslots, 0,
	                      events, MAX_REPLAY_EVENTS, &wrapped);
	replayEvents(events, count, wrapped, &h);

	fprintf(stderr, "Block:        %zu bytes at %p (slot %u, %u slot%s of "
	        "page %p)\n", hit->userSize, (void *)hit->userAddress,
	        hit->firstSlot, hit->nslots, hit->nslots == 1 ? "" : "s",
	        (void *)pageKey);
	fprintf(stderr, "Flags:        slot %s%s%s, page %s\n",
	        freed ? "PROTECTED" : "live",
	        (hit->slotTag & MJ_SLOT_RETIRED) ? " RETIRED" : "",
	        reused ? " REUSED" : "",
	        (hit->pageTag & MJ_PAGE_PROTECTED) ? "PROTECTED" : "open");
	printHistory(&h, cpn, fi->tsc);

	if ( !freed ) {
		fprintf(stderr, "Bug type: not a use after free, the block is "
		        "still allocated\n");
	}
	else if ( reused || h.allocs >= 2 ) {
		fprintf(stderr, "Bug type: Type 2, reuse. This slot was handed "
		        "out more than once, so the stale\n"
		        "              pointer may belong to an earlier owner "
		        "(ambiguous, check both alloc sites)\n");
	}
	else if ( h.lastFree ) {
		fprintf(stderr, "Bug type: Type 1, clean use after free. The "
		        "block was freed and not reused.\n");
	}
	else {
		fprintf(stderr, "Bug type: unknown, no free in the log%s\n",
		        h.wrapped ? " (history pruned)" : "");
	}
}

static void
printLegacyReport(const LegacyHit *hit, const FaultInfo *fi, double cpn)
{
	uintptr_t         page = fi->fault & ~MJ_PAGE_FLAG_MASK;
	static EvLogEntry events[MAX_REPLAY_EVENTS];
	int               wrapped = 0;
	size_t            count = 0;
	History           h;
	int               i;

	/* Legacy blocks log under the page holding their user address. Walk
	 * back a few pages so faults deep inside a large block still match. */
	for ( i = 0; i < 256 && count == 0; i++, page -= MJ_PAGE_BYTES ) {
		count = EvLog_Collect(page, 0, 0, 1, events, MAX_REPLAY_EVENTS, &wrapped);
	}
	replayEvents(events, count, wrapped, &h);

	fprintf(stderr, "Block:        %zu bytes at %p (large allocation, guard "
	        "page layout)\n", hit->userSize, hit->userAddress);
	printHistory(&h, cpn, fi->tsc);
	if ( hit->mode == 1 )
		fprintf(stderr, "Bug type: %s\n", h.lastFree
		        ? "Type 1, clean use after free. The block was freed and not reused."
		        : "unknown, no free in the log");
	else
		fprintf(stderr, "Bug type: not a use after free: the fault is in "
		        "the guard page next to a live block (buffer overrun)\n");
}

/* ------------------------------------------------------------------------
 * Handler.
 * ------------------------------------------------------------------------ */
static void
sigsegvHandler(int sig, siginfo_t *info, void *ucArg)
{
	FaultInfo fi;
	char      where[400];
	SlabHit   sh;
	LegacyHit lh;
	double    cpn;

	(void)sig;

	/*
	 * First faulting thread reports. Any other must not _exit(), because
	 * that would tear the process down in the middle of the report, so it
	 * parks here and the winner's own _exit() ends the process.
	 */
	if ( atomic_flag_test_and_set(&reportInProgress) )
		for ( ;; )
			pause();

	fi.tsc   = Mj_Tsc();
	fi.fault = (uintptr_t)info->si_addr;
	readContext(ucArg, &fi);

	/*
	 * Take the allocator lock so no other thread changes the tables or
	 * re-protects the allocation list while this report reads them. It is
	 * never released: this handler always ends in _exit().
	 */
	EF_Lock();
	cpn = cyclesPerNs();

	fprintf(stderr, "\n================ Mjolnir bug report ================\n");
	fprintf(stderr, "Fault address: %p (%s)\n", (void *)fi.fault,
	        fi.isWrite < 0 ? "access type unknown"
	                       : fi.isWrite ? "write" : "read");
	describePc(fi.pc, 0, where, sizeof(where));
	fprintf(stderr, "Faulting PC:   %p in %s\n", fi.pc, where);
	fprintf(stderr, "Faulting thread: %lu\n", (unsigned long)pthread_self());

	if ( Slab_Lookup(fi.fault, &sh) )
		printSlabReport(&sh, &fi, cpn);
	else if ( EF_LegacyLookup(fi.fault, &lh) )
		printLegacyReport(&lh, &fi, cpn);
	else {
		fprintf(stderr, "This address is not inside any block Mjolnir "
		        "tracks.\nIt may be a wild pointer or an overrun of "
		        "something outside the allocator.\n");
	}

	fprintf(stderr, "======================================================\n");
	fflush(stderr);
	_exit(139);
}

void
Report_Install(void)
{
	struct sigaction sa;

	/* Unbuffered, so _exit() can never cut a report short. */
	setvbuf(stderr, NULL, _IONBF, 0);

	ns0  = nowNs();
	tsc0 = Mj_Tsc();

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sigsegvHandler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
}

#endif /* MJOLNIR_TIMESTAMP */
