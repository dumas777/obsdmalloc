/*
 * Copyright (c) 2026 The obsdmalloc authors
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * obm_port.h: everything that differs between the systems obsdmalloc runs
 * on, shared by obsdmalloc.c and obm_random.c.  Include it first.
 *
 * Supported: Linux (glibc and musl), FreeBSD, NetBSD, DragonFly and
 * Cygwin, with GCC or Clang (C11 plus the common GNU attributes).
 * Requirements: mmap(2), mprotect(2), POSIX threads, getentropy(3).
 */
#ifndef OBM_PORT_H
#define OBM_PORT_H

#if defined(__linux__) || defined(__CYGWIN__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* MAP_*, program_invocation_short_name */
#endif
#endif

#include <sys/types.h>
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif

#if !defined(__GNUC__)
#error "obsdmalloc needs GCC-compatible attributes (GCC, Clang, ...)"
#endif

/* ------------------------------------------------------------------ */
/* Names, visibility, attributes                                      */
/* ------------------------------------------------------------------ */

/*
 * The public functions are defined as OBM_NAME(malloc) and so on.  Test
 * builds with -DOBM_PREFIX export obm_malloc() instead, which leaves a
 * sanitizer's malloc in place (see tests/obm_prefix.h).
 */
#ifdef OBM_PREFIX
#define OBM_NAME(n)		obm_##n
#else
#define OBM_NAME(n)		n
#endif

/* Everything is built -fvisibility=hidden; this exports a symbol. */
#define OBM_EXPORT		__attribute__((__visibility__("default")))
#define OBM_HIDDEN		__attribute__((__visibility__("hidden")))
#define OBM_NORETURN		__attribute__((__noreturn__))

/*
 * Thread-local variables use the initial-exec model: the general model may
 * call __tls_get_addr, which can allocate the first time a thread touches
 * the variable -- from inside malloc.  A library loaded at startup
 * (LD_PRELOAD or a link-time dependency) always gets static TLS.
 */
#define OBM_TLS			_Thread_local \
				__attribute__((__tls_model__("initial-exec")))

/* ------------------------------------------------------------------ */
/* Page size                                                          */
/* ------------------------------------------------------------------ */

/*
 * The page size the allocator is compiled for.  It must EQUAL the running
 * kernel's: a chunk's page is found by masking the pointer, and mmap only
 * aligns to the real page size.  The Makefile passes the build machine's
 * value; these defaults are the usual one per architecture.  The library
 * refuses to run on a mismatch (see obm_init()).
 */
#ifndef OBM_PAGE_SHIFT
#if defined(__CYGWIN__)
#define OBM_PAGE_SHIFT		16	/* Windows allocation granularity */
#elif defined(__sparc64__) || defined(__sparc__) || defined(__alpha__)
#define OBM_PAGE_SHIFT		13
#elif defined(__powerpc64__) && defined(__linux__)
#define OBM_PAGE_SHIFT		16
#elif defined(__loongarch__)
#define OBM_PAGE_SHIFT		14
#else	/* x86, aarch64 (4K kernels), arm, riscv, mips, powerpc */
#define OBM_PAGE_SHIFT		12
#endif
#endif
/* chunk sizes are kept in a u_short, so a chunk (half a page) must fit */
#if OBM_PAGE_SHIFT < 12 || OBM_PAGE_SHIFT > 16
#error "OBM_PAGE_SHIFT must be between 12 and 16"
#endif

/* ------------------------------------------------------------------ */
/* Small BSD-isms                                                     */
/* ------------------------------------------------------------------ */

#ifndef NBBY
#define NBBY			8
#endif
#ifndef howmany
#define howmany(x, y)		(((x) + ((y) - 1)) / (y))
#endif
/* round up to the ABI's basic alignment (OpenBSD's <machine/param.h>) */
#define OBM_ALIGNBYTES		(sizeof(long) - 1)
#define OBM_ALIGN(p)		(((uintptr_t)(p) + OBM_ALIGNBYTES) & \
				    ~(uintptr_t)OBM_ALIGNBYTES)

#if !defined(MAP_ANON) && defined(MAP_ANONYMOUS)
#define MAP_ANON		MAP_ANONYMOUS
#endif

/* A memset the compiler may not remove (explicit_bzero is not everywhere). */
static inline void
obm_explicit_bzero(void *p, size_t n)
{
	memset(p, 0, n);
	__asm__ __volatile__("" : : "r"(p) : "memory");
}

