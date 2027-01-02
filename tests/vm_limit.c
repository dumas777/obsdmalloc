/*
 * Does "ulimit -v" hold here?  Asks for more address space than the limit that
 * mutate.py and fuzz_long.sh want to set (1000000 KiB), and writes nothing to
 * it, so it needs no memory.  0: refused, 1: it got it.  Run without the
 * limit too: a refusal says something only if this was not refused then.
 * No obsdmalloc.
 */
#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define __EXTENSIONS__
#include <sys/types.h>
#include <sys/mman.h>
#include <stddef.h>

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

int
main(void)
{
	return mmap(NULL, (size_t)1 << 30, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED;
}
