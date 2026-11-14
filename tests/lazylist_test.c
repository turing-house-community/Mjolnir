/*
 * lazylist_test.c - Concurrent Lazy Linked List Benchmark & Test Harness
 *
 * Implementation of an integer set based on the algorithm by Heller et al.:
 *   "A Lazy Concurrent List-Based Set Algorithm"
 *   S. Heller, M. Herlihy, V. Luchangco, M. Moir, W.N. Scherer III, N. Shavit
 *   OPODIS 2005.
 *
 * Adapted from Synchrobench (Vincent Gramoli) and Ajay Singh's pop_setbench.
 *
 * Operations implemented:
 *   - addNode(int k)       (insert)
 *   - deleteNode(int k)    (delete, physically frees unlinked node)
 *   - referenceNode(int k) (find, lock-free traversal)
 *
 * The deliberate concurrent bug:
 *   deleteNode unlinks the node and calls free(curr) directly without safe
 *   memory reclamation (SMR such as Hazard Pointers, Epoch-Based Reclamation,
 *   or RCU). A concurrent referenceNode traversing the list can read a node
 *   after it has been freed, producing a real-world concurrent Use-After-Free.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>

#define DEFAULT_NUM_THREADS 16
#define DEFAULT_OPS_PER_THREAD 10000
#define KEY_RANGE 1000

typedef struct Node {
	int key;
	struct Node *next;
	pthread_mutex_t lock;
} Node;

static Node *head = NULL;
static Node *tail = NULL;

static inline int
is_marked_ref(uintptr_t p)
{
	return (int)(p & (uintptr_t)1);
}

static inline uintptr_t
unset_mark(uintptr_t p)
{
	return p & ~((uintptr_t)1);
}

static inline uintptr_t
set_mark(uintptr_t p)
{
	return p | (uintptr_t)1;
}

static inline Node *
get_unmarked_ref(Node *n)
{
	return (Node *)unset_mark((uintptr_t)n);
}

static inline Node *
get_marked_ref(Node *n)
{
	return (Node *)set_mark((uintptr_t)n);
}

static inline int
validate(Node *pred, Node *curr)
{
	return (!is_marked_ref((uintptr_t)pred->next) &&
	        !is_marked_ref((uintptr_t)curr->next) &&
	        (get_unmarked_ref(pred->next) == curr));
}

int
referenceNode(int k)
{
	Node *curr = head;
	while (curr->key < k) {
		curr = get_unmarked_ref(curr->next);
	}
	return (curr->key == k && !is_marked_ref((uintptr_t)curr->next));
}

int
addNode(int k)
{
	while (1) {
		Node *pred = head;
		Node *curr = get_unmarked_ref(pred->next);
		while (curr->key < k) {
			pred = curr;
			curr = get_unmarked_ref(curr->next);
		}
		pthread_mutex_lock(&pred->lock);
		pthread_mutex_lock(&curr->lock);
		int validated = validate(pred, curr);
		int notKey = (curr->key != k);
		int result = (validated && notKey);
		if (result) {
			Node *newnode = (Node *)malloc(sizeof(Node));
			if (!newnode) {
				pthread_mutex_unlock(&curr->lock);
				pthread_mutex_unlock(&pred->lock);
				return 0;
			}
			newnode->key = k;
			newnode->next = curr;
			pthread_mutex_init(&newnode->lock, NULL);
			pred->next = newnode;
		}
		pthread_mutex_unlock(&curr->lock);
		pthread_mutex_unlock(&pred->lock);
		if (validated)
			return result;
	}
}

int
deleteNode(int k)
{
	while (1) {
		Node *pred = head;
		Node *curr = get_unmarked_ref(pred->next);
		while (curr->key < k) {
			pred = curr;
			curr = get_unmarked_ref(curr->next);
		}
		pthread_mutex_lock(&pred->lock);
		pthread_mutex_lock(&curr->lock);
		int validated = validate(pred, curr);
		int isKey = (k == curr->key);
		int result = (validated && isKey);
		if (result) {
			curr->next = get_marked_ref(curr->next);
			pred->next = get_unmarked_ref(curr->next);
			pthread_mutex_unlock(&curr->lock);
			pthread_mutex_unlock(&pred->lock);
			/*
			 * Concurrent race window: freeing curr while concurrent
			 * referenceNode searches traverse without locks.
			 */
			free(curr);
			return 1;
		}
		pthread_mutex_unlock(&curr->lock);
		pthread_mutex_unlock(&pred->lock);
		if (validated)
			return result;
	}
}

void
init_list(void)
{
	head = (Node *)malloc(sizeof(Node));
	tail = (Node *)malloc(sizeof(Node));
	head->key = INT_MIN;
	tail->key = INT_MAX;
	head->next = tail;
	tail->next = NULL;
	pthread_mutex_init(&head->lock, NULL);
	pthread_mutex_init(&tail->lock, NULL);

	/* Pre-populate with initial elements */
	for (int i = 1; i <= 100; i++) {
		addNode(i * 10);
	}
}

typedef struct {
	int thread_id;
	int ops;
	uint64_t rng;
} ThreadArg;

static inline uint64_t
xorshift64(uint64_t *state)
{
	uint64_t x = *state;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*state = x;
	return x;
}

void *
worker_thread(void *arg)
{
	ThreadArg *targ = (ThreadArg *)arg;
	uint64_t rng = targ->rng;
	int ops = targ->ops;

	for (int i = 0; i < ops; i++) {
		uint64_t r = xorshift64(&rng);
		int op = r % 100;
		int key = (r >> 8) % KEY_RANGE + 1;

		if (op < 60) {
			/* 60% lookups */
			referenceNode(key);
		} else if (op < 80) {
			/* 20% inserts */
			addNode(key);
		} else {
			/* 20% deletes */
			deleteNode(key);
		}
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	int num_threads = DEFAULT_NUM_THREADS;
	int ops_per_thread = DEFAULT_OPS_PER_THREAD;

	if (argc > 1) {
		num_threads = atoi(argv[1]);
		if (num_threads <= 0)
			num_threads = DEFAULT_NUM_THREADS;
	}
	if (argc > 2) {
		ops_per_thread = atoi(argv[2]);
		if (ops_per_thread <= 0)
			ops_per_thread = DEFAULT_OPS_PER_THREAD;
	}

	init_list();

	pthread_t *threads = (pthread_t *)malloc(sizeof(pthread_t) * num_threads);
	ThreadArg *args = (ThreadArg *)malloc(sizeof(ThreadArg) * num_threads);

	for (int i = 0; i < num_threads; i++) {
		args[i].thread_id = i;
		args[i].ops = ops_per_thread;
		args[i].rng = (uint64_t)(i + 1) * 0x9e3779b97f4a7c15ULL;
		pthread_create(&threads[i], NULL, worker_thread, &args[i]);
	}

	for (int i = 0; i < num_threads; i++) {
		pthread_join(threads[i], NULL);
	}

	free(threads);
	free(args);
	printf("Lazy list test completed successfully without UAF crash.\n");
	return 0;
}