/*
 * The parts of OpenBSD's <sys/queue.h> the allocator uses.  musl has no
 * <sys/queue.h>, and the others' versions are not all alike.
 */
#define OBM_LIST_HEAD(name, type)					\
struct name {								\
	struct type *lh_first;						\
}
#define OBM_LIST_ENTRY(type)						\
struct {								\
	struct type *le_next;						\
	struct type **le_prev;						\
}
#define OBM_LIST_FIRST(head)		((head)->lh_first)
#define OBM_LIST_NEXT(elm, field)	((elm)->field.le_next)
#define OBM_LIST_EMPTY(head)		(OBM_LIST_FIRST(head) == NULL)
#define OBM_LIST_INIT(head)		do {				\
	OBM_LIST_FIRST(head) = NULL;					\
} while (0)
#define OBM_LIST_INSERT_HEAD(head, elm, field) do {			\
	if (((elm)->field.le_next = (head)->lh_first) != NULL)		\
		(head)->lh_first->field.le_prev = &(elm)->field.le_next;\
	(head)->lh_first = (elm);					\
	(elm)->field.le_prev = &(head)->lh_first;			\
} while (0)
#define OBM_LIST_REMOVE(elm, field) do {				\
	if ((elm)->field.le_next != NULL)				\
		(elm)->field.le_next->field.le_prev =			\
		    (elm)->field.le_prev;				\
	*(elm)->field.le_prev = (elm)->field.le_next;			\
} while (0)

/* ------------------------------------------------------------------ */
/* Memory mapping flags                                               */
/* ------------------------------------------------------------------ */

/*
 * MAP_CONCEAL marks the pool used by malloc_conceal(): keep it out of
 * core dumps.  The allocator also recognises that pool by a non-zero
 * mmap flag (memory freed there is always cleared), so it must be
 * non-zero and harmless for anonymous mappings.
 *   FreeBSD, DragonFly: MAP_NOCORE does exactly this.
 *   Linux: no such mmap flag, but madvise(MADV_DONTDUMP).  OBM_MAP_CONCEAL
 *          is a private bit that obm_mmap() strips and turns into that.
 *   Others: a harmless flag; concealed memory may appear in core dumps.
 */
#if defined(MAP_CONCEAL)		/* OpenBSD */
#define OBM_MAP_CONCEAL		MAP_CONCEAL
#elif defined(MAP_NOCORE)
#define OBM_MAP_CONCEAL		MAP_NOCORE
#elif defined(__linux__)
#define OBM_CONCEAL_BY_MADVISE
#define OBM_MAP_CONCEAL		0x40000000
#if (OBM_MAP_CONCEAL & (MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANON | \
    MAP_NORESERVE))
#error "OBM_MAP_CONCEAL collides with a real mmap flag"
#endif
#elif defined(MAP_NORESERVE)		/* NetBSD, Cygwin */
#define OBM_MAP_CONCEAL		MAP_NORESERVE
#else
#error "define OBM_MAP_CONCEAL: a harmless non-zero mmap(2) flag"
#endif

/*
 * Ask the kernel to zero [p, p+len) in fork children, as OpenBSD's
 * MAP_INHERIT_ZERO does; 0 on success.  This also covers children that
 * bypass libc's fork (a raw clone system call), which skip fork handlers.
 *   Linux 4.14+: madvise(MADV_WIPEONFORK)
 *   FreeBSD 12+: minherit(INHERIT_ZERO)
 *   NetBSD 8+:   minherit(MAP_INHERIT_ZERO)
 * -DOBM_RANDOM_FALLBACK pretends it is never available (for testing).
 */
#if defined(__linux__) && !defined(MADV_WIPEONFORK)
#define MADV_WIPEONFORK		18	/* Linux 4.14 */
#endif
#if defined(__linux__) && !defined(MADV_DONTDUMP)
#define MADV_DONTDUMP		16	/* Linux 3.4 */
#endif

static inline int
obm_wipe_on_fork(void *p, size_t len)
{
#if defined(OBM_RANDOM_FALLBACK)
	(void)p;
	(void)len;
	return -1;
#elif defined(__linux__)
	return madvise(p, len, MADV_WIPEONFORK);
#elif defined(INHERIT_ZERO)		/* FreeBSD */
	return minherit(p, len, INHERIT_ZERO);
#elif defined(MAP_INHERIT_ZERO)		/* NetBSD, OpenBSD */
	return minherit(p, len, MAP_INHERIT_ZERO);
#else
	(void)p;
	(void)len;
	return -1;
#endif
}

