/*
 * mjolnir.h - declarations shared by the Mjolnir additions to Electric Fence.
 *
 * Mjolnir adds three things on top of the original allocator:
 *
 *   slab.c    a slot allocator. Small requests are served from 128 byte slots
 *             carved out of shared 4 KB physical pages. Every live allocation
 *             gets its own virtual alias of its page, so the hardware can still
 *             fault on one freed slot even though its neighbours share memory.
 *   evlog.c   a per page event log (hash map of circular arrays) stamped with
 *             the CPU cycle counter. Only built with MJOLNIR_TIMESTAMP.
 *   report.c  the SIGSEGV handler that turns a bare crash into a readable,
 *             classified bug report. Only built with MJOLNIR_TIMESTAMP.
 *
 * Every function here that touches allocator state must be called with the
 * allocator lock held (EF_Lock), exactly like the original code in efence.c.
 */
#ifndef MJOLNIR_H
#define MJOLNIR_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

/* ------------------------------------------------------------------------
 * Geometry.
 *
 * Slots are 128 bytes and pages are 4 KB, so a page holds 32 slots. A slot
 * address is always 128 byte aligned, which leaves its low 7 bits free, and
 * a page address is always 4 KB aligned, which leaves its low 12 bits free.
 * Those spare bits carry the protection flags below, so the flags travel
 * with the address and cost no extra field.
 * ------------------------------------------------------------------------ */
#define MJ_PAGE_BYTES        4096u
#define MJ_SLOT_BYTES        128u
#define MJ_SLOTS_PER_PAGE    (MJ_PAGE_BYTES / MJ_SLOT_BYTES)
#define MJ_SLOT_MAX_SLOTS    8u
#define MJ_SLOT_MAX_BYTES    (MJ_SLOT_MAX_SLOTS * MJ_SLOT_BYTES)
#define MJ_SLOT_FLAG_MASK    ((uintptr_t)MJ_SLOT_BYTES - 1)
#define MJ_PAGE_FLAG_MASK    ((uintptr_t)MJ_PAGE_BYTES - 1)

/*
 * How many freed blocks of one size class must be waiting before the oldest
 * may be handed out again (only when EF_PROTECT_FREE is off). A longer queue
 * keeps freed memory protected for longer, which is what catches late
 * dangling pointer uses.
 */
#define MJ_QUARANTINE_MIN    64u

/* Slot flags, stored in the low bits of a slot address. */
enum {
	MJ_SLOT_ALLOCATED = 0x01,	/* block is live                        */
	MJ_SLOT_PROTECTED = 0x02,	/* slot protection bit: alias is PROT_NONE */
	MJ_SLOT_RETIRED   = 0x04,	/* never handed out again               */
	MJ_SLOT_REUSED    = 0x08	/* has been allocated more than once    */
};

/* Page flags, stored in the low bits of a page address. */
enum {
	MJ_PAGE_CLOSED    = 0x01,	/* every slot has been carved           */
	MJ_PAGE_PROTECTED = 0x02	/* page protection bit: no live slot,
					   page is PROT_NONE and its RAM freed  */
};

#define MJ_TAG_ADDR(t, mask)   ((uintptr_t)(t) & ~(uintptr_t)(mask))
#define MJ_TAG_FLAGS(t, mask)  ((unsigned)((uintptr_t)(t) & (uintptr_t)(mask)))

/* Event types recorded in the log. */
enum { MJ_EV_ALLOC = 0, MJ_EV_FREE = 1 };

/* ------------------------------------------------------------------------
 * Configuration owned by efence.c.
 * ------------------------------------------------------------------------ */
extern int EF_PROTECT_FREE;
extern int EF_PROTECT_BELOW;
extern int EF_ALLOW_MALLOC_0;
extern int EF_FREE_WIPES;

void EF_Lock(void);
void EF_UnLock(void);
void EF_LockResetInChild(void);

/* ------------------------------------------------------------------------
 * ptrmap.c: bookkeeping memory and a small open addressing hash map.
 *
 * Allocator metadata cannot come from malloc, so it is taken straight from
 * mmap. The map is keyed by a non zero address and never deletes entries.
 * ------------------------------------------------------------------------ */
typedef struct {
	uintptr_t key;
	void     *val;
} PtrMapEntry;

typedef struct {
	PtrMapEntry *tab;
	size_t       cap;		/* always a power of two, or 0 */
	size_t       count;
} PtrMap;

void *Mj_MetaMap(size_t bytes);
void  Mj_MetaUnmap(void *p, size_t bytes);
void *Mj_ArenaAlloc(size_t bytes);	/* zeroed, never freed */

void *PtrMap_Get(const PtrMap *m, uintptr_t key);
int   PtrMap_Put(PtrMap *m, uintptr_t key, void *val);	/* 0 ok, -1 no memory */

/* ------------------------------------------------------------------------
 * slab.c: the slot allocator.
 * ------------------------------------------------------------------------ */
