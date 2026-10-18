/*
 * ptrmap.c - bookkeeping memory and a small hash map for Mjolnir.
 *
 * The allocator cannot call malloc for its own metadata, so everything here
 * comes straight from mmap. Metadata is deliberately left readable and
 * writable: only the user's memory is protected, and every access to these
 * structures happens with the allocator lock held.
 */
#include <sys/mman.h>
#include <stdint.h>
#include "mjolnir.h"

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define ARENA_CHUNK   (1024u * 1024u)
#define MAP_INITIAL   1024u

static char  *arenaCur  = 0;
static size_t arenaLeft = 0;

void *
Mj_MetaMap(size_t bytes)
{
	void *p = mmap(0, bytes, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? 0 : p;
}

void
Mj_MetaUnmap(void *p, size_t bytes)
{
	munmap(p, bytes);
}

/*
 * Bump allocator over mmap'd chunks. Memory is zero filled and never
 * returned, which suits records that must outlive the program's bugs.
 */
void *
Mj_ArenaAlloc(size_t bytes)
{
	void *r;

	bytes = (bytes + 15u) & ~(size_t)15u;
	if ( bytes > arenaLeft ) {
		size_t chunk = ARENA_CHUNK;
		char  *c;

		if ( bytes > chunk )
			chunk = (bytes + MJ_PAGE_BYTES - 1) & ~(size_t)(MJ_PAGE_BYTES - 1);
		c = Mj_MetaMap(chunk);
		if ( !c )
			return 0;
		arenaCur  = c;
		arenaLeft = chunk;
	}
	r = arenaCur;
	arenaCur  += bytes;
	arenaLeft -= bytes;
	return r;
}

/* splitmix64 finalizer: spreads page aligned keys evenly across the table. */
static size_t
hashKey(uintptr_t key)
{
	uint64_t x = (uint64_t)key;

	x ^= x >> 30;
	x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 27;
	x *= 0x94d049bb133111ebULL;
	x ^= x >> 31;
	return (size_t)x;
}

void *
PtrMap_Get(const PtrMap *m, uintptr_t key)
{
	size_t i;

	if ( m->cap == 0 || key == 0 )
		return 0;
	i = hashKey(key) & (m->cap - 1);
	while ( m->tab[i].key != 0 ) {
		if ( m->tab[i].key == key )
			return m->tab[i].val;
		i = (i + 1) & (m->cap - 1);
	}
	return 0;
}

static void
insertNoGrow(PtrMapEntry *tab, size_t cap, uintptr_t key, void *val, int *isNew)
{
	size_t i = hashKey(key) & (cap - 1);

	while ( tab[i].key != 0 && tab[i].key != key )
		i = (i + 1) & (cap - 1);
	*isNew = (tab[i].key == 0);
	tab[i].key = key;
	tab[i].val = val;
}

static int
grow(PtrMap *m)
{
	size_t       newCap = m->cap ? m->cap * 2 : MAP_INITIAL;
	PtrMapEntry *newTab = Mj_MetaMap(newCap * sizeof(PtrMapEntry));
	size_t       i;
	int          isNew;

	if ( !newTab )
		return -1;
	for ( i = 0; i < m->cap; i++ )
		if ( m->tab[i].key != 0 )
			insertNoGrow(newTab, newCap, m->tab[i].key, m->tab[i].val, &isNew);
	if ( m->tab )
		Mj_MetaUnmap(m->tab, m->cap * sizeof(PtrMapEntry));
	m->tab = newTab;
	m->cap = newCap;
	return 0;
}

int
PtrMap_Put(PtrMap *m, uintptr_t key, void *val)
{
	int isNew;

	/* Keep the load factor at or below one half. */
	if ( (m->count + 1) * 2 > m->cap && grow(m) != 0 )
		return -1;
	insertNoGrow(m->tab, m->cap, key, val, &isNew);
	if ( isNew )
		m->count++;
	return 0;
}
