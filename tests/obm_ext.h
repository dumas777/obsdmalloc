/*
 * The functions only the library provides (the OpenBSD extensions, C23's
 * free_sized/free_aligned_sized), and those some C libraries lack
 * (pvalloc: musl; memalign and malloc_usable_size: NetBSD; reallocarray:
 * Darwin), for the test
 * programs.  And aligned_alloc: Darwin's libSystem checks its arguments
 * itself (C11: the size a multiple of the alignment) before any malloc
 * zone sees the call, so a program calling it by name gets libSystem's
 * rules, not the library's (OBM FIX: any size).  From here on their names call through pointers, set when the
 * program starts.  Include this after every system header and every other
 * declaration of these functions.
 *
 * A program run with the library preloaded must not refer to them at link
 * time at all, so it finds them with dlsym(RTLD_DEFAULT), which sees the
 * preloaded library:
 *   - a strong reference does not link where libc lacks the function
 *     (NetBSD);
 *   - a weak one links, but a linker may resolve it to 0 in a program
 *     that is not PIE (FreeBSD), and a loader may be unable to fit the
 *     preloaded library's address into the 32-bit relocation that non-PIC
 *     code uses for it (Solaris: "R_AMD64_32 ... does not fit").
 * tests/check_ext_refs.sh checks the built programs for any reference.
 *
 * A program linked with the library itself (the static suites) is built
 * with -DOBM_EXT_LINKED and refers to them directly.
 */
#ifndef OBM_EXT_H
#define OBM_EXT_H

#include <dlfcn.h>
#include <stddef.h>

#ifdef OBM_EXT_LINKED
#ifdef __cplusplus
extern "C" {
#endif

void	*malloc_conceal(size_t);
void	*calloc_conceal(size_t, size_t);
void	 freezero(void *, size_t);
void	*recallocarray(void *, size_t, size_t, size_t);
void	*reallocarray(void *, size_t, size_t);
void	*aligned_alloc(size_t, size_t);
void	*pvalloc(size_t);
void	 free_sized(void *, size_t);
void	 free_aligned_sized(void *, size_t, size_t);

/*
 * malloc_usable_size and memalign are declared differently by different
 * C libraries (FreeBSD and NetBSD: const void *), or by none.  So reach
 * them through a private name bound to the real symbol: no system
 * prototype can clash.
 */
#define EXT_STR_(x)	#x
#define EXT_STR(x)	EXT_STR_(x)
#define EXT_SYM(f)	EXT_STR(__USER_LABEL_PREFIX__) #f
size_t	 ext_sym_malloc_usable_size(const void *)
	    __asm__(EXT_SYM(malloc_usable_size));
void	*ext_sym_memalign(size_t, size_t) __asm__(EXT_SYM(memalign));

#ifdef __cplusplus
}
#endif

#define EXT_FIND(f, sym)	((void *)(sym))
#else
#define EXT_FIND(f, sym)	dlsym(RTLD_DEFAULT, #f)
#endif /* OBM_EXT_LINKED */

static void	*(*ext_malloc_conceal)(size_t);
static void	*(*ext_calloc_conceal)(size_t, size_t);
static void	 (*ext_freezero)(void *, size_t);
static void	*(*ext_recallocarray)(void *, size_t, size_t, size_t);
static void	*(*ext_reallocarray)(void *, size_t, size_t);
static void	*(*ext_aligned_alloc)(size_t, size_t);
static void	*(*ext_pvalloc)(size_t);
static void	 (*ext_free_sized)(void *, size_t);
static void	 (*ext_free_aligned_sized)(void *, size_t, size_t);
static size_t	 (*ext_malloc_usable_size)(const void *);
static void	*(*ext_memalign)(size_t, size_t);

#define EXT_RESOLVE(f)	\
	(ext_##f = (__typeof__(ext_##f))EXT_FIND(f, f))
#define EXT_RESOLVE_SYM(f)	\
	(ext_##f = (__typeof__(ext_##f))EXT_FIND(f, ext_sym_##f))

__attribute__((__constructor__))
static void
ext_resolve(void)
{
	EXT_RESOLVE(malloc_conceal);
	EXT_RESOLVE(calloc_conceal);
	EXT_RESOLVE(freezero);
	EXT_RESOLVE(recallocarray);
	EXT_RESOLVE(reallocarray);
	EXT_RESOLVE(aligned_alloc);
	EXT_RESOLVE(pvalloc);
	EXT_RESOLVE(free_sized);
	EXT_RESOLVE(free_aligned_sized);
	EXT_RESOLVE_SYM(malloc_usable_size);
	EXT_RESOLVE_SYM(memalign);
}

#define malloc_conceal		(*ext_malloc_conceal)
#define calloc_conceal		(*ext_calloc_conceal)
#define freezero		(*ext_freezero)
#define recallocarray		(*ext_recallocarray)
#define reallocarray		(*ext_reallocarray)
#define aligned_alloc		(*ext_aligned_alloc)
#define pvalloc			(*ext_pvalloc)
#define free_sized		(*ext_free_sized)
#define free_aligned_sized	(*ext_free_aligned_sized)
#define malloc_usable_size	(*ext_malloc_usable_size)
#define memalign		(*ext_memalign)

#endif /* OBM_EXT_H */
