#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdint.h>

/*
 * These defaults are deliberately modest. With EF_PROTECT_FREE=1, every
 * freed page is retired forever and never reused, so a long, heavy run
 * can exhaust the kernel's vm.max_map_count mapping limit well before the
 * race itself is the interesting thing being measured, causing EF's own
 * internal mprotect() calls to fail with ENOMEM ("Internal error in
 * allocator") rather than the deliberate UAF being caught. These values
 * keep total allocations across a full run comfortably under that ceiling
 * (NUM_THREADS * ITERS_PER_THREAD * INNER_ITERS allocations, worst case)
 * while still hitting the race reliably across N=20 runs. See
 * run_benchmark.sh for how N=20 is driven, and the README for the
 * vm.max_map_count note.
 */
#define ARR_SIZE          16
#define NUM_THREADS       16
#define ITERS_PER_THREAD  1500
#define INNER_ITERS       2

typedef struct { long value; } Node;

static _Atomic(Node *) test_arr[ARR_SIZE];

/* xorshift64: thread-local RNG, since rand() is not thread-safe. */
static uint64_t
xorshift(uint64_t *state)
{
	uint64_t x = *state;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*state = x;
	return x;
}

void *
worker(void *arg)
{
	uint64_t rng_state = (uint64_t)(intptr_t)arg ^ 0x9E3779B97F4A7C15ULL;
	if ( rng_state == 0 )
		rng_state = 1;

	for ( int iter = 0; iter < ITERS_PER_THREAD; iter++ ) {

		uint64_t r1 = xorshift(&rng_state);
		int s = r1 % ARR_SIZE;

		for ( int i = 0; i < INNER_ITERS; i++ ) {
			int idx = (s + i) % ARR_SIZE;
			Node *cur = atomic_load(&test_arr[idx]);

			if ( cur == NULL ) {
				Node *n = malloc(sizeof(Node));
				n->value = idx;
				Node *expected = NULL;
				if ( !atomic_compare_exchange_strong(&test_arr[idx], &expected, n) ) {
					free(n);
				}
			} else {
				Node *expected = cur;
				if ( atomic_compare_exchange_strong(&test_arr[idx], &expected, NULL) ) {
					free(cur);
				}
			}
		}

		uint64_t r2 = xorshift(&rng_state);
		int s2 = r2 % ARR_SIZE;

		for ( int i = 0; i < INNER_ITERS; i++ ) {
			int idx = (s2 + i) % ARR_SIZE;
			/*
			 * This load-then-dereference, with no protection of
			 * any kind, is the deliberate race window. Every
			 * other line in this harness exists only to make
			 * sure this is the one and only source of UAF, so
			 * tool reports can be trusted as measuring exactly
			 * this bug and nothing else.
			 */
			Node *p = atomic_load(&test_arr[idx]);
			if ( p != NULL ) {
				volatile long v = p->value;
				(void)v;
			}
		}
	}
	return NULL;
}

int
main(void)
{
	pthread_t threads[NUM_THREADS];

	for ( int i = 0; i < ARR_SIZE; i++ )
		atomic_store(&test_arr[i], NULL);

	for ( int t = 0; t < NUM_THREADS; t++ )
		pthread_create(&threads[t], NULL, worker, (void *)(intptr_t)t);

	for ( int t = 0; t < NUM_THREADS; t++ )
		pthread_join(threads[t], NULL);

	printf("Run completed without triggering a UAF this time\n");
	return 0;
}
