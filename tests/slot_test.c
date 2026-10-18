/* slot_test.c - checks for the 128 byte slot allocator. Run under LD_PRELOAD. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/wait.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void *worker(void *arg)
{
	void *p[64];
	int i, j;
	(void)arg;
	for (j = 0; j < 40; j++) {
		for (i = 0; i < 64; i++) { p[i] = malloc(8 + i * 8); memset(p[i], i, 8 + i * 8); }
		for (i = 0; i < 64; i++) { CHECK(((unsigned char *)p[i])[0] == i); free(p[i]); }
	}
	return 0;
}

int main(void)
{
	enum { N = 200 };
	unsigned char *a[N];
	int i, j;
	pthread_t t[4];
	char *r;
	pid_t pid;
	int st;

	for (i = 0; i < N; i++) {
		a[i] = malloc(100);
		CHECK(((uintptr_t)a[i] & 127) == 0);	/* slot aligned */
		memset(a[i], i, 100);
		for (j = 0; j < i; j++) CHECK(a[i] != a[j]);
	}
	for (i = 0; i < N; i++) { CHECK(a[i][0] == (unsigned char)i && a[i][99] == (unsigned char)i); }
	for (i = 0; i < N; i += 2) free(a[i]);
	for (i = 1; i < N; i += 2) { CHECK(a[i][50] == (unsigned char)i); free(a[i]); }

	r = calloc(10, 50);  for (i = 0; i < 500; i++) CHECK(r[i] == 0);
	memset(r, 7, 500);
	r = realloc(r, 3000);			/* slab to guard page layout */
	for (i = 0; i < 500; i++) CHECK(r[i] == 7);
	for (i = 500; i < 3000; i++) CHECK(r[i] == 0);
	r = realloc(r, 20);			/* and back */
	for (i = 0; i < 20; i++) CHECK(r[i] == 7);
	free(r);
	free(malloc(1024)); free(malloc(1025)); free(NULL);

	for (i = 0; i < 4; i++) pthread_create(&t[i], 0, worker, 0);
	for (i = 0; i < 4; i++) pthread_join(t[i], 0);

	pid = fork();				/* child must not share slot memory */
	if (pid == 0) { char *c = malloc(64); strcpy(c, "child"); free(c); _exit(0); }
	r = malloc(64); strcpy(r, "parent"); waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0); CHECK(strcmp(r, "parent") == 0);
	free(r);

	printf(fails ? "slot_test FAILED\n" : "slot_test passed\n");
	return fails != 0;
}
