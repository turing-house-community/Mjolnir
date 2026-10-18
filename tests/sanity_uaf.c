/*
 * A small, deterministic, single-threaded use-after-free, used only to
 * confirm the structured report layer and bug classifier are wired up
 * and reporting correctly end to end, before trusting the layer to grade
 * the actual concurrent harness. This should always be classified as
 * Type 1 (clean UAF): there is no second allocation after the free that
 * could cause the address to look like a Type 2 ABA reuse.
 */
#include <stdio.h>
#include <stdlib.h>

int
main(void)
{
	int *p = malloc(sizeof(int));
	*p = 42;
	free(p);
	printf("about to touch freed memory...\n");
	fflush(stdout);
	int v = *p;   /* deliberate use after free */
	printf("read %d after free (should not print if caught)\n", v);
	return 0;
}
