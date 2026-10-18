/*
 * slab.c - the Mjolnir slot allocator.
 *
 * Original Electric Fence gives every allocation at least one whole page plus
 * a guard page. That is 8 KB for an 8 byte node. Here, requests of up to
 * MJ_SLOT_MAX_BYTES are served from 128 byte slots, 32 to a 4 KB page.
 *
 * The hard part is keeping the hardware guard. A page has one protection
 * setting, so freeing one slot cannot make just that slot fault if its
 * neighbours share the same virtual page. The fix is aliasing: physical pages
 * live in a memfd, and every block is given its OWN virtual mapping of the
 * whole physical page. Freeing the block makes only that mapping PROT_NONE.
 * Neighbours keep working through their own mappings, while a dangling
 * pointer into the freed block still faults on the exact instruction.
 *
 * Bookkeeping uses the low bits of aligned addresses as flags:
 *   - a block's address is 128 byte aligned, so its low 7 bits hold the
 *     SLOT flags (allocated, protected, retired, reused)
 *   - a physical page's address is 4 KB aligned, so its low 12 bits hold the
 *     PAGE flags (closed, protected)
 *
 * Slot protection bit: this block's alias is PROT_NONE (set on free).
 * Page protection bit: the page is closed to new blocks and has no live
 *                      block, so its home mapping is PROT_NONE and its RAM
 *                      has been handed back to the kernel.
 *
 * Every function here expects the allocator lock to be held by the caller.
 */
#define _GNU_SOURCE
#include "efence.h"
#include "mjolnir.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE  0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

/* The backing file is grown in sparse steps of this many pages (4 MB). */
#define SLAB_FILE_GROW 1024u

typedef struct Slab  Slab;
typedef struct Alias Alias;

/* One physical page of 32 slots. */
struct Slab {
	uintptr_t tag;		/* home mapping address | page flags */
	Slab     *next;		/* all slabs, for fork() fix up      */
	Alias    *aliases;	/* every alias ever made of this page */
	uint64_t  fileOff;	/* page index inside the memfd       */
	uint32_t  carved;	/* slots handed out so far           */
	uint32_t  live;		/* blocks currently allocated        */
};

/* One block: a private virtual mapping of its slab's page. */
struct Alias {
	uintptr_t tag;		/* user address | slot flags         */
	Slab     *slab;
	Alias    *nextFree;	/* quarantine queue link             */
	Alias    *nextInSlab;
	uint32_t  userSize;
	uint16_t  firstSlot;
	uint16_t  nslots;
};

typedef struct {
	Alias  *head;
	Alias  *tail;
	size_t  count;
} FreeQueue;

static int        slabEnabled      = 0;
static int        slabFd           = -1;
static uint64_t   slabNextPage     = 0;
static uint64_t   slabFileCapPages = 0;
static Slab      *curSlab          = 0;
static Slab      *allSlabs         = 0;
static PtrMap     aliasMap;
static FreeQueue  freeQ[MJ_SLOT_MAX_SLOTS + 1];

/* ------------------------------------------------------------------------
 * Small helpers over the tagged addresses.
 * ------------------------------------------------------------------------ */
static uintptr_t
pageKey(const Slab *s)
{
	return MJ_TAG_ADDR(s->tag, MJ_PAGE_FLAG_MASK);
}

static uintptr_t
slotAddress(const Alias *a)
{
	return MJ_TAG_ADDR(a->tag, MJ_SLOT_FLAG_MASK);
}

static uintptr_t
aliasBase(const Alias *a)
{
	return slotAddress(a) & ~MJ_PAGE_FLAG_MASK;
}

static int
memfdCreate(void)
{
	int fd, hi;

#ifdef SYS_memfd_create
	fd = (int)syscall(SYS_memfd_create, "mjolnir-slots", MFD_CLOEXEC);
#else
	fd = -1;
	errno = ENOSYS;
#endif
	if ( fd < 0 )
		return -1;

	/* Park the descriptor high so ordinary fd juggling does not hit it. */
	hi = fcntl(fd, F_DUPFD_CLOEXEC, 512);
	if ( hi >= 0 ) {
		close(fd);
		fd = hi;
	}
	return fd;
}

/* ------------------------------------------------------------------------
 * Setup.
 * ------------------------------------------------------------------------ */
static void
forkPrepare(void)
{
	EF_Lock();
}

static void
forkParent(void)
{
	EF_UnLock();
}

/*
 * The slots live in shared memory, so after fork() parent and child would
 * share every small block and silently corrupt each other. Give the child
 * its own copy: new memfd, copy each live page, remap every alias onto it.
 */
