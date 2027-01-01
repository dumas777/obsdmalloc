/*
 * Can a fully static program bring a malloc of its own?  Not on NetBSD: its
 * fork() calls into its own malloc, so the linker takes that from libc.a as
 * well, and every function is there twice.  No obsdmalloc here:
 * tests/why_no_static.sh builds this to learn why tests/obmtest_fullstatic
 * could not be built.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static _Alignas(16) char pool[1 << 20];
static size_t used;

void *
malloc(size_t n)
{
	void *p = pool + used;

	n = (n + 31) & ~(size_t)15;
	if (n > sizeof(pool) - used)
		return NULL;
	*(size_t *)p = n - 16;
	used += n;
	return (char *)p + 16;
}

void
free(void *p)
{
	(void)p;
}

void *
calloc(size_t n, size_t size)
{
	return malloc(n * size);	/* the pool is zero and never used twice */
}

void *
realloc(void *p, size_t n)
{
	void *q = malloc(n);
	size_t old = p == NULL ? 0 : ((size_t *)p)[-2];

	if (p != NULL && q != NULL)
		memcpy(q, p, old < n ? old : n);
	return q;
}

int
main(void)
{
	char *p = strdup("static");
	int st = 1;
	pid_t pid = fork();

	if (pid == 0)
		_exit(p == NULL);
	if (pid == -1 || waitpid(pid, &st, 0) != pid || st != 0)
		return 1;
	printf("%s\n", p);
	return 0;
}