typedef struct {
	uintptr_t slotTag;	/* user address | slot flags                  */
	uintptr_t pageTag;	/* page key | page flags                      */
	uintptr_t aliasBase;	/* start of the block's private virtual page  */
	uintptr_t userAddress;
	size_t    userSize;
	unsigned  firstSlot;
	unsigned  nslots;
} SlabHit;

void Slab_Init(void);
int  Slab_Eligible(size_t size, size_t alignment);
void *Slab_Alloc(size_t size, void *pc);
int  Slab_Free(void *p, void *pc);		/* 1 if p was a slot block */
int  Slab_SizeOf(const void *p, size_t *size);	/* 1 if p was a slot block */
int  Slab_Lookup(uintptr_t addr, SlabHit *hit);	/* 1 if addr is inside one */

/* ------------------------------------------------------------------------
 * Inline assembly PC capture.
 *
 * lea (%%rip), %rax ; Loads the address of the current instruction into RAX
 * ------------------------------------------------------------------------ */
static inline void *
Mj_GetPC(void)
{
#if defined(__x86_64__)
	void *pc;
	__asm__ __volatile__(
		"lea (%%rip), %%rax"
		: "=a"(pc)
	);
	return pc;
#elif defined(__aarch64__)
	void *pc;
	__asm__ __volatile__("adr %0, ." : "=r"(pc));
	return pc;
#else
	return __builtin_return_address(0);
#endif
}

/* ------------------------------------------------------------------------
 * evlog.c and report.c: only present in the timestamp build.
 * ------------------------------------------------------------------------ */
#ifdef MJOLNIR_TIMESTAMP

/*
 * Read the CPU cycle counter. The lfence prevents reordering ahead of earlier loads.
 */
static inline uint64_t
Mj_Tsc(void)
{
#if defined(__x86_64__) || defined(__i386__)
	uint32_t lo, hi;
	__asm__ __volatile__("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) : : "memory");
	return ((uint64_t)hi << 32) | lo;
#elif defined(__aarch64__)
	uint64_t v;
	__asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(v) : : "memory");
	return v;
#else
#error "Mjolnir timestamp build needs a cycle counter for this CPU"
#endif
}

/*
 * Circular log buffer capacity per page.
 * Kept at least 10 times the expected filled capacity (expected ~32-64 entries,
 * capacity is 1024 entries).
 */
#define MJ_LOG_CAP 1024u

typedef struct {
	uint64_t  seq;		/* Monotonically coordinated atomic sequence clock */
	uint64_t  tsc;		/* CPU cycle counter */
	void     *pc;		/* instruction pointer (via Mj_GetPC or caller) */
	pthread_t tid;		/* thread ID */
	uint32_t  size;
	uint8_t   type;		/* MJ_EV_ALLOC or MJ_EV_FREE */
	uint8_t   slot;
	uint8_t   nslots;
	uint8_t   pad;
} EvLogEntry;

/*
 * One circular array per page for a thread.
 */
typedef struct {
	uintptr_t  key;
	uint32_t   oldest;
	uint32_t   count;
	uint64_t   total;	/* events ever recorded for this page by this thread */
	EvLogEntry e[MJ_LOG_CAP];
} PageLog;

/*
 * Level 1 container: per-thread log.
 * Maps pageKey -> PageLog* via Level 2 hash map (pageMap).
 */
typedef struct ThreadLog {
	pthread_t         tid;
	PtrMap            pageMap;	/* Level 2 hash map: pageKey -> PageLog* */
	struct ThreadLog *next;
} ThreadLog;

void EvLog_Record(uintptr_t pageKey, unsigned slot, unsigned nslots,
                  size_t size, int type, void *pc);

/*
 * Collects matching events for a page/slot across all thread logs,
 * sorted into strict causal total order using the coordinated sequence clock.
 */
size_t EvLog_Collect(uintptr_t pageKey, unsigned slot, unsigned nslots, int legacy,
                     EvLogEntry *out, size_t maxOut, int *outWrapped);

typedef struct {
	uintptr_t fault;
	uint64_t  tsc;
	void     *pc;
	int       isWrite;
} FaultInfo;

typedef struct {
	uintptr_t internalAddress;
	size_t    internalSize;
	void     *userAddress;
	size_t    userSize;
	int       mode;
} LegacyHit;

int  EF_LegacyLookup(uintptr_t addr, LegacyHit *hit);	/* lock held */
void Report_Install(void);

#else /* !MJOLNIR_TIMESTAMP */

static inline void
EvLog_Record(uintptr_t pageKey, unsigned slot, unsigned nslots,
             size_t size, int type, void *pc)
{
	(void)pageKey; (void)slot; (void)nslots; (void)size; (void)type; (void)pc;
}

#endif /* MJOLNIR_TIMESTAMP */

#endif /* MJOLNIR_H */
