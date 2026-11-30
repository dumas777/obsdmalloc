/*
 * The functions only the library provides (the OpenBSD extensions, C23's
 * free_sized/free_aligned_sized) and pvalloc (which musl lacks), for test
 * programs that are not linked with the library but run with it preloaded.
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

static void	*(*ext_malloc_conceal)(size_t);
static void	*(*ext_calloc_conceal)(size_t, size_t);
static void	 (*ext_freezero)(void *, size_t);
static void	*(*ext_recallocarray)(void *, size_t, size_t, size_t);
static void	*(*ext_pvalloc)(size_t);
static void	 (*ext_free_sized)(void *, size_t);
static void	 (*ext_free_aligned_sized)(void *, size_t, size_t);

static void *
ext_lookup(const char *name, void *linked)
{
	return linked != NULL ? linked : dlsym(RTLD_DEFAULT, name);
}

#define EXT_RESOLVE(f)	\
	(ext_##f = (__typeof__(ext_##f))ext_lookup(#f, (void *)(f)))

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
}

#define malloc_conceal		(*ext_malloc_conceal)
#define calloc_conceal		(*ext_calloc_conceal)
#define freezero		(*ext_freezero)
#define recallocarray		(*ext_recallocarray)
#define pvalloc			(*ext_pvalloc)
#define free_sized		(*ext_free_sized)
#define free_aligned_sized	(*ext_free_aligned_sized)

#endif /* OBM_EXT_H */
