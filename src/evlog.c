/*
 * evlog.c - 2-level per-thread event log, timestamp build only.
 *
 * Architecture:
 *   - Level 1 Hash Map (threadMap): maps thread ID to that thread's ThreadLog.
 *   - Level 2 Hash Map (ThreadLog.pageMap): maps pageKey to that thread's PageLog.
 *   - Sizing: MJ_LOG_CAP is 1024 entries per PageLog (>10x expected fill of 32-64 slots).
 *   - Inter-thread coordination: An atomic global sequence counter provides a
 *     sequentially-consistent logical clock combined with Mj_Tsc cycle timestamps,
 *     guaranteeing strict total causal ordering across CPU cores and eliminating
 *     the risk of non-logical rdtsc skew between threads.
 *
 * The caller must hold the allocator lock.
 */
#ifdef MJOLNIR_TIMESTAMP

#include "mjolnir.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Level 1 map: (uintptr_t)tid -> ThreadLog* */
static PtrMap    threadMap;
static ThreadLog *allThreadLogs = 0;

/* Global coordinated logical sequence counter */
static _Atomic(uint64_t) globalSequence = 1;

static int
compareEvents(const void *a, const void *b)
{
	const EvLogEntry *ea = (const EvLogEntry *)a;
	const EvLogEntry *eb = (const EvLogEntry *)b;

	if ( ea->seq < eb->seq )
		return -1;
	if ( ea->seq > eb->seq )
		return 1;
	return 0;
}

static ThreadLog *
getOrCreateThreadLog(pthread_t tid)
{
	uintptr_t  key = (uintptr_t)tid;
	ThreadLog *tl  = PtrMap_Get(&threadMap, key);

	if ( !tl ) {
		tl = Mj_ArenaAlloc(sizeof(*tl));
		if ( !tl || PtrMap_Put(&threadMap, key, tl) != 0 )
			return 0;
		tl->tid  = tid;
		tl->next = allThreadLogs;
		allThreadLogs = tl;
	}
	return tl;
}

void
EvLog_Record(uintptr_t pageKey, unsigned slot, unsigned nslots,
             size_t size, int type, void *pc)
{
	pthread_t   tid = pthread_self();
	ThreadLog  *tl  = getOrCreateThreadLog(tid);
	PageLog    *pl;
	EvLogEntry *e;
	uint64_t    seq;
	uint64_t    now;

	if ( !tl )
		return;

	pl = PtrMap_Get(&tl->pageMap, pageKey);
	if ( !pl ) {
		pl = Mj_ArenaAlloc(sizeof(*pl));
		if ( !pl || PtrMap_Put(&tl->pageMap, pageKey, pl) != 0 )
			return;
		pl->key = pageKey;
	}

	/* Atomically coordinate event order across all threads before reading TSC */
	seq = atomic_fetch_add_explicit(&globalSequence, 1, memory_order_seq_cst);
	now = Mj_Tsc();

	if ( pl->count < MJ_LOG_CAP ) {
		e = &pl->e[(pl->oldest + pl->count) % MJ_LOG_CAP];
		pl->count++;
	}
	else {
		/* Overwrite oldest and advance */
		e = &pl->e[pl->oldest];
		pl->oldest = (pl->oldest + 1) % MJ_LOG_CAP;
	}
	pl->total++;

	e->seq    = seq;
	e->tsc    = now;
	e->pc     = pc ? pc : Mj_GetPC();
	e->tid    = tid;
	e->size   = (uint32_t)size;
	e->type   = (uint8_t)type;
	e->slot   = (uint8_t)slot;
	e->nslots = (uint8_t)nslots;
	e->pad    = 0;
}

/*
 * Traverses all ThreadLog instances in the 2-level hashmap, collects
 * events for pageKey matching slot/legacy criteria, and sorts them
 * into strict causal order by coordinated sequence.
 */
size_t
EvLog_Collect(uintptr_t pageKey, unsigned slot, unsigned nslots, int legacy,
              EvLogEntry *out, size_t maxOut, int *outWrapped)
{
	ThreadLog *tl;
	size_t     totalCollected = 0;
	int        wrapped = 0;

	for ( tl = allThreadLogs; tl != 0; tl = tl->next ) {
		const PageLog *pl = PtrMap_Get(&tl->pageMap, pageKey);
		uint32_t       i;

		if ( !pl || pl->count == 0 )
			continue;

		if ( pl->total > pl->count )
			wrapped = 1;

		for ( i = 0; i < pl->count; i++ ) {
			const EvLogEntry *src = &pl->e[(pl->oldest + i) % MJ_LOG_CAP];

			if ( !legacy && (src->slot != slot || src->nslots != nslots) )
				continue;

			if ( totalCollected < maxOut ) {
				out[totalCollected++] = *src;
			}
		}
	}

	if ( outWrapped )
		*outWrapped = wrapped;

	if ( totalCollected > 1 ) {
		qsort(out, totalCollected, sizeof(EvLogEntry), compareEvents);
	}

	return totalCollected;
}

#endif /* MJOLNIR_TIMESTAMP */