static void
forkChild(void)
{
	if ( slabEnabled ) {
		struct stat st;
		int         nfd = memfdCreate();
		Slab       *s;
		Alias      *a;

		if ( nfd >= 0 && fstat(slabFd, &st) == 0
		 && ftruncate(nfd, st.st_size) == 0 ) {
			for ( s = allSlabs; s; s = s->next ) {
				off_t off  = (off_t)(s->fileOff * MJ_PAGE_BYTES);
				void *home = (void *)pageKey(s);
				int   hprot = (s->tag & MJ_PAGE_PROTECTED)
				              ? PROT_NONE : (PROT_READ | PROT_WRITE);

				if ( !(s->tag & MJ_PAGE_PROTECTED) )
					(void)!pwrite(nfd, home, MJ_PAGE_BYTES, off);
				mmap(home, MJ_PAGE_BYTES, hprot,
				     MAP_SHARED | MAP_FIXED, nfd, off);
				for ( a = s->aliases; a; a = a->nextInSlab ) {
					int aprot = (a->tag & MJ_SLOT_PROTECTED)
					            ? PROT_NONE : (PROT_READ | PROT_WRITE);
					mmap((void *)aliasBase(a), MJ_PAGE_BYTES, aprot,
					     MAP_SHARED | MAP_FIXED, nfd, off);
				}
			}
			close(slabFd);
			slabFd = nfd;
		}
		else {
			if ( nfd >= 0 )
				close(nfd);
			/* Could not split from the parent: stop making new shared blocks. */
			slabEnabled = 0;
		}
	}
	EF_LockResetInChild();
}

__attribute__((constructor)) static void
slabAtForkSetup(void)
{
	pthread_atfork(forkPrepare, forkParent, forkChild);
}

void
Slab_Init(void)
{
	const char *s;

	slabEnabled = 0;

	/* Underrun protection needs a guard page before every block. */
	if ( EF_PROTECT_BELOW )
		return;
	if ( (s = getenv("EF_DISABLE_SLOTS")) != 0 && atoi(s) != 0 )
		return;
	if ( Page_Size() != MJ_PAGE_BYTES )
		return;

	slabFd = memfdCreate();
	if ( slabFd < 0 )
		return;
	slabEnabled = 1;
}

int
Slab_Eligible(size_t size, size_t alignment)
{
	return slabEnabled && size <= MJ_SLOT_MAX_BYTES
	    && alignment <= MJ_SLOT_BYTES;
}

/* ------------------------------------------------------------------------
 * Pages.
 * ------------------------------------------------------------------------ */
static Slab *
newSlab(void)
{
	uint64_t idx = slabNextPage;
	Slab    *s;
	void    *home;

	if ( idx >= slabFileCapPages ) {
		uint64_t newCap = slabFileCapPages + SLAB_FILE_GROW;
		if ( ftruncate(slabFd, (off_t)(newCap * MJ_PAGE_BYTES)) != 0 )
			return 0;
		slabFileCapPages = newCap;
	}

	s = Mj_ArenaAlloc(sizeof(*s));
	if ( !s )
		return 0;
	home = mmap(0, MJ_PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
	            slabFd, (off_t)(idx * MJ_PAGE_BYTES));
	if ( home == MAP_FAILED )
		return 0;

	slabNextPage++;
	s->tag     = (uintptr_t)home;
	s->fileOff = idx;
	s->next    = allSlabs;
	allSlabs   = s;
	return s;
}

/*
 * Page protection bit. Once a page is closed to new blocks and none of its
 * blocks are live, nothing may touch it any more: deny access to the home
 * mapping and give the RAM back. If a quarantined block is later reused the
 * page is brought back by Slab_Alloc.
 */
static void
retirePageIfIdle(Slab *s)
{
	if ( (s->tag & MJ_PAGE_CLOSED) && s->live == 0
	  && !(s->tag & MJ_PAGE_PROTECTED) ) {
		Page_DenyAccess((void *)pageKey(s), MJ_PAGE_BYTES);
		(void)!fallocate(slabFd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		                 (off_t)(s->fileOff * MJ_PAGE_BYTES), MJ_PAGE_BYTES);
		s->tag |= MJ_PAGE_PROTECTED;
	}
}

static void
closeSlab(Slab *s)
{
	s->tag |= MJ_PAGE_CLOSED;
	retirePageIfIdle(s);
}

/* ------------------------------------------------------------------------
 * Blocks.
 * ------------------------------------------------------------------------ */
static Alias *
carveAlias(unsigned n)
{
	Slab  *s = curSlab;
	Alias *a;
	void  *base;

	if ( !s || s->carved + n > MJ_SLOTS_PER_PAGE ) {
		if ( s )
			closeSlab(s);
		s = newSlab();
		if ( !s )
			return 0;
		curSlab = s;
	}

	base = mmap(0, MJ_PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
	            slabFd, (off_t)(s->fileOff * MJ_PAGE_BYTES));
	if ( base == MAP_FAILED )
		return 0;

	a = Mj_ArenaAlloc(sizeof(*a));
	if ( !a || PtrMap_Put(&aliasMap, (uintptr_t)base, a) != 0 ) {
		munmap(base, MJ_PAGE_BYTES);
		return 0;
	}

	a->slab       = s;
	a->firstSlot  = (uint16_t)s->carved;
	a->nslots     = (uint16_t)n;
	a->tag        = (uintptr_t)base + (uintptr_t)a->firstSlot * MJ_SLOT_BYTES;
	a->nextInSlab = s->aliases;
	s->aliases    = a;
	s->carved    += n;
	return a;
}

