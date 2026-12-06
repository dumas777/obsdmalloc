/*
 * Control for check_pagesize.sh: a stand-in malloc that, like obsdmalloc
 * built for the wrong page size, aborts in its constructor or at the
 * first allocation, whichever comes first.  Its exit status is what
 * abort() gives at that moment on this system.
 *
 * Usually 128 + SIGABRT.  On GNU/Hurd (glibc 2.43) the first allocation
 * comes before the C library can deliver signals; glibc's abort() then
 * ends with _exit(127) (2026-12-05).  The program still stops, which is
 * what the check is about.
 */
#include <stddef.h>
#include <stdlib.h>
#include <unistd.h>

static void
die(void)
{
	static const char m[] = "early_abort: stopped the program\n";

	(void)write(STDERR_FILENO, m, sizeof(m) - 1);
	abort();
}

__attribute__((constructor)) static void
early_abort_init(void)
{
	die();
}

void *
malloc(size_t n)
{
	(void)n;
	die();
	return NULL;
}

void *
calloc(size_t n, size_t sz)
{
	(void)n;
	(void)sz;
	die();
	return NULL;
}

void *
realloc(void *p, size_t n)
{
	(void)p;
	(void)n;
	die();
	return NULL;
}

int
posix_memalign(void **p, size_t al, size_t n)
{
	(void)p;
	(void)al;
	(void)n;
	die();
	return 0;
}

void *
aligned_alloc(size_t al, size_t n)
{
	(void)al;
	(void)n;
	die();
	return NULL;
}

void
free(void *p)
{
	(void)p;
}
