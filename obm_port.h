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
 * Targets any modern POSIX system and C library, with GCC or Clang (C11
 * plus the common GNU attributes).  Requirements: mmap(2) with MAP_ANON,
 * mprotect(2), POSIX threads, getentropy(3) (all POSIX.1-2024), and
 * 64-bit pointers.
 *
 * Everything optional is decided by feature, never by the system's name:
 *   - constants a header defines (MADV_DONTDUMP, MAP_NOCORE, ...) are
 *     tested with #ifdef;
 *   - functions no header can reveal (issetugid, getauxval, the program's
 *     name, arc4random) are probed by the build: the Makefile compiles
 *     this header as a small program once per OBM_PROBE_<NAME> (below)
 *     and records the results in obm_config.h as OBM_HAVE_<NAME>;
 *   - whatever is missing has a portable fallback.
 * The only system names left mark known quirks (FreeBSD's threads before
 * libthr starts), page-size defaults and the generator policy; an unknown
 * system always gets the portable choice.  make test builds the library
 * once with every system name hidden (OBM_TEST_UNKNOWN_OS) to keep it so.
 */
#ifndef OBM_PORT_H
#define OBM_PORT_H

/*
 * Ask every C library for all of its declarations (MAP_ANON, madvise,
 * getauxval and the like hide behind these in some); each is ignored
 * where it means nothing.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* glibc, musl */
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE		/* glibc */
#endif
#ifndef __EXTENSIONS__
#define __EXTENSIONS__		/* Solaris, illumos */
#endif
#ifndef _ALL_SOURCE
#define _ALL_SOURCE		/* AIX */
#endif
/*
 * OBM FIX (#48): illumos' errno is one variable for the whole process
 * without this.  A thread then did not see ENOMEM, the library did not see
 * why a system call had failed in a thread, and posix_memalign() could
 * return 0 without a block.
 */
#ifndef _REENTRANT
#define _REENTRANT		/* illumos, older Solaris */
#endif

/*
 * The build's probe results (see the top of this file).  A build without
 * the Makefile has none: every OBM_HAVE_* is then 0 and the portable
 * fallbacks are used, except as noted.
 */
#if !defined(OBM_PROBE) && defined(__has_include)
#if __has_include("obm_config.h")
#include "obm_config.h"
#endif
#endif
#ifndef OBM_CONFIGURED
#define OBM_CONFIGURED		0
#endif
#ifndef OBM_HAVE_ISSETUGID
#define OBM_HAVE_ISSETUGID	0	/* issetugid(2) */
#endif
#ifndef OBM_HAVE_GETAUXVAL
#define OBM_HAVE_GETAUXVAL	0	/* getauxval(AT_SECURE) */
#endif
#ifndef OBM_HAVE_GETPROGNAME
#define OBM_HAVE_GETPROGNAME	0	/* getprogname(3) */
#endif
#ifndef OBM_HAVE_INVOCATION_NAME
#define OBM_HAVE_INVOCATION_NAME 0	/* program_invocation_short_name */
#endif
#ifndef OBM_HAVE_PROGNAME
#define OBM_HAVE_PROGNAME	0	/* extern char *__progname */
#endif
#ifndef OBM_HAVE_ARC4RANDOM
#define OBM_HAVE_ARC4RANDOM	0	/* arc4random(3) in the C library */
#endif
#ifndef OBM_HAVE_SEND
#define OBM_HAVE_SEND		0	/* send(2) with MSG_DONTWAIT, in libc */
#endif
#ifndef OBM_HAVE_SBRK
#define OBM_HAVE_SBRK		0	/* sbrk(2): not FreeBSD aarch64, riscv */
#endif
#ifndef OBM_HAVE_DL_ITERATE_PHDR
#define OBM_HAVE_DL_ITERATE_PHDR 0	/* dl_iterate_phdr(3) */
#endif
#ifndef OBM_HAVE_HURD_IO
#define OBM_HAVE_HURD_IO	0	/* GNU/Hurd's file_name_lookup, io_read */
#endif
#ifndef OBM_HAVE_USABLE_CONST		/* no conflicting prototype in sight */
#define OBM_HAVE_USABLE_CONST	1
#endif

#include <sys/types.h>
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/resource.h>
#if defined(__has_include)
#if __has_include(<sys/syscall.h>)
#include <sys/syscall.h>		/* SYS_mseal (Linux 6.10+) */
#endif
#ifdef OBM_TEST_UNKNOWN_OS		/* as with older headers */
#undef SYS_mseal
#undef __NR_mseal
#endif
/*
 * OBM FIX (#37): the headers' age decided whether a build could seal, not
 * the kernel it runs on.  A kernel without the call answers ENOSYS, which
 * obm_seal() accepts.  The number is the same on every architecture but
 * Alpha, MIPS and x32: there sealing still needs headers that have it.
 */