/* ------------------------------------------------------------------ */
/* Locks                                                              */
/* ------------------------------------------------------------------ */

/*
 * One mutex per pool (OpenBSD's _MALLOC_MUTEXES).  Pool 0 is the conceal
 * pool; options '+' and '-' choose how many of the rest are used.
 */
#define OBM_MAX_POOLS		32

/*
 * Can the threads library be used yet?  FreeBSD: in a statically linked
 * program, libthr sets itself up only after the static constructors, and
 * until then pthread_self() is NULL and every pthread call that needs
 * the current thread (locking, pthread_setcancelstate, pthread_atfork)
 * crashes -- and a constructor can call malloc (found on FreeBSD 15.1: a
 * constructor's pthread_atfork() calls malloc).  No second thread can
 * exist before then, so the allocator does without its locks until it
 * can; FreeBSD's own malloc does the same.  Always ready elsewhere.
 */
static inline int
obm_threads_ready(void)
{
#if defined(__FreeBSD__)
	return pthread_self() != NULL;
#else
	return 1;
#endif
}

/*
 * Data that different threads write (each pool's mutex and descriptor)
 * is kept OBM_CACHELINE bytes apart, so that threads in different pools
 * never bounce a cache line between their cores (false sharing, which
 * cost 2.6x with 4 threads).  128: the line size on Apple M-series and
 * POWER, and two 64-byte lines on x86 and most other arm64 cores, where
 * the adjacent-line prefetcher fetches lines in pairs.
 */
#define OBM_CACHELINE		128

/* ------------------------------------------------------------------ */
/* Random numbers                                                     */
/* ------------------------------------------------------------------ */

/*
 * The allocator draws its randomness from obm_arc4random() and friends:
 *   OBM_SYSTEM_ARC4RANDOM=1  the C library's arc4random(3).  It must never
 *                            call malloc (the allocator calls it with a
 *                            pool lock held) and must be fork-safe on its
 *                            own.  The default on FreeBSD, whose libc has
 *                            OpenBSD's design.  glibc has it from 2.36,
 *                            but from 2.37 each call is a system call
 *                            unless the kernel offers vDSO getrandom
 *                            (glibc 2.41, Linux 6.11).
 *   OBM_SYSTEM_ARC4RANDOM=0  the embedded copy of OpenBSD's, obm_random.c
 *                            (hidden).  The default elsewhere; musl has no
 *                            arc4random.
 */
#ifndef OBM_SYSTEM_ARC4RANDOM
#if defined(__FreeBSD__)
#define OBM_SYSTEM_ARC4RANDOM	1
#else
#define OBM_SYSTEM_ARC4RANDOM	0
#endif
#endif

/*
 * A generator of its own for each pool (obm_random.c): arc4random's
 * ChaCha20 construction with the state here, seeded from
 * obm_arc4random_buf().  Zeroed means "not seeded yet".  The caller
 * serialises use (the pool lock).  Returns 1 when it (re)seeded.
 */
#define OBM_RNG_BUFSZ		1024

struct obm_rng {
	size_t		have;		/* unused keystream at the end of buf */
	size_t		count;		/* bytes until reseed */
	uint32_t	chacha[16];	/* ChaCha20 state */
	unsigned char	buf[OBM_RNG_BUFSZ];
};

OBM_HIDDEN int	obm_rng_buf(struct obm_rng *, void *, size_t);

#if OBM_SYSTEM_ARC4RANDOM
#if defined(__GLIBC__) && \
    (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 36))
#error "OBM_SYSTEM_ARC4RANDOM=1 needs glibc 2.36 or later"
#endif

static inline uint32_t
obm_arc4random(void)
{
	return arc4random();
}

static inline void
obm_arc4random_buf(void *buf, size_t n)
{
	arc4random_buf(buf, n);
}

static inline uint32_t
obm_arc4random_uniform(uint32_t upper_bound)
{
	return arc4random_uniform(upper_bound);
}

/* libc's arc4random handles fork itself */
static inline void
obm_random_forked(void)
{
}
#else
OBM_HIDDEN uint32_t	obm_arc4random(void);
OBM_HIDDEN void		obm_arc4random_buf(void *, size_t);
OBM_HIDDEN uint32_t	obm_arc4random_uniform(uint32_t);
/* called from the allocator's fork handler, in the child */
OBM_HIDDEN void		obm_random_forked(void);
#endif

#endif /* OBM_PORT_H */
