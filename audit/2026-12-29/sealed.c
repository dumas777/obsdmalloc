/*
 * Finding 1: are the library's own segments sealed?
 * Exit 0: sealed, or this kernel has no mseal(2).  Exit 1: the kernel can
 * seal, but the library did not.  Changes only this process.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef NR_MSEAL
#define NR_MSEAL 462		/* not on alpha or mips */
#endif

int
main(void)
{
	unsigned long a[32], b[32];
	char line[512], prot[32][8];
	int i, n = 0, writable = 0;
	void *p;
	FILE *f;

	p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED || syscall(NR_MSEAL, p, 4096, 0) != 0) {
		printf("skipped: this kernel does not seal (%s)\n",
		    strerror(errno));
		return 0;
	}
	free(malloc(1));
	if ((f = fopen("/proc/self/maps", "r")) == NULL)
		return 2;
	while (n < 32 && fgets(line, sizeof(line), f) != NULL)
		if (strstr(line, "libobsdmalloc") != NULL &&
		    sscanf(line, "%lx-%lx %7s", &a[n], &b[n], prot[n]) == 3)
			n++;
	if (n == 0) {
		printf("the library is not loaded\n");
		return 2;
	}
	for (i = 0; i < n; i++) {
		int x = strchr(prot[i], 'x') != NULL ? PROT_EXEC : 0;
		int r = mprotect((void *)a[i], b[i] - a[i],
		    PROT_READ | PROT_WRITE | x);

		printf("%s -> writable: %s\n", prot[i],
		    r == 0 ? "ALLOWED" : strerror(errno));
		writable += r == 0;
	}
	return writable != 0;
}