#if defined(__linux__) && !defined(SYS_mseal)
#if defined(__NR_mseal)
#define SYS_mseal	__NR_mseal
#elif !defined(__alpha__) && !defined(__mips__) && \
    !(defined(__x86_64__) && defined(__ILP32__))
#define SYS_mseal	462
#else
#pragma message("obsdmalloc: no SYS_mseal in the kernel headers: this build cannot seal its memory")
#endif
#endif
#if __has_include(<sys/random.h>)
#include <sys/random.h>		/* getentropy: here, not unistd.h (Darwin) */
#endif
#if __has_include(<malloc/malloc.h>)
#include <malloc/malloc.h>		/* malloc zones (Darwin), see below */
#if __has_include(<mach/mach_init.h>)
#include <mach/mach_init.h>		/* mach_task_self() */
#endif
#include <dlfcn.h>			/* the program's malloc_options */
#endif
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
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
#include <signal.h>
#include <time.h>
#if OBM_HAVE_GETAUXVAL || defined(OBM_PROBE_GETAUXVAL)
#include <sys/auxv.h>
#endif
#if OBM_HAVE_DL_ITERATE_PHDR || defined(OBM_PROBE_DL_ITERATE_PHDR)
#include <link.h>
#endif
#if OBM_HAVE_HURD_IO || defined(OBM_PROBE_HURD_IO)
#include <hurd.h>
#include <hurd/io.h>
#endif

/* 64-bit only, by the owner's decision: 32-bit has too little address
 * space for random placement (option M), and is never tested. */
#if UINTPTR_MAX < 0xffffffffffffffff
#error "obsdmalloc supports 64-bit systems only"
#endif

/*
 * The build's probes: each is this header compiled and linked as a
 * program (cc -DOBM_PROBE -DOBM_PROBE_<NAME> -x c obm_port.h).  It links
 * only if the C library has the function.  NONE must always work: if it
 * does not, the compiler cannot build programs and the probes mean
 * nothing, so the build stops.
 */
#if defined(OBM_PROBE)
#if defined(OBM_PROBE_NONE)
int main(void) { return 0; }
#elif defined(OBM_PROBE_ISSETUGID)
int main(void) { return issetugid(); }
#elif defined(OBM_PROBE_GETAUXVAL)
int main(void) { return getauxval(AT_SECURE) != 0; }
#elif defined(OBM_PROBE_GETPROGNAME)
int main(void) { return getprogname() == NULL; }
#elif defined(OBM_PROBE_INVOCATION_NAME)
int main(void) { return program_invocation_short_name == NULL; }
#elif defined(OBM_PROBE_PROGNAME)
extern const char *__progname;
int main(void) { return __progname == NULL; }
#elif defined(OBM_PROBE_ARC4RANDOM)
int main(void)
{
	uint32_t x;

	arc4random_buf(&x, sizeof(x));
	return (int)((x ^ arc4random()) & arc4random_uniform(2));
}
#elif defined(OBM_PROBE_SEND)
int main(void) { return send(2, "", 0, MSG_DONTWAIT | MSG_NOSIGNAL) < 0; }
#elif defined(OBM_PROBE_SBRK)
int main(void) { return sbrk(0) == (void *)-1; }
#elif defined(OBM_PROBE_DL_ITERATE_PHDR)
static int
obm_probe_phdr(struct dl_phdr_info *i, size_t n, void *a)
{
	(void)n;
	(void)a;
	return i->dlpi_phdr[0].p_type == PT_LOAD && i->dlpi_addr == 0 &&
	    i->dlpi_phdr[0].p_type == PT_GNU_RELRO;
}
int main(void) { return dl_iterate_phdr(obm_probe_phdr, NULL); }
#elif defined(OBM_PROBE_HURD_IO)
int main(void)
{
	char b[4], *p = b;
	mach_msg_type_number_t n = sizeof(b);

	return io_read(file_name_lookup("/dev/urandom", O_RDONLY, 0), &p, &n,
	    -1, sizeof(b)) != 0;
}
#elif defined(OBM_PROBE_USABLE_CONST)
size_t	malloc_usable_size(const void *);	/* clashes with no header's? */
int main(void) { return 0; }
#else
#error "unknown OBM_PROBE_*"
#endif
#endif /* OBM_PROBE */

