/*
 * evlog.c - per page event log, timestamp build only.
 *
 * Events are grouped by the page they happened on. A hash map turns a page
 * key into that page's PageLog, and each PageLog is a circular array of
 * MJ_LOG_CAP entries. `oldest` always points at the oldest surviving entry.
 * When the array is full the next event overwrites that entry and `oldest`
 * moves on, so old history is pruned automatically and each page costs a
 * fixed amount of memory no matter how long the program runs.
 *
 * 64 entries per page: a page holds at most 32 slots, so even if every slot
 * is allocated and freed once, the whole life of the page still fits, and a
 * hot page keeps its last 32 alloc and free pairs. Entries are 32 bytes, so
 * one PageLog is about 2 KB.
 *
 * Entries are stamped with the CPU cycle counter. Order inside a page is the
 * order of insertion, which is exact because the caller holds the allocator
 * lock. The counter is for cross thread timing in the report.
 *
 * The caller must hold the allocator lock.
 */
#ifdef MJOLNIR_TIMESTAMP

#include "mjolnir.h"
#include <string.h>

static PtrMap logMap;

const PageLog *
EvLog_Find(uintptr_t pageKey)
{
	return PtrMap_Get(&logMap, pageKey);
}

void
EvLog_Record(uintptr_t pageKey, unsigned slot, unsigned nslots,
             size_t size, int type, void *pc)
{
	PageLog    *pl = PtrMap_Get(&logMap, pageKey);
	EvLogEntry *e;
	uint64_t    now = Mj_Tsc();

	if ( !pl ) {
		pl = Mj_ArenaAlloc(sizeof(*pl));
		if ( !pl || PtrMap_Put(&logMap, pageKey, pl) != 0 )
			return;		/* logging is best effort, never fatal */
		pl->key = pageKey;
	}

	if ( pl->count < MJ_LOG_CAP ) {
		e = &pl->e[(pl->oldest + pl->count) % MJ_LOG_CAP];
		pl->count++;
	}
	else {
		/* Full: overwrite the oldest entry and advance the pointer. */
		e = &pl->e[pl->oldest];
		pl->oldest = (pl->oldest + 1) % MJ_LOG_CAP;
	}
	pl->total++;

	e->tsc    = now;
	e->pc     = pc;
	e->tid    = pthread_self();
	e->size   = (uint32_t)size;
	e->type   = (uint8_t)type;
	e->slot   = (uint8_t)slot;
	e->nslots = (uint8_t)nslots;
	e->pad    = 0;
}

#endif /* MJOLNIR_TIMESTAMP */
