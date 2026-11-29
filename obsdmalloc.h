/*
 * obsdmalloc: OpenBSD's malloc(3) as a drop-in replacement for the system
 * allocator (LD_PRELOAD=libobsdmalloc.so, or link the library in).
 *
 * The standard functions need no header: malloc, calloc, realloc, free,
 * reallocarray, posix_memalign, aligned_alloc, memalign, valloc, pvalloc,
 * malloc_usable_size, and C23's free_sized and free_aligned_sized are
 * declared where your C library declares them (<stdlib.h>, <malloc.h>).
 * This header declares the OpenBSD extensions, which behave as their
 * OpenBSD manual pages describe.
 *
 * Options are the letters of OpenBSD's malloc(3), read in this order from
 * the first line of /etc/obsdmalloc.conf, the OBSDMALLOC_OPTIONS
 * environment variable (ignored in set-user-ID and set-group-ID programs)
 * and the malloc_options global below.  Every detected error is fatal: the
 * library writes a diagnostic to standard error and calls abort(3).
 */
#ifndef OBSDMALLOC_H
#define OBSDMALLOC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Memory kept out of core dumps, and cleared when it is freed. */
void	*malloc_conceal(size_t);
void	*calloc_conceal(size_t, size_t);

/* free() that first clears the size bytes of the object. */
void	 freezero(void *, size_t);

/* reallocarray() that clears memory it gives back or hands out. */
void	*recallocarray(void *, size_t, size_t, size_t);

/*
 * Compile-time options: define this in your program, for example
 *	const char *const malloc_options = "CFGJ";
 */
extern const char *const malloc_options;

#ifdef __cplusplus
}
#endif

#endif /* OBSDMALLOC_H */