/*
 * Does the threads library set itself up late, so that the allocator must
 * ask whether it is ready (obm_threads_ready() below)?  A quirk of the
 * system's threads library, not a feature, and decided before the system
 * is forgotten (OBM_TEST_UNKNOWN_OS): no build of the library, that one
 * included, can run in a program on these systems without it (MidnightBSD
 * 4.0: every program crashed, OBM FIX #21).
 */
#ifndef OBM_THREADS_LATE
#if defined(__FreeBSD__) || defined(__DragonFly__) || \
    defined(OBM_TEST_HOOKS)
#define OBM_THREADS_LATE	1
#else
#define OBM_THREADS_LATE	0
#endif
#endif

/*
 * Option M's default (random placement of mappings).  OBM FIX (#22): off
 * on GNU/Hurd.  GNU Mach frees a process's page tables only when it exits
 * (not on munmap), and its slab keeps the memory even then: each new
 * 64 MiB window costs up to 32 page table pages, and with M, a program
 * that maps and unmaps a lot (U, or simply a long run) took 400 MB of
 * them.  Twice the whole system hung soon after (2026-12-05; which
 * kernel resource ran out was not found; GNU Mach's "no more room in"
 * console messages are another matter: a program asking for more address
 * space than it has).  A system's quirk, not a feature (no
 * program can see when page tables are freed), so by name, by the
 * owner's decision; decided before the system is forgotten
 * (OBM_TEST_UNKNOWN_OS).  M still turns it on there.
 *
 * OBM FIX (#23): off on NetBSD too.  NetBSD 11.1's kernel (amd64)
 * panicked ("fatal page fault in supervisor mode" in pmap_remove_all(),
 * from exit) when a process that had used M exited: a page table page
 * counted more entries than it held, and the exit-time scan, which stops
 * only on that count, read past its end (2026-12-09: panics 3 and 7
 * minutes into runs of fork_threads under M, and a reset with no dump
 * 8 minutes into a third; none in 20 minutes under m or with the
 * system's malloc).  What corrupts the count was not found, nor
 * whether NetBSD's other pmaps share it, so off on all of NetBSD, by the
 * owner's decision.
 */
#ifndef OBM_RANDMAP_DEFAULT
#if defined(__gnu_hurd__) || defined(__NetBSD__)
#define OBM_RANDMAP_DEFAULT	0
#else
#define OBM_RANDMAP_DEFAULT	1
#endif
#endif

/*
 * Test builds only (make test: "as an unknown POSIX system"): forget which
 * system this is, after every system header has been read, so that only
 * the feature tests in this file and the build's probes decide.  Every
 * system header must be included above this point.
 */
#ifdef OBM_TEST_UNKNOWN_OS
#undef __linux__
#undef __linux
#undef linux
#undef __gnu_linux__
#undef __GLIBC__
#undef __FreeBSD__
#undef __MidnightBSD__
#undef __NetBSD__
#undef __OpenBSD__
#undef __DragonFly__
#undef __APPLE__
#undef __sun
#undef sun
#undef __illumos__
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
/* The C library's malloc                                             */
/* ------------------------------------------------------------------ */

/*
 * Where the C library's malloc() is a list of zones (Darwin's libmalloc,
 * which <malloc/malloc.h> declares), defining malloc() is not enough:
 * libSystem calls its own malloc() directly (strdup, getline, stdio's
 * buffers), and that hands every request to the default zone.  The
 * library then registers a zone of its own and moves it to the front
 * (obm_zone_register() in obsdmalloc.c), preloaded or linked in.  Not in
 * the OBM_PREFIX builds, which leave the system's malloc in place.
 */
#if defined(MALLOC_PTR_IN_USE_RANGE_TYPE) && !defined(OBM_PREFIX)
#define OBM_MALLOC_ZONE		1
#if !defined(mach_task_self)	/* an SDK without <mach/mach_init.h> */
extern mach_port_t	mach_task_self_;
#define mach_task_self()	mach_task_self_
#endif
#else
#define OBM_MALLOC_ZONE		0
#endif

/*
 * Where the library is a malloc zone, it cannot use _Thread_local (OBM_TLS)
 * either: the loader allocates a thread's _Thread_local block with malloc
 * the first time the thread touches it, which from inside malloc recursed
 * until the stack ran out (the first allocation of every new thread).
 * Its per-thread variables then live in pthread keys: thread-specific
 * data is kept in the thread's own structure, never allocated.  Works
 * elsewhere too (-DOBM_TSD_KEYS=1), to test it.
 */