static Alias *
popQuarantined(unsigned n)
{
	FreeQueue *q = &freeQ[n];
	Alias     *a = q->head;

	q->head = a->nextFree;
	if ( !q->head )
		q->tail = 0;
	q->count--;
	a->nextFree = 0;
	return a;
}

static void
pushQuarantined(Alias *a)
{
	FreeQueue *q = &freeQ[a->nslots];

	a->nextFree = 0;
	if ( q->tail )
		q->tail->nextFree = a;
	else
		q->head = a;
	q->tail = a;
	q->count++;
}

void *
Slab_Alloc(size_t size, void *pc)
{
	unsigned n = size ? (unsigned)((size + MJ_SLOT_BYTES - 1) / MJ_SLOT_BYTES) : 1u;
	Alias   *a;
	Slab    *s;
	int      reused = 0;

	/*
	 * Reuse the OLDEST freed block of this size, and only once enough have
	 * piled up. Waiting keeps freed memory protected for as long as
	 * possible, which is what lets a late dangling access still fault.
	 */
	if ( !EF_PROTECT_FREE && freeQ[n].count > MJ_QUARANTINE_MIN ) {
		a = popQuarantined(n);
		reused = 1;
	}
	else
		a = carveAlias(n);

	if ( !a )
		EF_Exit("Mjolnir: cannot map memory for a %d byte block. If this "
		        "follows a very large number of allocations with "
		        "EF_PROTECT_FREE=1, the kernel limit vm.max_map_count has "
		        "been reached.", (int)size);

	s = a->slab;
	if ( reused ) {
		if ( s->tag & MJ_PAGE_PROTECTED ) {
			Page_AllowAccess((void *)pageKey(s), MJ_PAGE_BYTES);
			s->tag &= ~(uintptr_t)MJ_PAGE_PROTECTED;
		}
		Page_AllowAccess((void *)aliasBase(a), MJ_PAGE_BYTES);
		a->tag = (a->tag & ~(uintptr_t)MJ_SLOT_PROTECTED)
		       | MJ_SLOT_ALLOCATED | MJ_SLOT_REUSED;
	}
	else
		a->tag |= MJ_SLOT_ALLOCATED;

	a->userSize = (uint32_t)size;
	s->live++;

	EvLog_Record(pageKey(s), a->firstSlot, a->nslots, size, MJ_EV_ALLOC, pc);
	return (void *)slotAddress(a);
}

int
Slab_Free(void *p, void *pc)
{
	Alias *a;
	Slab  *s;

	if ( !slabEnabled )
		return 0;
	a = PtrMap_Get(&aliasMap, (uintptr_t)p & ~MJ_PAGE_FLAG_MASK);
	if ( !a )
		return 0;

	if ( (uintptr_t)p != slotAddress(a) )
		EF_Abort("free(%a): address not from malloc().", p);
	if ( !(a->tag & MJ_SLOT_ALLOCATED) )
		EF_Abort("free(%a): freeing free memory.", p);

	s = a->slab;

	if ( EF_FREE_WIPES )
		memset(p, 0xbd, a->userSize);

	/* Slot protection bit: from here on this block faults on any access. */
	Page_DenyAccess((void *)aliasBase(a), MJ_PAGE_BYTES);
	a->tag = (a->tag & ~(uintptr_t)MJ_SLOT_ALLOCATED) | MJ_SLOT_PROTECTED;
	s->live--;

	EvLog_Record(pageKey(s), a->firstSlot, a->nslots, a->userSize, MJ_EV_FREE, pc);

	if ( EF_PROTECT_FREE )
		a->tag |= MJ_SLOT_RETIRED;
	else
		pushQuarantined(a);

	retirePageIfIdle(s);
	return 1;
}

int
Slab_SizeOf(const void *p, size_t *size)
{
	const Alias *a;

	if ( !slabEnabled )
		return 0;
	a = PtrMap_Get(&aliasMap, (uintptr_t)p & ~MJ_PAGE_FLAG_MASK);
	if ( !a )
		return 0;
	if ( (uintptr_t)p != slotAddress(a) || !(a->tag & MJ_SLOT_ALLOCATED) )
		EF_Abort("realloc(%a): address not from malloc().", p);
	*size = a->userSize;
	return 1;
}

int
Slab_Lookup(uintptr_t addr, SlabHit *hit)
{
	const Alias *a;

	if ( !slabEnabled )
		return 0;
	a = PtrMap_Get(&aliasMap, addr & ~MJ_PAGE_FLAG_MASK);
	if ( !a )
		return 0;

	hit->slotTag     = a->tag;
	hit->pageTag     = a->slab->tag;
	hit->aliasBase   = aliasBase(a);
	hit->userAddress = slotAddress(a);
	hit->userSize    = a->userSize;
	hit->firstSlot   = a->firstSlot;
	hit->nslots      = a->nslots;
	return 1;
}
