/*
 * The functions only the library provides (the OpenBSD extensions, C23's
 * free_sized/free_aligned_sized), and those some C libraries lack (pvalloc:
 * musl; memalign and malloc_usable_size: NetBSD), for test programs that
 * are not linked with the library but run with it preloaded.  A direct
 * call would not even link where libc lacks the function:
 * tests/check_ext_refs.sh makes sure every such reference is weak.
 *
 * They cannot simply be weak references.  In a program that is not PIE
 * (the default on FreeBSD), a weak reference to a symbol that no library
 * at link time defines is resolved to 0 by the linker -- the address and,
 * with GNU ld, even the call -- so the preloaded library is never used.
 * (Found on the FreeBSD host: "the OpenBSD extensions are missing".)  So
 * each one is looked up when the program starts: its link-time address if
 * it has one (the static suites, where it is part of the program), else
 * dlsym(RTLD_DEFAULT), which finds the preloaded library.
 *
 * Include this after every system header and every other declaration of
 * these functions: from here on their names call through the pointers.
 */
#ifndef OBM_EXT_H
#define OBM_EXT_H

#include <dlfcn.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void	*malloc_conceal(size_t);
void	*calloc_conceal(size_t, size_t);
void	 freezero(void *, size_t);
void	*recallocarray(void *, size_t, size_t, size_t);
void	*pvalloc(size_t);
void	 free_sized(void *, size_t);
void	 free_aligned_sized(void *, size_t, size_t);
#pragma weak malloc_conceal
#pragma weak calloc_conceal
#pragma weak freezero
#pragma weak recallocarray
#pragma weak pvalloc
#pragma weak free_sized
#pragma weak free_aligned_sized

/*
 * malloc_usable_size and memalign are declared differently by different
 * C libraries (FreeBSD and NetBSD: const void *), or by none.  NetBSD's
 * <malloc.h> even declares malloc_usable_size although its libc exports
 * only jemalloc's __je_malloc_usable_size.  So reach them through a
 * private name bound to the real symbol: no system prototype can clash.
 */
#define EXT_STR_(x)	#x
#define EXT_STR(x)	EXT_STR_(x)
#define EXT_SYM(f)	EXT_STR(__USER_LABEL_PREFIX__) #f
size_t	 ext_sym_malloc_usable_size(const void *)
	    __asm__(EXT_SYM(malloc_usable_size)) __attribute__((__weak__));
void	*ext_sym_memalign(size_t, size_t)
	    __asm__(EXT_SYM(memalign)) __attribute__((__weak__));

#ifdef __cplusplus
}
#endif

static void	*(*ext_malloc_conceal)(size_t);
static void	*(*ext_calloc_conceal)(size_t, size_t);
static void	 (*ext_freezero)(void *, size_t);
static void	*(*ext_recallocarray)(void *, size_t, size_t, size_t);
static void	*(*ext_pvalloc)(size_t);
static void	 (*ext_free_sized)(void *, size_t);
static void	 (*ext_free_aligned_sized)(void *, size_t, size_t);
static size_t	 (*ext_malloc_usable_size)(const void *);
static void	*(*ext_memalign)(size_t, size_t);

static void *
ext_lookup(const char *name, void *linked)
{
	return linked != NULL ? linked : dlsym(RTLD_DEFAULT, name);
}

#define EXT_RESOLVE(f)	\
	(ext_##f = (__typeof__(ext_##f))ext_lookup(#f, (void *)(f)))
#define EXT_RESOLVE_SYM(f)	\
	(ext_##f = (__typeof__(ext_##f))ext_lookup(#f, (void *)(ext_sym_##f)))

__attribute__((__constructor__))
static void
ext_resolve(void)
{
	EXT_RESOLVE(malloc_conceal);
	EXT_RESOLVE(calloc_conceal);
	EXT_RESOLVE(freezero);
	EXT_RESOLVE(recallocarray);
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
#define pvalloc			(*ext_pvalloc)
#define free_sized		(*ext_free_sized)
#define free_aligned_sized	(*ext_free_aligned_sized)
#define malloc_usable_size	(*ext_malloc_usable_size)
#define memalign		(*ext_memalign)

#endif /* OBM_EXT_H */