#ifndef OBM_TSD_KEYS
#define OBM_TSD_KEYS		OBM_MALLOC_ZONE
#endif

/*
 * Per-thread variables: OBM_THREAD_VAR(type, name) at file scope, read
 * with obm_tget(name) and written with obm_tset(name, value).  They are
 * _Thread_local, or one pthread key each where that would allocate
 * (OBM_TSD_KEYS, above); a key holds a word, so the type must
 * fit in one.  Keys are made on first use, from whichever thread gets
 * there first.
 *
 * Without a lock: the first use may come while the threads library is
 * not ready (obm_threads_ready(), OBM FIX #21), when no lock may be taken
 * (static_self_allocs).  Each racing thread makes a key; the one that
 * claims the slot (made: 0 -> 1) publishes it (made = 2), the others
 * delete theirs and wait for that one store.
 */
#if OBM_TSD_KEYS
static __attribute__((__unused__)) void
obm_tsd_make(pthread_key_t *key, atomic_int *made)
{
	static const char msg[] = "obsdmalloc: pthread_key_create failed\n";
	pthread_key_t k;
	int expect = 0;

	if (pthread_key_create(&k, NULL) != 0) {
		/* nothing else can report it: that needs these */
		(void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
		abort();
	}
	if (atomic_compare_exchange_strong_explicit(made, &expect, 1,
	    memory_order_acq_rel, memory_order_acquire)) {
		*key = k;
		atomic_store_explicit(made, 2, memory_order_release);
		return;
	}
	(void)pthread_key_delete(k);
	while (atomic_load_explicit(made, memory_order_acquire) != 2)
		sched_yield();
}

static inline uintptr_t
obm_tsd_get(pthread_key_t *key, atomic_int *made)
{
	if (atomic_load_explicit(made, memory_order_acquire) != 2)
		obm_tsd_make(key, made);
	return (uintptr_t)pthread_getspecific(*key);
}

static inline void
obm_tsd_set(pthread_key_t *key, atomic_int *made, uintptr_t v)
{
	if (atomic_load_explicit(made, memory_order_acquire) != 2)
		obm_tsd_make(key, made);
	(void)pthread_setspecific(*key, (void *)v);
}

#define OBM_THREAD_VAR(type, name)					\
	static pthread_key_t name##_key;				\
	static atomic_int name##_made;					\
	static inline type						\
	name##_get(void)						\
	{								\
		return (type)obm_tsd_get(&name##_key, &name##_made);	\
	}								\
	static inline void						\
	name##_set(type v)						\
	{								\
		obm_tsd_set(&name##_key, &name##_made, (uintptr_t)v);	\
	}								\
	_Static_assert(sizeof(type) <= sizeof(uintptr_t), #name)
#define obm_tget(name)		name##_get()
#define obm_tset(name, v)	name##_set(v)
#else
#define OBM_THREAD_VAR(type, name)	static OBM_TLS type name
#define obm_tget(name)		(name)
#define obm_tset(name, v)	((void)((name) = (v)))
#endif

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
#if defined(__sparc64__) || defined(__sparc__) || defined(__alpha__)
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
 * These macros are under that file's own license:
 *
 * Copyright (c) 1991, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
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
 * OBM FIX (#74): MADV_DONTDUMP again in fork children?  Linux' inherit it.
 * Solaris 11.4's do not (measured), and no header says so: everywhere else
 * the child marks again what must stay out of core dumps.  Test builds do so
 * on Linux too.
 */
#ifndef OBM_NODUMP_AGAIN
#if defined(MADV_DONTDUMP) && (!defined(__linux__) || defined(OBM_TEST_HOOKS))
#define OBM_NODUMP_AGAIN	1
#else
#define OBM_NODUMP_AGAIN	0
#endif
#endif

/*
 * MAP_CONCEAL marks the pool used by malloc_conceal(): keep it out of
 * core dumps.  The allocator also recognises that pool by a non-zero
 * mmap flag (memory freed there is always cleared), so it must be
 * non-zero.
 *   MAP_CONCEAL (OpenBSD) or MAP_NOCORE (FreeBSD, DragonFly): the flag
 *   itself does this.
 *   Otherwise OBM_MAP_CONCEAL is a private bit that obm_mmap() strips
 *   before calling mmap(2), and turns into madvise(MADV_DONTDUMP) where
 *   that exists (Linux, Solaris).  Without either, concealed memory may appear in
 *   core dumps.  The bit must differ from every flag the allocator passes.
 */
#if defined(MAP_CONCEAL)
#define OBM_MAP_CONCEAL		MAP_CONCEAL
#elif defined(MAP_NOCORE)
#define OBM_MAP_CONCEAL		MAP_NOCORE
#else
#define OBM_CONCEAL_PRIVATE
#if defined(MAP_FIXED_NOREPLACE)
#define OBM_MAP_NOREPLACE_FLAGS	MAP_FIXED_NOREPLACE
#else
#define OBM_MAP_NOREPLACE_FLAGS	0
#endif
#if defined(MAP_EXCL)
#define OBM_MAP_USED		(MAP_SHARED | MAP_PRIVATE | MAP_FIXED | \
				    MAP_ANON | OBM_MAP_NOREPLACE_FLAGS | MAP_EXCL)
#else
#define OBM_MAP_USED		(MAP_SHARED | MAP_PRIVATE | MAP_FIXED | \
				    MAP_ANON | OBM_MAP_NOREPLACE_FLAGS)
#endif
#if !(0x40000000 & OBM_MAP_USED)
#define OBM_MAP_CONCEAL		0x40000000
#elif !(0x20000000 & OBM_MAP_USED)
#define OBM_MAP_CONCEAL		0x20000000
#elif !(0x10000000 & OBM_MAP_USED)
#define OBM_MAP_CONCEAL		0x10000000
#else
#error "no free mmap(2) flag bit for OBM_MAP_CONCEAL"
#endif
#endif

/*
 * Ask the kernel to zero [p, p+len) in fork children, as OpenBSD's
 * MAP_INHERIT_ZERO does; 0 on success.  This also covers children that
 * bypass libc's fork (a raw clone system call), which skip fork handlers.
 * Whichever the headers offer:
 *   madvise(MADV_WIPEONFORK)     Linux 4.14+
 *   minherit(INHERIT_ZERO)       FreeBSD 12+
 *   minherit(MAP_INHERIT_ZERO)   NetBSD 8+, OpenBSD
 *   memcntl(MC_INHERIT_ZERO)     illumos
 * Without one (or when the kernel refuses), the callers fall back to
 * noticing a new process id.  -DOBM_RANDOM_FALLBACK pretends it is never
 * available (for testing).
 *
 * OBM FIX (#25): illumos' memcntl() was not used, so there every fork
 * child kept its parent's arc4random key until its first draw (now also
 * zeroed by the fork handler: OBM FIX #26, obm_random.c), and a child that
 * skips fork handlers its pools' random state too.  It rounds the
 * length up to whole pages, as madvise() does, and takes the reservoir,
 * which is mapped PROT_NONE and opened up with mprotect() (2026-12-22,
 * OmniOS r151054).
 */
static inline int
obm_wipe_on_fork(void *p, size_t len)
{
#if defined(OBM_RANDOM_FALLBACK)
	(void)p;
	(void)len;
	return -1;
#elif defined(MADV_WIPEONFORK)
	return madvise(p, len, MADV_WIPEONFORK);
#elif defined(INHERIT_ZERO)
	return minherit(p, len, INHERIT_ZERO);
#elif defined(MAP_INHERIT_ZERO)
	return minherit(p, len, MAP_INHERIT_ZERO);
#elif defined(MC_INHERIT_ZERO)
	return memcntl(p, len, MC_INHERIT_ZERO, NULL, 0, 0);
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
 * can; FreeBSD's own malloc does the same.  DragonFly's libthread_xu
 * likewise (OBM FIX #18, found on DragonFly 6.4: every fully static
 * program crashed in obm_init()'s pthread_setcancelstate()).  Always
 * ready elsewhere; a check on every system would cost a call per lock.
 * Test-hook builds check everywhere, through a stand-in for pthread_self()
 * (obm_test_pthread_self(), static_self_allocs).
 *
 * OBM FIX (#21): pthread_self() itself may allocate.  MidnightBSD 4.0's
 * libthr sets itself up on its first call, with calloc(), and counts as
 * set up only once that returns: calloc() called obm_init(), which called
 * pthread_self() again, until the stack ran out (SIGBUS in every program).
 * While this thread is inside pthread_self(), the threads library is not
 * ready yet: what it allocates there is served without locks, and the
 * allocator's open/read/write/close are made as system calls (obm_open()
 * and the others in obsdmalloc.c): libthr's wrappers for these
 * cancellation points need the current thread, and crashed there.
 */

#if defined(OBM_TEST_HOOKS)
OBM_HIDDEN pthread_t	obm_test_pthread_self(void);
#define OBM_PTHREAD_SELF()	obm_test_pthread_self()
/*
 * And every pthread call the library makes is checked: none may come
 * while the stand-in is still setting the threads library up (aborts).
 * MidnightBSD's libthr starts its setup again on any such call.
 */
OBM_HIDDEN int		obm_test_pthread_call(const char *);
/* NetBSD's <pthread.h> makes macros of these itself */
#undef pthread_mutex_init
#undef pthread_mutex_lock
#undef pthread_mutex_unlock
#undef pthread_setcancelstate
#undef pthread_sigmask
/* the first three fail with what obm_test_pthread_call() returns, if not 0 */
#define pthread_sigmask(h, s, o)	\
	(obm_test_pthread_call("pthread_sigmask") != 0 ? ENOMEM : \
	    pthread_sigmask(h, s, o))
#define pthread_mutex_init(m, a)	\
	(obm_test_pthread_call("pthread_mutex_init(" #m ")") != 0 ? ENOMEM : \
	    pthread_mutex_init(m, a))
#define pthread_mutex_lock(m)	\
	(obm_test_pthread_call("pthread_mutex_lock(" #m ")") != 0 ? ENOMEM : \
	    pthread_mutex_lock(m))
#define pthread_mutex_unlock(m)	\
	((void)obm_test_pthread_call("pthread_mutex_unlock(" #m ")"), \
	    pthread_mutex_unlock(m))
#define pthread_setcancelstate(s, o)	\
	(obm_test_pthread_call("pthread_setcancelstate"), \
	    pthread_setcancelstate(s, o))
#define pthread_atfork(p, a, c)	\
	(obm_test_pthread_call("pthread_atfork"), pthread_atfork(p, a, c))
/* this fails as it does in a sandbox that refuses it; so does obm_raise() */
#define kill(p, s)	\
	(obm_test_pthread_call("kill") != 0 ? (errno = EPERM, -1) : kill(p, s))
/* refused as well, every time, once obm_test_no_sleep() was called */
OBM_HIDDEN extern int	obm_sleep_refused;
#define nanosleep(t, r)	\
	(obm_sleep_refused ? (errno = EPERM, -1) : nanosleep(t, r))
/* not reached any more, once obm_test_no_abort() was called */
OBM_HIDDEN extern int	obm_abort_exits;
#define abort()		(obm_abort_exits ? _exit(9) : abort())
#else
#define OBM_PTHREAD_SELF()	pthread_self()
#endif

#if OBM_THREADS_LATE
/*
 * Both defined in obm_random.c, one of each for every file.  Once the
 * threads library has been seen ready (obm_threads_up), it is never asked
 * again: the "not ready" answer is kept to its one-time setup, before a
 * second thread can exist.  Asking on every lock set obm_in_self around
 * each call, and a signal handler that allocated in that moment took no
 * lock while other threads ran (found by review).
 *
 * Not _Thread_local where that allocates (OBM_TSD_KEYS): only the test builds
 * have it there.  A thread's first look at it was in the fork hooks, with every
 * pool locked, and waited for itself.  One thread is all there is by then.
 */
#if OBM_TSD_KEYS
#define OBM_SELF_TLS
#else
#define OBM_SELF_TLS		OBM_TLS
#endif
extern OBM_SELF_TLS int obm_in_self OBM_HIDDEN;	/* in pthread_self() */
extern _Atomic int	obm_threads_up OBM_HIDDEN;
#endif

static inline int
obm_threads_ready(void)
{
#if OBM_THREADS_LATE
	pthread_t self;

	if (atomic_load_explicit(&obm_threads_up, memory_order_relaxed))
		return 1;
	if (obm_in_self)
		return 0;
	obm_in_self = 1;
	self = OBM_PTHREAD_SELF();
	obm_in_self = 0;
	if (self == (pthread_t)0)
		return 0;
	atomic_store_explicit(&obm_threads_up, 1, memory_order_relaxed);
	return 1;
#else
	return 1;
#endif
}

/*
 * Before the threads library is ready, open(2), read(2), write(2) and close(2)
 * are made as system calls: see obm_open().
 */
#if OBM_THREADS_LATE && defined(SYS_openat) && defined(SYS_read) && \
    defined(SYS_write) && defined(SYS_close)
#define OBM_RAW_IO	(!obm_threads_ready())
#else
#define OBM_RAW_IO	0
#endif

static inline ssize_t
obm_write(int fd, const void *buf, size_t len)
{
#if OBM_THREADS_LATE && defined(SYS_write)
	if (OBM_RAW_IO)
		return (ssize_t)syscall(SYS_write, fd, buf, len);
#endif
	return write(fd, buf, len);
}

/* Disable cancellation; returns what to pass to obm_restore_cancel(). */
static inline int
obm_disable_cancel(void)
{
	int old = -1;

	if (obm_threads_ready())
		(void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
	return old;
}

static inline void
obm_restore_cancel(int old)
{
	if (old != -1)
		(void)pthread_setcancelstate(old, NULL);
}

/*
 * Every signal but those that a fault or a refused system call raises.  The
 * kernel ends the process at once if one of these is blocked, and a sandbox may
 * do system calls for its program in a SIGSYS handler.
 */
static inline void
obm_most_signals(sigset_t *set)
{
	(void)sigfillset(set);
	(void)sigdelset(set, SIGSEGV);
	(void)sigdelset(set, SIGBUS);
	(void)sigdelset(set, SIGILL);
	(void)sigdelset(set, SIGFPE);
#ifdef SIGSYS
	(void)sigdelset(set, SIGSYS);
#endif
#ifdef SIGTRAP
	(void)sigdelset(set, SIGTRAP);
#endif
}

/*
 * The message of an error, in one write(2), unless stderr takes nothing for a
 * tenth of a second (a full pipe, a stopped terminal): writing would wait then,
 * for good if nobody reads, while the program's other threads go on (OBM FIX
 * #76).  Still possible: another writer takes the last room in between.
 */
static inline void
obm_error_message(const char *msg, size_t len)
{
	struct pollfd p = { STDERR_FILENO, POLLOUT, 0 };
	int i, r;

	for (i = 0; i < 10; i++) {	/* a signal may end a step early */
		r = poll(&p, 1, 10);
		if (r > 0 && (p.revents & (POLLERR | POLLHUP)) != 0 &&
		    (p.revents & POLLNVAL) == 0)
			return;		/* nobody reads: SIGPIPE */
		if (r > 0 || (r == -1 && errno != EINTR)) {
			(void)!obm_write(STDERR_FILENO, msg, len);
			return;		/* poll() may not be able to say */
		}
#if OBM_HAVE_SEND
		/* a socket in part full: Linux from a quarter on, Solaris */
		if (send(STDERR_FILENO, msg, len, MSG_DONTWAIT |
		    MSG_NOSIGNAL) > 0)
			return;
#endif
	}
}

/*
 * Signal this thread; returns an error number.  Not with pthread_kill(): in a
 * child made past the C library's fork(), FreeBSD's does nothing and says that
 * it did, and NetBSD's finds no such thread.  musl's raise() uses the ID that
 * it remembers, too, there one of the parent's threads: an error in the child
 * ended the parent.  Hence the system call, where there is one.
 */
static inline int
obm_raise(int sig)
{
#if defined(OBM_TEST_HOOKS)
	int refused = obm_test_pthread_call("obm_raise");

	if (refused != 0)
		return refused;
#endif
#if defined(SYS_tgkill) && defined(SYS_gettid)
	return syscall(SYS_tgkill, getpid(), (pid_t)syscall(SYS_gettid),
	    sig) == 0 ? 0 : errno;
#else
	int r = raise(sig);

	return r == -1 ? errno : r;	/* some return the error itself */
#endif
}

OBM_THREAD_VAR(int, obm_ending);	/* this thread is in obm_abort() */

/*
 * The end of the program after an error, with its message, if there is one.
 * Cancellation must be disabled: the message is written with write(2), a
 * cancellation point, and a request that is pending would end the thread there,
 * with a lock held, not the program.
 *
 * OBM FIX (#76): this does itself what OpenBSD's abort() does, and calls the C
 * library's only if that did not end the program.  POSIX lets abort() write out
 * first what stdio still holds, and FreeBSD's, NetBSD's and Solaris' do.  While
 * nobody took that data (a full pipe), or, on Solaris, another thread or fork()
 * had a lock of stdio's, the program did not end, and its other threads went on
 * after an error in the heap.
 */
static inline __attribute__((__noreturn__)) void
obm_abort(const char *msg, size_t len)
{
	struct sigaction dfl;
	sigset_t set, old;
	int i, r, blocked, once = !obm_tget(obm_ending);

	if (!obm_threads_ready()) {	/* poll(2) is a cancellation point */
		(void)!obm_write(STDERR_FILENO, msg, len);
		abort();
	}
	obm_tset(obm_ending, 1);
	/*
	 * No signal handler runs from here on until SIGABRT is on its way: it
	 * could jump out of the error, and signals would shorten the wait for
	 * a slow reader.
	 */
	obm_most_signals(&set);
	(void)sigemptyset(&old);
	blocked = pthread_sigmask(SIG_BLOCK, &set, &old) == 0;
	if (len != 0)
		obm_error_message(msg, len);
	/*
	 * Darwin's kernel refuses to signal a thread with a cancellation
	 * request pending (ESRCH, even with cancellation disabled), and its
	 * abort() then traps: SIGTRAP, not SIGABRT (cancel_during_error).
	 * Such a thread signals the process instead, and gives another
	 * thread time to take the signal: abort() right away trapped first,
	 * now and then.  It waits for that error only: a sandbox may refuse
	 * the first with another one, or both, and then waiting would only
	 * let the other threads go on after an error (OBM FIX #73).
	 */
	r = obm_raise(0);
	if (r == ESRCH && blocked)
		(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (r == ESRCH && kill(getpid(), SIGABRT) == 0) {
		struct timespec ts = { 0, 10 * 1000 * 1000 };

		for (i = 0; i < 100; i++)	/* a second at most */
			(void)nanosleep(&ts, NULL);
		once = 0;
	}
	/*
	 * The program's own handler comes first, but only once: one that ran
	 * into an error itself is back here.  SIGABRT is sent while it is
	 * blocked, so that without a handler it ends the program before any
	 * other waiting signal is looked at.  Nothing of this if the program
	 * had it blocked: this may be the handler already, for its own abort()
	 * or a crash, and called once more it would wait for a lock that it has
	 * itself.
	 */
	if (once && sigismember(&old, SIGABRT) != 1) {
		r = obm_raise(SIGABRT);
		if (blocked)
			(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
		if (r != 0)
			(void)kill(getpid(), SIGABRT);
	}
	/* ignored, blocked, or the handler returned */
	memset(&dfl, 0, sizeof(dfl));
	dfl.sa_handler = SIG_DFL;
	(void)sigemptyset(&dfl.sa_mask);
	(void)sigaction(SIGABRT, &dfl, NULL);
	(void)sigdelset(&set, SIGABRT);
	(void)pthread_sigmask(SIG_SETMASK, &set, NULL);
	if (obm_raise(SIGABRT) != 0)
		(void)kill(getpid(), SIGABRT);
	/*
	 * Solaris' libc holds signals back while fork handlers run, and once
	 * it did so for one that the program catches, blocks all others.
	 */
	(void)kill(getpid(), SIGKILL);
	abort();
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
 *                            own.  glibc has it from 2.36, but from 2.37
 *                            each call is a system call unless the kernel
 *                            offers vDSO getrandom (glibc 2.41, Linux
 *                            6.11).
 *   OBM_SYSTEM_ARC4RANDOM=0  the embedded copy of OpenBSD's, obm_random.c
 *                            (hidden).  The default everywhere: whether a
 *                            C library's version is safe here has to be
 *                            checked by hand, system by system.
 *
 * OBM FIX (#27): the C library's was the default on FreeBSD until
 * 2026-12-23.  Its lock is not reset in fork children.  libc skips it while
 * a process has one thread, but pthread_create() ends that just before it
 * allocates: when another thread of the parent held the lock at the fork,
 * the child hung for good in malloc, in its first pthread_create() or the
 * new thread (seen on MidnightBSD 4.0.9 and FreeBSD 15.2, on both without
 * obsdmalloc too: tests/arc4_fork_control.c).
 */
#ifndef OBM_SYSTEM_ARC4RANDOM
#define OBM_SYSTEM_ARC4RANDOM	0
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
#if OBM_CONFIGURED && !OBM_HAVE_ARC4RANDOM && !defined(OBM_PROBE)
#error "OBM_SYSTEM_ARC4RANDOM=1, but the C library has no arc4random"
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

/*
 * OBM FIX (#13): OpenBSD's contract is 0 for any bound below 2, and the
 * allocator relies on it (its bounds can be 0).  NetBSD's libc divides by
 * the bound and dies of SIGFPE on 0, so keep the contract here.
 */
static inline uint32_t
obm_arc4random_uniform(uint32_t upper_bound)
{
	if (upper_bound < 2)
		return 0;
	return arc4random_uniform(upper_bound);
}

/* libc's arc4random handles fork itself */
static inline void *
obm_random_area(size_t *len)
{
	*len = 0;
	return NULL;
}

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
OBM_HIDDEN void		*obm_random_area(size_t *);
#endif

#endif /* OBM_PORT_H */
