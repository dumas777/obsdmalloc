/*
 * For test builds of the library with -DOBM_PREFIX, which then exports
 * obm_malloc(), obm_free() and so on instead of the standard names.  That
 * leaves the C library's (or a sanitizer's) malloc in place, so the
 * allocator's logic can run under ASan, TSan or libFuzzer.  Include this
 * after every system header: from here on the standard names are mapped.
 */
#ifndef OBM_PREFIX_H
#define OBM_PREFIX_H

#include <stddef.h>

#define malloc			obm_malloc
#define calloc			obm_calloc
#define realloc			obm_realloc
#define free			obm_free
#define reallocarray		obm_reallocarray
#define recallocarray		obm_recallocarray
#define freezero		obm_freezero
#define malloc_conceal		obm_malloc_conceal
#define calloc_conceal		obm_calloc_conceal
#define posix_memalign		obm_posix_memalign
#define aligned_alloc		obm_aligned_alloc
#define memalign		obm_memalign
#define valloc			obm_valloc
#define pvalloc			obm_pvalloc
#define malloc_usable_size	obm_malloc_usable_size
#define free_sized		obm_free_sized
#define free_aligned_sized	obm_free_aligned_sized
#define malloc_options		obm_malloc_options

void	*malloc(size_t);
void	*calloc(size_t, size_t);
void	*realloc(void *, size_t);
void	 free(void *);
void	*reallocarray(void *, size_t, size_t);
int	 posix_memalign(void **, size_t, size_t);
void	*aligned_alloc(size_t, size_t);
void	*memalign(size_t, size_t);
void	*valloc(size_t);
void	*pvalloc(size_t);
size_t	 malloc_usable_size(void *);
void	 free_sized(void *, size_t);
void	 free_aligned_sized(void *, size_t, size_t);

#include "../obsdmalloc.h"

#endif /* OBM_PREFIX_H */
