/*
 * obsdmalloc test suite.
 *
 * The suite calls the standard names (malloc, free, ...).  It is not
 * linked with the library: "make test" runs it with LD_PRELOAD set to
 * libobsdmalloc.so, which is how the library is meant to be used, and
 * again linked with the library's objects (static replacement).  The
 * runner refuses to start if malloc is not obsdmalloc's.
 *
 *   ./obmtest              run every test, each in a fresh process
 *   ./obmtest <name>       run one test in this process (used internally)
 *   ./obmtest -t name ...  run only these tests, each in a fresh process
 *   ./obmtest -l           list the tests
 *
 * Options are read once per process, so the runner re-executes itself for
 * each test with that test's environment.  A test passes when the child ends
 * the way the table says: a clean exit, SIGABRT with a given diagnostic on
 * stderr, or SIGSEGV/SIGBUS.  Every child gets a timeout, which catches
 * deadlocks.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <dlfcn.h>
#if defined(__has_include)
#if __has_include(<link.h>)
#include <link.h>		/* dl_iterate_phdr() */
#endif
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__has_include)
#if __has_include(<malloc/malloc.h>)
#include <malloc/malloc.h>	/* malloc zones (Darwin's libmalloc) */
#if __has_include(<mach/mach_init.h>)
#include <mach/mach_init.h>	/* mach_task_self, for its zone list */
#else	/* an SDK without it (PureDarwin's): what it declares */
extern mach_port_t	mach_task_self_;
#define mach_task_self()	mach_task_self_
#endif
#endif
#endif
#include "../obsdmalloc.h"

/* Not declared by every C library. */
void	*pvalloc(size_t);
void	*valloc(size_t);
void	 free_sized(void *, size_t);
void	 free_aligned_sized(void *, size_t, size_t);
/*
 * the functions only the library has, and those some C libraries lack
 * (malloc_usable_size, memalign): see obm_ext.h
 */
#include "obm_ext.h"
#include "no_core.h"

/*
 * For a test that finds, when it runs, that this machine gives it nothing
 * to check: the runner prints "skipped" and the reason.
 */
#define SKIP_STATUS	77
static inline void
skip(const char *why)
{
	fprintf(stderr, "%s\n", why);
	exit(SKIP_STATUS);
}
#if defined(__has_include)
#if __has_include("../obm_config.h")
#include "../obm_config.h"	/* OBM_HAVE_SBRK */
#endif
#endif
#ifndef OBM_HAVE_SEND
#define OBM_HAVE_SEND	0	/* else sockets need a library */
#endif
#ifndef OBM_HAVE_SIGTIMEDWAIT
#define OBM_HAVE_SIGTIMEDWAIT	0
#endif
#ifndef OBM_HAVE_SBRK
#define OBM_HAVE_SBRK	0
#endif

/*
 * Test hook, hidden in the shared library: so only the statically linked
 * suite (OBM_TEST_STATIC=1) has it.  How many times the pools have drawn
 * random bytes from the shared generator.
 */
unsigned long	obm_test_random_refills(void);
#pragma weak obm_test_random_refills
/*
 * Also hidden: the number of pools, and for pool i the address of its
 * mutex and the span of its descriptor that is in use (out[0..2]).
 */
int		obm_test_pool_layout(int, uintptr_t *);
#pragma weak obm_test_pool_layout
/* Also hidden: the pool this thread allocates from (1 and up). */
int		obm_test_thread_pool(void);
#pragma weak obm_test_thread_pool
/* Also hidden: overwrite this thread's pool number, as corruption might. */
void		obm_test_set_thread_pool(unsigned);
#pragma weak obm_test_set_thread_pool
/*
 * Also hidden: how many pools findpool() has looked into so far for blocks
 * that were not in the calling thread's own.
 */
long		obm_test_pools_searched(void);
#pragma weak obm_test_pools_searched
/* Also hidden: overwrite pool i's lock index, as heap corruption might. */
void		obm_test_set_pool_index(int, int);
#pragma weak obm_test_set_pool_index
/* Also hidden: mark the calling thread's pool busy (1) or not (0). */
void		obm_test_mark_busy(int);
#pragma weak obm_test_mark_busy
void		obm_test_lock_pool(void);
#pragma weak obm_test_lock_pool
/*
 * Also hidden: make every attempt to place a mapping at a random address
 * fail (1), as when the address space is crowded, or not (0).
 */
void		obm_test_randmap_fail(int);
#pragma weak obm_test_randmap_fail
/*
 * Also hidden: the library's next n mappings succeed and the ones after
 * them fail (n < 0: none does), and its every mprotect() (1), munmap() (2)
 * or both (3) fail or not (0), as when memory or mappings run out.  8: there
 * is no memory for a larger table of pages and large blocks.
 */
void		obm_test_nomem(long, int);
#pragma weak obm_test_nomem
/*
 * Also hidden: what the library seals, out[0..5]: the options page and
 * its length, the block of pool descriptors (guard pages included) and
 * its length, the pools' random state (the same); out[6], the size of one
 * pool's random state; and out[7..8], the process-wide generator's state (the
 * same; 0: the C library's is used).
 */
void		obm_test_sealed_areas(uintptr_t *);
#pragma weak obm_test_sealed_areas
/*
 * Also hidden: the ten secret words that this thread's pool draws its random
 * bytes with; and what is left of the range out[0] to out[1] for random
 * placement if the data segment may grow by lim from brk0.
 */
void		obm_test_pool_key(uint32_t *);
#pragma weak obm_test_pool_key
/*
 * Also hidden: overwrite how many random bytes this thread's pool has left:
 * those already drawn (0), or those in its generator (1).
 */
unsigned long	obm_test_yields(void);
#pragma weak obm_test_yields
/* Also hidden: nanosleep() fails from now on. */
void		obm_test_no_sleep(void);
#pragma weak obm_test_no_sleep
/* Also hidden: the library's clock goes on by so many ns at each look. */
void		obm_test_clock(long);
#pragma weak obm_test_clock
void		obm_test_no_abort(int);
#pragma weak obm_test_no_abort
void		obm_test_spoil_random(int);
#pragma weak obm_test_spoil_random
/*
 * Also hidden: set up another state for the process-wide generator, unused and
 * not sealed: where it is with its guard pages, and how long that is.
 */
void		obm_test_random_area(uintptr_t *);
#pragma weak obm_test_random_area
void		obm_test_data_cut(uintptr_t *, uintptr_t brk0, uintptr_t lim);
/* The same for a stack that holds the address here and may grow by gap. */
void		obm_test_stack_cut(uintptr_t *, uintptr_t here, uintptr_t gap);
#pragma weak obm_test_stack_cut
/*
 * Also hidden: before the library's next pthread call fn, run f (if not
 * NULL); the call then fails if fails is set.
 */
void		obm_test_on_pthread_call(const char *fn, void (*f)(void),
		    int fails);
#pragma weak obm_test_on_pthread_call
void		obm_test_threads_late(int);
#pragma weak obm_test_threads_late
/* Also hidden: the pools a fork child has set aside (bit n: pool n). */
uint32_t	obm_test_lost(void);
#pragma weak obm_test_lost
/* Also hidden: in the next fork child, as if the kernel had not wiped it. */
void		obm_test_not_wiped(void);
#pragma weak obm_test_not_wiped
/* Also hidden: take the lock that setup and fork() take. */
void		obm_test_lock_init(void);
#pragma weak obm_test_lock_init
/* Also hidden: how many mappings the library has made so far. */
long		obm_test_mmaps(void);
#pragma weak obm_test_mmaps
#pragma weak obm_test_data_cut
/* Also hidden: is this a set-ID program?  1, 0, or -1: cannot tell. */
int		obm_test_issetugid(void);
#pragma weak obm_test_issetugid
/* Also hidden: where pool i's cache arrays start, NULL if it has none. */
void		*obm_test_cache_arrays(unsigned);
#pragma weak obm_test_cache_arrays
/*
 * Also hidden: the slots in this thread's table of pages and large blocks,
 * out[0], and how many of them are free, out[1].
 */
void		obm_test_table(size_t *);
#pragma weak obm_test_table
/*
 * Also hidden: page i of this thread's cache of single pages, NULL when it
 * holds no more than i.
 */
void		*obm_test_cached_page(int);
#pragma weak obm_test_cached_page
/*
 * Also hidden: all the memory that belongs to a block, from out[0] to out[1]
 * (0: no such block), and what a canary would be at an address (-1: none).
 */
int		obm_test_extent(void *, uintptr_t *);
#pragma weak obm_test_extent
int		obm_test_canary(const void *);
#pragma weak obm_test_canary
void		*obm_test_record(int, void *);
#pragma weak obm_test_record
/* Also hidden: option M's current placement window (0: none yet). */
uintptr_t	obm_test_randmap_window(void);
#pragma weak obm_test_randmap_window
/* Also hidden: option M's range, out[0..1] (both 0: none). */
void		obm_test_randmap_range(uintptr_t *);
#pragma weak obm_test_randmap_range
/*
 * Also hidden: make each yield in fork()'s wait for busy pools also
 * sleep this many milliseconds, as a yield to other runnable threads
 * may take a whole time slice (Solaris).  0 = plain yields.
 */
void		obm_test_slow_yield(unsigned);
#pragma weak obm_test_slow_yield
/*
 * Also hidden: how many times the stand-in for pthread_self() allocated,
 * as MidnightBSD's libthr does while it sets itself up on its first call
 * (only with OBM_TEST_SELF_ALLOCS set).
 */
int		obm_test_self_allocs(void);
#pragma weak obm_test_self_allocs
/* and how many times it has been called */
long		obm_test_self_calls(void);
#pragma weak obm_test_self_calls
/*
 * Also hidden: the options in effect, as out[0..9]: canaries, freecheck,
 * freeunmap, guard (1 if a guard page), junk level, realloc, xmalloc,
 * pages cached, pools, random placement (M).  Returns 0 before setup.
 */
int		obm_test_options(long *);
#pragma weak obm_test_options
/*
 * Also hidden: obm_wipe_on_fork() itself (0: the kernel zeroes the range
 * in fork children), and whether the pools' random reservoir is so
 * marked (1, 0; -1 before setup).
 */
int		obm_test_wipe_on_fork(void *, size_t);
#pragma weak obm_test_wipe_on_fork
int		obm_test_reservoir_wiped(void);
#pragma weak obm_test_reservoir_wiped
/*
 * Also hidden: where the embedded arc4random keeps its state, out[0..3]
 * (its two parts and their sizes; all 0 with libc's arc4random).
 */
void		obm_test_random_state(uintptr_t *);
#pragma weak obm_test_random_state
void		obm_test_random_half_cleared(void (*)(void));
#pragma weak obm_test_random_half_cleared
void		obm_random_forked(void);
#pragma weak obm_random_forked
/* this program, as run (for tests that run it again) */
static const char *progpath = "./tests/obmtest_static";

#define TIMEOUT_SECS	60
/* with OBM_TEST_OPTIONS (make test: SU): without the page cache the
 * thread tests took up to 118 s on an 8-core aarch64 Chromebook */
#define TIMEOUT_SECS_OPTS	240

static int failures;

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "CHECK failed %s:%d: %s\n",		\
		    __FILE__, __LINE__, #cond);				\
		exit(1);						\
	}								\
} while (0)

static void
fill(unsigned char *p, size_t n, unsigned seed)
{
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = (unsigned char)(seed + i * 31);
}

static int
check_fill(const unsigned char *p, size_t n, unsigned seed)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (p[i] != (unsigned char)(seed + i * 31))
			return 0;
	return 1;
}

/* Does an access to p fault?  Tried in a child. */
static int
faults(volatile char *p)
{
	int status;
	pid_t pid = fork();

	CHECK(pid >= 0);
	if (pid == 0) {
		no_core();
		signal(SIGSEGV, SIG_DFL);
		signal(SIGBUS, SIG_DFL);
		p[0] = p[0];
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	return WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV ||
	    WTERMSIG(status) == SIGBUS);
}

/*
 * OTTO FIX (#6), found by the build matrix: with the page cache shrunk to
 * 1 or 2 slots ('<<<<<<' / '<<<<<'), unmap() indexed the big cache with an
 * uninitialised variable when freeing a 33-512 page block.  Shown reliably
 * by the -ftrivial-auto-var-init=pattern build (tests/ottotest_pattern).
 */
static void
t_bigcache_tiny(void)
{
	int i;

	for (i = 0; i < 200; i++) {
		size_t sz = (size_t)(33 + i % 400) * 4096;
		char *p = malloc(sz), *q = malloc(sz / 2);

		CHECK(p != NULL && q != NULL);
		memset(p, 1, sz);
		free(p);
		free(q);
	}
}

/*
 * Code that runs late at exit -- a destructor that runs after every other
 * one, or a thread still busy -- can keep allocating.
 */
static volatile int late_check_armed;

__attribute__((destructor(101)))	/* runs after default destructors */
static void
late_check(void)
{
	char *p, *q;

	if (!late_check_armed)
		return;
	p = malloc(5000);
	q = malloc(10);
	if (p == NULL || q == NULL)
		_exit(4);
	memset(p, 1, 5000);
	free(p);
	free(q);
	_exit(0);		/* the expected way out */
}

static void
t_alloc_after_destructor(void)
{
	free(malloc(100));	/* nothing live at exit */
	late_check_armed = 1;
	exit(3);			/* 3 if late_check never ran */
}

static void *
busy(void *arg)
{
	size_t n = (size_t)(uintptr_t)arg;

	for (;;) {
		n = (n * 1103515245 + 12345) & 0xfffff;
		free(malloc(n % 300000 + 1));
	}
	return NULL;
}

/* exit() while other threads are allocating must still exit cleanly. */
static void
t_exit_while_busy(void)
{
	int i, status;

	for (i = 0; i < 20; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			pthread_t t;
			int k;

			for (k = 0; k < 8; k++)
				pthread_create(&t, NULL, busy,
				    (void *)(uintptr_t)(k + 1));
			usleep(20000);
			exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
}

/* ---------------------------------------------------------------- basic */

static void
t_small_sizes(void)
{
	size_t sz;
	unsigned char *p;

	for (sz = 1; sz <= 4096; sz++) {
		p = malloc(sz);
		CHECK(p != NULL);
		CHECK(((uintptr_t)p & 15) == 0 || sz < 16);
		fill(p, sz, (unsigned)sz);
		CHECK(check_fill(p, sz, (unsigned)sz));
		free(p);
	}
}

static void
t_large_sizes(void)
{
	static const size_t sizes[] = { 4097, 8191, 8192, 65536, 100000,
	    1 << 20, (1 << 24) + 3 };
	size_t i;
	unsigned char *p;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		p = malloc(sizes[i]);
		CHECK(p != NULL);
		fill(p, sizes[i], (unsigned)i);
		CHECK(check_fill(p, sizes[i], (unsigned)i));
		free(p);
	}
}

static void
t_many_live(void)
{
	enum { N = 20000 };
	static unsigned char *v[N];
	int i;

	for (i = 0; i < N; i++) {
		size_t sz = 1 + (i * 7919) % 3000;
		v[i] = malloc(sz);
		CHECK(v[i] != NULL);
		fill(v[i], sz, (unsigned)i);
	}
	for (i = 0; i < N; i++) {
		size_t sz = 1 + (i * 7919) % 3000;
		CHECK(check_fill(v[i], sz, (unsigned)i));
		free(v[i]);
	}
}

/*
 * Which free chunk of a page malloc() returns is random: nobody can tell
 * where the next block will be.  The free chunks are found in groups of 16
 * (MALLOC_BITS): both the first group used on a page, and the first chunk
 * used of a group, must differ.  By chance, 1 in 16 would be the lowest.
 */
static void
t_chunk_choice_random(void)
{
	enum { GROUP = 16, PAGES = 24, CHUNK = 16 };
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), ngroups, i, c;
	static uintptr_t page[2 * PAGES];
	unsigned char *seen;
	int n = 0, k, groups = 0, low_chunk = 0, low_group = 0;

	ngroups = pg / CHUNK / GROUP;
	seen = calloc(2 * PAGES, ngroups);
	CHECK(seen != NULL);
	for (i = 0; i < PAGES * (pg / CHUNK); i++) {
		uintptr_t p = (uintptr_t)malloc(CHUNK);

		CHECK(p != 0);
		for (k = 0; k < n; k++)
			if (page[k] == (p & ~(pg - 1)))
				break;
		c = (p & (pg - 1)) / CHUNK;
		if (k == n) {
			if (n == 2 * PAGES)
				break;
			page[n++] = p & ~(pg - 1);
			low_group += c / GROUP == 0;
		}
		if (!seen[k * ngroups + c / GROUP]) {
			seen[k * ngroups + c / GROUP] = 1;
			groups++;
			low_chunk += c % GROUP == 0;
		}
	}
	if (low_chunk >= groups / 2 || low_group >= n / 2)
		fprintf(stderr, "the lowest chunk came first in %d of %d "
		    "groups, the lowest group in %d of %d pages\n", low_chunk,
		    groups, low_group, n);
	CHECK(n >= PAGES / 2 && low_chunk < groups / 2 && low_group < n / 2);
}

static void
t_malloc0_unique(void)
{
	void *a = malloc(0), *b = malloc(0);

	CHECK(a != NULL && b != NULL && a != b);
	free(a);
	free(b);
}

static void
t_malloc0_faults(void)
{
	volatile char *p = malloc(0);

	CHECK(p != NULL);
	(void)*p;			/* must fault: PROT_NONE page */
}

static void
t_malloc_huge_enomem(void)
{
	errno = 0;
	CHECK(malloc(SIZE_MAX) == NULL);
	CHECK(errno == ENOMEM);
}

static void
t_free_null(void)
{
	free(NULL);
	free(malloc(1));
	free(NULL);
}

static void
t_errno_preserved(void)
{
	void *p;

	errno = 1234;
	p = malloc(100);
	CHECK(p != NULL && errno == 1234);
	free(p);
	CHECK(errno == 1234);
}

/*
 * OBM FIX (#48): a thread sees the library's errors in its own errno.  The
 * library was built without what makes illumos' errno the thread's own.
 */
static void *
errno_thread(void *arg)
{
	/* the library refuses the first by itself, the kernel the second */
	volatile size_t most = SIZE_MAX - 100, huge = SIZE_MAX / 2;
	void *p, *q = NULL;

	(void)arg;
	errno = 0;
	p = malloc(most);
	CHECK(p == NULL && errno == ENOMEM);
	errno = 0;
	p = calloc(most, 2);
	CHECK(p == NULL && errno == ENOMEM);
	errno = 0;
	p = malloc(huge);
	CHECK(p == NULL && errno == ENOMEM);
	CHECK(posix_memalign(&q, 4096, most) == ENOMEM && q == NULL);
	CHECK(posix_memalign(&q, 4096, huge) == ENOMEM && q == NULL);
	errno = EDOM;
	p = malloc(100);
	CHECK(p != NULL);
	free(p);
	CHECK(errno == EDOM);
	return NULL;
}

static void
t_errno_in_thread(void)
{
	pthread_t t;

	CHECK(pthread_create(&t, NULL, errno_thread, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
}

static void
t_calloc_zeroed(void)
{
	size_t n;
	unsigned char *p;

	for (n = 1; n < 200000; n = n * 3 + 1) {
		size_t i;

		/* dirty some memory first so reuse would show */
		p = malloc(n);
		memset(p, 0xa5, n);
		free(p);
		p = calloc(n, 1);
		CHECK(p != NULL);
		for (i = 0; i < n; i++)
			CHECK(p[i] == 0);
		free(p);
	}
}

/*
 * The product must be small again: until 2026-12-31 it was still too large to
 * be had, and the test passed without the check for the overflow.
 */
static volatile size_t times_16_is_96 = SIZE_MAX / 16 + 1 + 6;

static void
t_calloc_overflow(void)
{
	errno = 0;
	CHECK(calloc(SIZE_MAX / 2, 3) == NULL);
	CHECK(errno == ENOMEM);
	errno = 0;
	CHECK(calloc(times_16_is_96, 16) == NULL && errno == ENOMEM);
	errno = 0;
	CHECK(calloc(16, times_16_is_96) == NULL && errno == ENOMEM);
}

static void
t_realloc_preserves(void)
{
	static const size_t sizes[] = { 1, 15, 16, 17, 100, 2048, 2049,
	    4095, 4096, 4097, 10000, 65536, 300000, 40, 70000, 3 };
	size_t i, n = sizeof(sizes) / sizeof(sizes[0]);
	unsigned char *p = malloc(sizes[0]);

	fill(p, sizes[0], 7);
	for (i = 1; i < n; i++) {
		size_t keep = sizes[i - 1] < sizes[i] ? sizes[i - 1] : sizes[i];

		p = realloc(p, sizes[i]);
		CHECK(p != NULL);
		CHECK(check_fill(p, keep, 7));
		fill(p, sizes[i], 7);
	}
	free(p);
}

static void
t_realloc_null(void)
{
	char *p = realloc(NULL, 50);

	CHECK(p != NULL);
	memset(p, 1, 50);
	free(p);
}

/*
 * Growing a large allocation in place must never clobber a mapping that
 * already sits right after it (checks the __MAP_NOREPLACE shim).
 */
/*
 * Map len bytes exactly at addr, without replacing anything already
 * there; MAP_FAILED if that is not possible.  Uses the flag that says so
 * where the system has one: plain hints are not followed under address
 * space randomisation (FreeBSD's ASLR, found on the FreeBSD host).
 */
#if defined(MAP_EXCL)
#define EXACT_MAP	(MAP_FIXED | MAP_EXCL)		/* FreeBSD */
#elif defined(MAP_FIXED_NOREPLACE)
#define EXACT_MAP	MAP_FIXED_NOREPLACE		/* Linux 4.17 */
#elif defined(MAP_TRYFIXED)
#define EXACT_MAP	MAP_TRYFIXED	/* a hint, followed where free (DragonFly) */
#else
#define EXACT_MAP	0				/* a hint only */
#endif

static void *
map_at(void *addr, size_t len)
{
	void *q = mmap(addr, len, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE | EXACT_MAP, -1, 0);

	if (q != MAP_FAILED && q != addr) {	/* a hint, not followed */
		munmap(q, len);
		q = MAP_FAILED;
	}
	return q;
}

static void
t_realloc_no_clobber(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t sz = 16 * pg, i;		/* single pages come in batches */
	unsigned char *p = NULL, *s = MAP_FAILED;
	int try;

	/*
	 * Get a sentinel page mapped directly after a fresh 16-page block.
	 * Depending on how the kernel lays out mappings, either map the
	 * sentinel at the block's end, or map it first and hope the next
	 * block lands right below it.  Failed attempts stay allocated so
	 * they are not reused.
	 */
	for (try = 0; try < 256; try++) {
		unsigned char *q;

		p = malloc(sz);
		CHECK(p != NULL);
		q = map_at(p + sz, pg);
		if (q != MAP_FAILED) {
			s = q;
			break;
		}
		q = mmap(NULL, pg, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(q != MAP_FAILED);
		p = malloc(sz);
		CHECK(p != NULL);
		if (p + sz == q) {
			s = q;
			break;
		}
	}
	CHECK(s != MAP_FAILED);		/* could not set up the layout */
	fill(p, sz, 3);
	memset(s, 0xab, pg);
	p = realloc(p, 16 * sz);
	CHECK(p != NULL);
	CHECK(check_fill(p, sz, 3));
	for (i = 0; i < pg; i++)
		CHECK(s[i] == 0xab);
	free(p);
	munmap(s, pg);
}

/* ... but when the space after the block is free, it does grow in place. */
static void
t_realloc_grows_in_place(void)
{
	size_t sz = 16 * (size_t)sysconf(_SC_PAGESIZE);
	int try;

	(void)malloc(1);	/* allocator metadata exists from here on */
	for (try = 0; try < 256; try++) {
		unsigned char *p, *q, *r;

		/*
		 * Kernels that place mappings top-down leave no room after a
		 * fresh block, so make some: reserve three blocks' worth,
		 * free the low two, let malloc map into that hole, then free
		 * the top block above it.
		 */
		r = mmap(NULL, 3 * sz, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(r != MAP_FAILED);
		munmap(r, 2 * sz);
		p = malloc(sz);
		CHECK(p != NULL);
		munmap(r + 2 * sz, sz);
		/* are the pages after it free?  probe by mapping, then undo */
		q = map_at(p + sz, sz);
		if (q == MAP_FAILED)
			continue;	/* occupied; leak p and try again */
		munmap(q, sz);
		fill(p, sz, 5);
		q = realloc(p, 2 * sz);
		CHECK(q != NULL && check_fill(q, sz, 5));
		/*
		 * Built as if the kernel could not refuse to replace a
		 * mapping (libobm_hintonly.so), growing in place has only an
		 * address hint, which ASLR may ignore (FreeBSD): then moving
		 * is right.  Everywhere else it must grow in place.
		 */
		if (getenv("OBM_TEST_HINT_ONLY") == NULL)
			CHECK(q == p);
		free(q);
		return;
	}
	CHECK(!"no block with free space after it");
}

static void
t_memalign(void)
{
	size_t al, sz;

	for (al = sizeof(void *); al <= (1 << 22); al <<= 1)
		for (sz = 1; sz <= (1 << 18); sz = sz * 5 + 3) {
			void *p = NULL;

			CHECK(posix_memalign(&p, al, sz) == 0);
			CHECK(p != NULL && ((uintptr_t)p & (al - 1)) == 0);
			memset(p, 0x5a, sz);
			free(p);
		}
}

static void
t_memalign_invalid(void)
{
	void *p = (void *)1;

	CHECK(posix_memalign(&p, 3, 10) == EINVAL);
	CHECK(posix_memalign(&p, sizeof(void *) / 2, 10) == EINVAL);
	CHECK(p == (void *)1);
}

/*
 * OTTO FIX (#9): C17 and C23 dropped C11's rule that the size be a multiple
 * of the alignment, and glibc never enforced it; upstream still returned
 * EINVAL, breaking callers written for those.  Any size now works; a bad
 * alignment is still EINVAL.
 */
static void
t_aligned_alloc(void)
{
	static const size_t cases[][2] = {
		{ 64, 640 }, { 64, 100 }, { 16, 17 }, { 4096, 1 },
		{ 8192, 5000 }, { 1 << 20, 3 }, { 1, 0 }, { 2, 3 },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		size_t al = cases[i][0], sz = cases[i][1];
		char *p = aligned_alloc(al, sz);

		CHECK(p != NULL && ((uintptr_t)p & (al - 1)) == 0);
		CHECK(malloc_usable_size(p) >= sz);
		memset(p, 0x77, sz);
		free(p);
	}
	errno = 0;
	CHECK(aligned_alloc(48, 96) == NULL && errno == EINVAL);
	errno = 0;
	CHECK(aligned_alloc(0, 16) == NULL && errno == EINVAL);
}

/*
 * OTTO FIX (#8): calling malloc again on a thread that is already inside
 * it (here: from a signal handler) used to deadlock silently on the pool
 * mutex, because the lock is taken before upstream's recursion check.  It
 * now aborts with "recursive call".
 */
static volatile sig_atomic_t reenter_signals;

static void
reenter(int sig)
{
	(void)sig;
	reenter_signals++;
	free(malloc(100));
}

/*
 * Ends when a signal lands inside malloc or free, the handler re-enters,
 * and the library aborts.  The test counts signals, not loop iterations:
 * with a fixed number of iterations it failed now and then on a FreeBSD
 * 15.1 VM among other busy VMs (1 of 60 runs, 2026-12-05), when too few
 * signals came for one to land inside the allocator.  Now only
 * REENTRY_SIGNALS signals without a re-entry fail it, and a slow or
 * stalled timer only makes it take longer (the runner's alarm bounds it).
 */
#define REENTRY_SIGNALS	500

/*
 * Where there is no ITIMER_PROF (GNU/Hurd: setitimer() fails with ENOSYS
 * for it), a thread sends the SIGPROFs to the main thread instead, every
 * 10 ms.  Before, the test ignored the failure and looped without a
 * signal until the runner's alarm killed it.  ITIMER_REAL is no
 * substitute: its SIGALRM is the runner's watchdog.
 */
static pthread_t reentry_target;

static void *
reentry_ticker(void *arg)
{
	struct timespec ts = { 0, 10000000 };

	(void)arg;
	for (;;) {
		nanosleep(&ts, NULL);
		pthread_kill(reentry_target, SIGPROF);
	}
	return NULL;
}

static void
t_signal_reentry(void)
{
	struct itimerval it = { { 0, 10000 }, { 0, 10000 } };
	struct sigaction sa;
	sig_atomic_t seen = 0;
	unsigned long i;
	int ticker = 0;
	pthread_t t;

	/* CPU-time timer: the runner's alarm() stays as the hang watchdog,
	 * and a thread blocked on a lock gets no further SIGPROFs.  10 ms,
	 * one clock tick at hz=100: below that, FreeBSD 15.1 (VM, hz=100)
	 * sometimes stopped the timer after one or two signals (5 of 300
	 * runs at 50 us).  No kernel sends SIGPROF more often than its clock
	 * ticks anyway.  OBM_TEST_REENTRY_TICKER=1 uses the thread anyway,
	 * so that it is tested where ITIMER_PROF works too.
	 * sigaction(), not signal(): illumos' and Solaris' signal() resets
	 * the handler after one signal, so when the first SIGPROF landed
	 * outside malloc, the second killed the test (1 to 2 runs in 100 on
	 * OpenIndiana, 2026-12-22). */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = reenter;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGPROF, &sa, NULL) == 0);
	if (getenv("OBM_TEST_REENTRY_TICKER") != NULL ||
	    setitimer(ITIMER_PROF, &it, NULL) != 0) {
		sigset_t set;

		/* only the main thread takes SIGPROF */
		sigemptyset(&set);
		sigaddset(&set, SIGPROF);
		reentry_target = pthread_self();
		pthread_sigmask(SIG_BLOCK, &set, NULL);
		CHECK(pthread_create(&t, NULL, reentry_ticker, NULL) == 0);
		pthread_sigmask(SIG_UNBLOCK, &set, NULL);
		ticker = 1;
	}
	for (i = 0; reenter_signals < REENTRY_SIGNALS; i++) {
		free(malloc(1 + (size_t)(i % 5000)));
		if (!ticker && (i & 0xfffff) == 0xfffff) {
			/* no signal for 2^20 rounds: the timer stalled */
			if (reenter_signals == seen)
				setitimer(ITIMER_PROF, &it, NULL);
			seen = reenter_signals;
		}
	}
	fprintf(stderr, "%d signals, none re-entered malloc\n",
	    (int)reenter_signals);
	CHECK(0);
}

static void
t_recallocarray(void)
{
	unsigned char *p = calloc(10, 4);
	size_t i;

	fill(p, 40, 9);
	p = recallocarray(p, 10, 1000, 4);
	CHECK(p != NULL);
	CHECK(check_fill(p, 40, 9));
	for (i = 40; i < 4000; i++)
		CHECK(p[i] == 0);
	p = recallocarray(p, 1000, 5, 4);
	CHECK(p != NULL && check_fill(p, 20, 9));
	free(p);
	errno = 0;
	CHECK(recallocarray(NULL, 0, SIZE_MAX / 2, 3) == NULL);
	CHECK(errno == ENOMEM);
	errno = 0;
	CHECK(recallocarray(NULL, 0, times_16_is_96, 16) == NULL);
	CHECK(errno == ENOMEM);
}

/*
 * OTTO FIX (#1), found by fuzzing upstream rev 1.303: posix_memalign() and
 * aligned_alloc() round small requests up (1282 bytes at 4096 alignment
 * became a 4096-byte block), and recallocarray() then rejected the correct
 * old size and aborted.  The man page allows the size of any earlier
 * allocation.
 */
static void
t_recallocarray_memalign(void)
{
	static const size_t cases[][2] = {	/* alignment, size */
		{ 4096, 1282 }, { 4096, 1 }, { 2048, 600 }, { 64, 3 },
		{ 8192, 100 }, { 65536, 3000 }, { 4096, 3000 }, { 16, 2500 },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		size_t al = cases[i][0], sz = cases[i][1];
		unsigned char *p = NULL;
		size_t j;

		CHECK(posix_memalign((void **)&p, al, sz) == 0);
		fill(p, sz, 4);
		p = recallocarray(p, sz, sz + 5000, 1);
		CHECK(p != NULL && check_fill(p, sz, 4));
		for (j = sz; j < sz + 5000; j++)
			CHECK(p[j] == 0);
		free(p);

		p = aligned_alloc(al, al * ((sz + al - 1) / al));
		CHECK(p != NULL);
		p = recallocarray(p, al * ((sz + al - 1) / al), 7, 1);
		CHECK(p != NULL);
		free(p);
	}
}

/* OTTO FIX (#1), found by fuzzing: zero-size aligned requests too. */
static void
t_recallocarray_aligned_zero(void)
{
	void *p = aligned_alloc(256, 0);

	CHECK(p != NULL);
	p = recallocarray(p, 0, 10, 1);
	CHECK(p != NULL);
	free(p);
}

/*
 * OTTO FIX (#5), found by fuzzing: realloc() may shrink a large block in
 * place and keep its old recorded size (so the spare pages are unmapped
 * later).  recallocarray() with the new, correct size then failed
 * upstream's "at least half the recorded size" check: 8438 -> 4097 has a
 * recorded 8438, half of which is 4219.
 */
static void
t_recallocarray_after_shrink(void)
{
	static const size_t cases[][2] = {	/* from, to */
		{ 8438, 4097 }, { 66306, 32769 }, { 149829, 74150 },
		{ 1 << 20, (1 << 19) + 1 },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		unsigned char *p = malloc(cases[i][0]);

		fill(p, cases[i][0], 2);
		p = realloc(p, cases[i][1]);
		CHECK(p != NULL && check_fill(p, cases[i][1], 2));
		p = recallocarray(p, cases[i][1], cases[i][1] + 1, 1);
		CHECK(p != NULL && check_fill(p, cases[i][1], 2));
		CHECK(p[cases[i][1]] == 0);
		free(p);
	}
}

/* With canaries, aligned chunks get the same overflow check as malloc. */
static void
t_memalign_canary_exact(void)
{
	void *p = NULL;

	CHECK(posix_memalign(&p, 1024, 100) == 0);
	CHECK(malloc_usable_size(p) == 100);
	free(p);
}

static void
t_memalign_canary_overflow(void)
{
	char *p = NULL;

	CHECK(posix_memalign((void **)&p, 1024, 100) == 0);
	p[100] ^= 0xff;		/* always differs from the canary */
	free(p);
}

/* The misuse checks that remain: an old size larger than the block ... */
static void
t_recallocarray_oldsize_too_big(void)
{
	char *p = malloc(100000);

	(void)recallocarray(p, 200000, 300000, 1);
}

/* ... or far smaller than a block bigger than a page. */
static void
t_recallocarray_oldsize_too_small(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	char *p = malloc(25 * pg);	/* many pages, a guard page or not */

	(void)recallocarray(p, 100, 75 * pg, 1);
}

/*
 * OBM FIX (#24): with guard pages, a block of two pages and its guard
 * passed for one that realloc() had shrunk in place, which never happens
 * with guard pages, and any old size was accepted.
 */
static void
t_recallocarray_oldsize_too_small_guard(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	char *p = malloc(pg + 100);

	(void)recallocarray(p, 100, 10 * pg, 1);
}

static void
t_freezero(void)
{
	char *p = malloc(100), *q = malloc(100000);

	memset(p, 1, 100);
	memset(q, 1, 100000);
	freezero(p, 100);
	freezero(q, 100000);
	freezero(NULL, 10);
}

static void
t_conceal(void)
{
	unsigned char *p = malloc_conceal(300), *q;
	size_t i;

	CHECK(p != NULL);
	fill(p, 300, 1);
	q = calloc_conceal(100, 100);
	CHECK(q != NULL);
	for (i = 0; i < 10000; i++)
		CHECK(q[i] == 0);
	p = realloc(p, 5000);
	CHECK(p != NULL && check_fill(p, 300, 1));
	free(p);
	free(q);
}

/* --------------------------------------------------------- usable size */

static void
t_usable_size(void)
{
	static const size_t sizes[] = { 1, 7, 16, 100, 1000, 2048, 2049,
	    4000, 4096, 5000, 100000 };
	size_t i;

	CHECK(malloc_usable_size(NULL) == 0);
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		unsigned char *p = malloc(sizes[i]);
		size_t u = malloc_usable_size(p);

		CHECK(u >= sizes[i]);
		memset(p, 0x11, u);	/* all of it really is usable */
		free(p);
	}
	{
		void *z = malloc(0);
		CHECK(malloc_usable_size(z) == 0);
		free(z);
	}
}

/*
 * Every byte malloc_usable_size() reports belongs to the program, so
 * realloc must keep all of them, also when it moves the block.  SQLite
 * sizes its arrays by malloc_usable_size(); it lost the last VDBE op
 * (OP_Halt) when realloc copied only the requested size, and ran off
 * the end of its program (Firefox, FreeBSD).
 */
static void
t_usable_survives_realloc(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t sizes[] = { 100, 1000, 2000, pg / 2 + 1, pg - 100, pg - 1,
	    pg + 1, 2 * pg - 24, 8160, 3 * pg + 5, 16 * pg + 123 };
	size_t n, i;

	for (n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++) {
		unsigned char *p = malloc(sizes[n]), *q, *next;
		size_t u;

		CHECK(p != NULL);
		u = malloc_usable_size(p);
		CHECK(u >= sizes[n]);
		for (i = 0; i < u; i++)
			p[i] = (unsigned char)(i * 7 + 1);
		/* occupy the page after the block, so it can't grow there */
		next = map_at((void *)(((uintptr_t)p + u + pg - 1) &
		    ~(uintptr_t)(pg - 1)), pg);
		q = realloc(p, 4 * u + pg);
		CHECK(q != NULL);
		for (i = 0; i < u; i++)
			CHECK(q[i] == (unsigned char)(i * 7 + 1));
		free(q);
		if (next != MAP_FAILED)
			munmap(next, pg);
	}
}

/* With canaries, bytes past the request are canary, so report exactly. */
static void
t_usable_size_canaries(void)
{
	static const size_t sizes[] = { 1, 7, 16, 100, 1000, 2048, 2049,
	    4000, 4096, 5000, 100000 };
	size_t i;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		unsigned char *p = malloc(sizes[i]);
		size_t u;

		CHECK(malloc_usable_size(p) == sizes[i]);
		/*
		 * A shrinking realloc may keep the old block and its old
		 * size; what matters is that every reported byte can be
		 * written without tripping the canary check in free().
		 */
		p = realloc(p, sizes[i] / 2 + 1);
		u = malloc_usable_size(p);
		CHECK(u >= sizes[i] / 2 + 1 && u <= sizes[i]);
		memset(p, 0x11, u);
		free(p);
	}
}

static void
t_usable_size_freed(void)
{
	char *keep = malloc(64), *p = malloc(64);

	free(p);		/* p now waits in the delayed-free list */
	(void)malloc_usable_size(p);
	free(keep);
}

static void
t_usable_size_aligned(void)
{
	void *p = NULL;

	CHECK(posix_memalign(&p, 8192, 3000) == 0);
	CHECK(malloc_usable_size(p) >= 3000);
	memset(p, 0, malloc_usable_size(p));
	free(p);
}

static void
t_usable_size_bogus(void)
{
	char *p = malloc(64);

	(void)malloc_usable_size(p + 16);
}

/* ------------------------------------------------- error detection */

static void
t_double_free_F(void)
{
	void *p = malloc(32);

	free(p);
	free(p);
}

/*
 * OBM FIX (#46): this was reported as "canary corrupted", since OBM FIX #40
 * overwrites the canary of a freed block.  Large enough that not every byte
 * is filled when it is freed: that gave a hint, "(double free?)".
 */
static void
t_double_free_canary(void)
{
	void *p = malloc(200);

	free(p);
	free(p);
}

/* Default options: caught at the latest when p leaves the delayed list. */
static void
t_double_free_default(void)
{
	enum { N = 1000 };
	static void *v[N];
	void *p;
	int i;

	for (i = 0; i < N; i++)
		v[i] = malloc(32);
	p = malloc(32);
	free(p);
	free(p);
	for (i = 0; i < N; i++)
		free(v[i]);
}

/*
 * OTTO FIX (#2): a double free inside the delayed-free window is caught at
 * once with default options.  Upstream only caught it when both frees
 * happened to pick the same one of 16 slots, or later, and missed it
 * entirely if the chunk was handed out again in between.
 */
static void
t_double_free_immediate(void)
{
	int i, status;

	/* each child double-frees once and then carries on as if fine */
	for (i = 0; i < 32; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			void *p = malloc(32);

			free(p);
			free(p);
			_exit(0);	/* not caught */
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	}
}

/* Upstream returned a freed chunk as live when the new size fit in it. */
static void
t_realloc_after_free(void)
{
	char *keep = malloc(32), *p = malloc(32);

	free(p);
	p = realloc(p, 30);
	free(keep);
}

static void
t_freezero_after_free(void)
{
	char *p = malloc(32);

	free(p);
	freezero(p, 32);
}

static void
t_recallocarray_after_free(void)
{
	char *p = malloc(32);

	free(p);
	(void)recallocarray(p, 32, 33, 1);
}

/*
 * Which mappings stay out of core dumps: Linux says so in
 * /proc/self/smaps, FreeBSD in the sysctl kern.proc.vmmap.  Elsewhere
 * (DragonFly) conceal_nodump writes a core file and searches it.  Where a
 * mapping cannot be excluded at all, there is no conceal_nodump.
 */
#if defined(MAP_NOCORE) && !defined(__linux__)
#include <sys/param.h>
#include <sys/sysctl.h>
#if defined(KERN_PROC_VMMAP)
#include <sys/user.h>
#endif
#endif
#if defined(OBM_TEST_CORE_FILE)
/* the core file method, tested where it is not needed */
#elif defined(__linux__)
#define HAVE_NOT_DUMPED
/* Is every mapping that contains [p, p+len) marked "dd" (no dump)? */
static int
not_dumped(void *p, size_t len)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	char line[512];
	uintptr_t lo = 0, hi = 0, a = (uintptr_t)p;
	int in = 0, result = -1;

	CHECK(f != NULL);
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned long s, e;

		if (sscanf(line, "%lx-%lx ", &s, &e) == 2) {
			lo = s;
			hi = e;
			in = a >= lo && a < hi;
			continue;
		}
		if (in && strncmp(line, "VmFlags:", 8) == 0) {
			result = strstr(line, " dd") != NULL;
			if (!result || a + len <= hi)
				break;
			a = hi;		/* continues in the next mapping */
		}
	}
	fclose(f);
	return result == 1;
}
#elif defined(MAP_NOCORE) && defined(KERN_PROC_VMMAP) && \
    defined(KVME_FLAG_NOCOREDUMP)
#define HAVE_NOT_DUMPED
/* The same, from the kernel's list of this process's mappings. */
static int
not_dumped(void *p, size_t len)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)getpid() };
	uintptr_t a = (uintptr_t)p, end = a + len;
	size_t sz = (size_t)16 << 20, off = 0;
	char *buf = mmap(NULL, sz, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	size_t cap = sz;
	int result = 1;

	CHECK(buf != MAP_FAILED);
	CHECK(sysctl(mib, 4, buf, &sz, NULL, 0) == 0);
	/* in address order; each record says how long it is */
	while (off < sz && a < end) {
		struct kinfo_vmentry *e = (struct kinfo_vmentry *)(buf + off);

		if (e->kve_structsize <= 0)
			break;
		if (a >= e->kve_start && a < e->kve_end) {
			if (!(e->kve_flags & KVME_FLAG_NOCOREDUMP))
				result = 0;
			a = e->kve_end;
		}
		off += (size_t)e->kve_structsize;
	}
	CHECK(a >= end);		/* all of it was found */
	munmap(buf, cap);
	return result;
}
#endif

#ifdef HAVE_NOT_DUMPED
/*
 * OTTO FIX (#3): memory from malloc_conceal() stays out of core dumps,
 * as on OpenBSD (MAP_CONCEAL); and ordinary memory is still dumped.
 */
static void
t_conceal_nodump(void)
{
	static const size_t sizes[] = { 10, 2000, 3000, 5000, 1 << 20 };
	size_t i;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		char *p = malloc_conceal(sizes[i]);
		char *q = malloc(sizes[i]);

		CHECK(p != NULL && q != NULL);
		CHECK(not_dumped(p, sizes[i]));
		CHECK(!not_dumped(q, sizes[i]));
		p = realloc(p, sizes[i] * 3);	/* still concealed */
		CHECK(not_dumped(p, sizes[i] * 3));
		free(p);
		free(q);
	}
}
#elif defined(MAP_NOCORE) || defined(MAP_CONCEAL) || defined(MADV_DONTDUMP)
#define HAVE_CORE_FILE
#include <dirent.h>

/* 32 bytes that are nowhere in memory but where they are written */
static void
core_mark(volatile unsigned char *p, int which)
{
	int i;

	for (i = 0; i < 32; i++)
		p[i] = (unsigned char)(which * 37 + i * 101 + 11);
}

static int
core_has_mark(const unsigned char *core, size_t len, int which)
{
	size_t at;
	int i;

	for (at = 0; at + 32 <= len; at++) {
		for (i = 0; i < 32; i++)
			if (core[at + i] !=
			    (unsigned char)(which * 37 + i * 101 + 11))
				break;
		if (i == 32)
			return 1;
	}
	return 0;
}

/*
 * Fork a child that calls fill() and aborts, in a directory of its own, and
 * have look() search each core file there.
 */
static pid_t (*core_fork)(void) = fork;

static void
search_core_files(void (*fill)(void),
    void (*look)(const unsigned char *, size_t))
{
	char dir[] = "/tmp/obmcoreXXXXXX", path[sizeof(dir) + 300];
	struct rlimit rl;
	struct dirent *e;
	int fd, status, files = 0;
	off_t len;
	pid_t pid;
	DIR *d;

	CHECK(getrlimit(RLIMIT_CORE, &rl) == 0);
	if (rl.rlim_max == 0)
		skip("core dumps are off: ulimit -c is 0");
	CHECK(mkdtemp(dir) != NULL);
	pid = core_fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		rl.rlim_cur = rl.rlim_max;
		if (setrlimit(RLIMIT_CORE, &rl) != 0 || chdir(dir) != 0)
			_exit(1);
		fill();
		signal(SIGABRT, SIG_DFL);
		raise(SIGABRT);
		_exit(1);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	d = opendir(dir);
	CHECK(d != NULL);
	while ((e = readdir(d)) != NULL) {
		unsigned char *core;

		if (e->d_name[0] == '.')
			continue;
		files++;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		fd = open(path, O_RDONLY);
		CHECK(fd != -1);
		len = lseek(fd, 0, SEEK_END);
		core = mmap(NULL, (size_t)len, PROT_READ, MAP_PRIVATE, fd, 0);
		close(fd);
		unlink(path);
		rmdir(dir);	/* also if a CHECK in look() fails */
		CHECK(core != MAP_FAILED);
		look(core, (size_t)len);
		munmap(core, (size_t)len);
	}
	closedir(d);
	rmdir(dir);
	if (files == 0)
		skip("the system wrote no core file into /tmp");
}

enum { CORE_SIZES = 5 };

static void
fill_conceal(void)
{
	static const size_t sizes[CORE_SIZES] =
	    { 40, 2000, 3000, 5000, 1 << 20 };
	int i;

	for (i = 0; i < CORE_SIZES; i++) {
		char *p = malloc_conceal(sizes[i]);
		char *q = malloc(sizes[i]);

		if (p == NULL || q == NULL)
			_exit(1);
		core_mark((unsigned char *)q, i);
		core_mark((unsigned char *)p, CORE_SIZES + i);
		p = realloc(p, sizes[i] * 3);	/* still concealed */
		if (p == NULL)
			_exit(1);
		core_mark((unsigned char *)p, 2 * CORE_SIZES + i);
	}
}

static void
look_conceal(const unsigned char *core, size_t len)
{
	int i;

	/* from before the fork: Solaris' children do not inherit the mark */
	CHECK(!core_has_mark(core, len, 3 * CORE_SIZES));
	CHECK(!core_has_mark(core, len, 3 * CORE_SIZES + 1));

	for (i = 0; i < CORE_SIZES; i++) {
		CHECK(core_has_mark(core, len, i));
		CHECK(!core_has_mark(core, len, CORE_SIZES + i));
		CHECK(!core_has_mark(core, len, 2 * CORE_SIZES + i));
	}
}

/* The same as above, read from the core file of a child that aborts. */
static void
t_conceal_nodump(void)
{
	unsigned char *small = malloc_conceal(40);
	unsigned char *large = malloc_conceal(100000);

	CHECK(small != NULL && large != NULL);
	core_mark(small, 3 * CORE_SIZES);
	core_mark(large, 3 * CORE_SIZES + 1);
	search_core_files(fill_conceal, look_conceal);
}
#endif

static void
t_free_interior_chunk(void)
{
	char *p = malloc(64);

	free(p + 16);
}

static void
t_free_misaligned_chunk(void)
{
	char *p = malloc(64);

	free(p + 1);
}

static void
t_free_stack(void)
{
	char buf[64];

	free(malloc(1));
	free(buf);
}

static void
t_free_page0(void)
{
	free(malloc(1));
	free((void *)1);
}

static void
t_free_large_interior(void)
{
	char *p = malloc(100000);

	free(p + 8192);
}

static void
t_free_moved_interior(void)
{
	/*
	 * between half a page and a page: shifted towards the page end (a
	 * size, not 3000: that is a chunk where pages are 16K)
	 */
	char *p = malloc((size_t)sysconf(_SC_PAGESIZE) * 3 / 4);

	free(p - 16);
}

/* Memory that never came from malloc: an mmap()ed page. */
static void
t_free_mmap_pointer(void)
{
	char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);

	CHECK(p != MAP_FAILED);
	free(malloc(1));
	free(p);
}

static void
t_overflow_canary(void)
{
	char *p = malloc(20);

	p[20] ^= 0xff;		/* always differs from the canary */
	free(p);
}

static void
t_overflow_canary_large(void)
{
	char *p = malloc(5000);

	p[5000] ^= 0xff;	/* always differs from the canary */
	free(p);
}

/*
 * OBM FIX (#2): upstream fills every canary byte with the same random
 * value, so an overflow that writes canary bytes it has seen (or one
 * guessed value) everywhere passes the check.  Here, copy the second
 * canary byte over the first: undetectable upstream, caught when each
 * byte differs.  64 tries, so a chance match cannot hide it: all 64
 * blocks are live at once, so each is at its own address.  Freed and
 * allocated again, a large block came back from the page cache at the
 * same address every time, so the 64 tries were one, and 1 run in 256
 * passed by chance (3 of 400 on FreeBSD arm64, 2026-12-04).
 */
static void
canary_copy(size_t size)
{
	char *p[64];
	int i;

	for (i = 0; i < 64; i++)
		CHECK((p[i] = malloc(size)) != NULL);
	for (i = 0; i < 64; i++) {
		p[i][size] = p[i][size + 1];
		free(p[i]);
	}
}

static void
t_canary_copy_small(void)
{
	canary_copy(20);
}

static void
t_canary_copy_large(void)
{
	canary_copy(5000);
}

/* An overflow writing one value over the whole canary is caught too. */
static void
t_canary_uniform_overwrite(void)
{
	int i;

	for (i = 0; i < 64; i++) {
		char *p = malloc(20);

		memset(p + 20, p[20], 12);
		free(p);
	}
}

static void
t_freezero_short(void)
{
	char *p = malloc(20);

	freezero(p, 21);
}

static void
t_uaf_write(void)
{
	char *p = malloc(64), *q = malloc(64);

	free(p);
	memset(p, 0, 64);
	free(q);
}

/*
 * With U (and F, S), freed pages are made inaccessible: a read through a
 * dangling pointer to a large block faults instead of returning stale or
 * junk data.  The block is freed into the page cache (PROT_NONE there),
 * or unmapped.
 */
static void
uaf_read(size_t sz)
{
	volatile char *p = malloc(sz);

	p[0] = 1;
	free((void *)p);
	(void)p[sysconf(_SC_PAGESIZE)];	/* must fault */
}

/* 4 pages: the small-page cache */
static void
t_uaf_large_read_U(void)
{
	uaf_read(3 * (size_t)sysconf(_SC_PAGESIZE) + 100);
}

/* 64 pages: the big-page cache */
static void
t_uaf_big_read_U(void)
{
	uaf_read(64 * (size_t)sysconf(_SC_PAGESIZE));
}

static void
t_guard_page(void)
{
	volatile char *p = malloc(65536);

	p[65535] = 1;
	p[65536] = 1;		/* must fault: guard page */
}

/*
 * The guard page of a freed block stays closed while the block is in the
 * page cache, small or big: until 2026-12-28 it was opened for as long as
 * the block was there.
 */
static void
t_guard_closed_in_cache(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	size_t n[] = { 1, 3, 40 }, i;
	char *p;

	for (i = 0; i < 3; i++) {
		p = malloc(n[i] * pg);
		CHECK(p != NULL && faults(p + n[i] * pg));
		memset(p, 1, n[i] * pg);
		free(p);
		CHECK(faults(p + n[i] * pg));
	}
}

/*
 * ... and is closed whenever a block is used, wherever it came from: new
 * memory, the cache, the library's own old tables (which have no guard page
 * and go to the cache too), or a block cut to an alignment.  All of the
 * block itself must be usable, and calloc()'s zeroed.
 */
static void
t_guard_after_reuse(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n, i;
	static void *small[20000];
	char *p;
	int round;

	for (i = 0; i < 20000; i++)	/* the tables grow, several times */
		CHECK((small[i] = malloc(pg)) != NULL);
	for (i = 0; i < 20000; i++)
		free(small[i]);
	for (round = 0; round < 3; round++)
		for (n = 1; n <= 63; n = 2 * n + 1) {
			p = round == 0 ? malloc(n * pg) :
			    round == 1 ? calloc(n, pg) : NULL;
			if (round == 2)
				CHECK(posix_memalign((void **)&p, 4 * pg,
				    n * pg) == 0);
			CHECK(p != NULL);
			if (round == 1)
				for (i = 0; i < n * pg; i++)
					CHECK(p[i] == 0);
			memset(p, 1, n * pg);
			CHECK(faults(p + n * pg));
			free(p);
		}
}

/*
 * When realloc() shrinks a block in place, the page after the new end
 * becomes its guard page.  The program's old bytes in it must go: the page
 * stays closed until the block is unmapped, so nothing overwrites them.
 */
static void
t_guard_shrink_cleared(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i;
	char *p = malloc(8 * pg), *q;

	CHECK(p != NULL);
	memset(p, 'S', 8 * pg);
	q = realloc(p, 5 * pg);
	CHECK(q != NULL);
	if (q != p)
		skip("realloc() does not shrink in place here");
	CHECK(faults(q + 5 * pg));
	CHECK(mprotect(q + 5 * pg, pg, PROT_READ | PROT_WRITE) == 0);
	for (i = 0; i < pg; i++)
		CHECK(q[5 * pg + i] != 'S');
	for (i = 0; i < 5 * pg; i++)
		CHECK(q[i] == 'S');
}

/*
 * With option U and full junk (J), a reused block holds only the junk of
 * new memory (0xdb), all of it: nothing of what was there before.  The page
 * cache no longer fills such a block itself, since its caller does.
 */
static void
t_reuse_all_junk(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n[] = { 1, 3, 40 }, i, j;
	unsigned char *p;
	int round;

	for (round = 0; round < 6; round++)
		for (i = 0; i < 3; i++) {
			if (round % 2 == 0)
				p = malloc(n[i] * pg);
			else
				CHECK(posix_memalign((void **)&p, 2 * pg,
				    n[i] * pg) == 0);
			CHECK(p != NULL);
			for (j = 0; j < n[i] * pg; j++)
				CHECK(p[j] == 0xdb);
			memset(p, 'S', n[i] * pg);
			free(p);
		}
}

/* With JJ the junk covers a freed block to its last byte, and is checked. */
static void
t_uaf_write_JJ(void)
{
	size_t sz = 40 * (size_t)sysconf(_SC_PAGESIZE);
	char *p = malloc(sz);
	int i;

	CHECK(p != NULL);
	free(p);
	p[sz - 1] = 1;
	for (i = 0; i < 64; i++)
		(void)malloc(sz);
}

/* ----------------------------------------------------------- options */

static void
t_xmalloc(void)
{
	(void)malloc(SIZE_MAX / 2);
}

static void
t_legacy_env_ignored(void)
{
	/* MALLOC_OPTIONS=X is set, but must not affect obsdmalloc */
	CHECK(malloc(SIZE_MAX / 2) == NULL);
}

/* ----------------------------------------------------------- threads */

#define NTHREADS	8

static void *
stress_thread(void *arg)
{
	enum { SLOTS = 512, ITER = 100000 };
	unsigned char *v[SLOTS] = { 0 };
	size_t sz[SLOTS] = { 0 };
	unsigned seed = (unsigned)(uintptr_t)arg * 2654435761u;
	int i;

	for (i = 0; i < ITER; i++) {
		unsigned r, s;

		seed = seed * 1103515245 + 12345;
		r = seed >> 8;
		s = r % SLOTS;
		if (v[s] != NULL) {
			if (!check_fill(v[s], sz[s], s))
				abort();
			if (r & 0x100) {
				free(v[s]);
				v[s] = NULL;
				continue;
			}
		}
		sz[s] = (r & 0x7) == 0 ? (r >> 4) % 200000 : (r >> 4) % 3000;
		switch ((r >> 9) & 3) {
		case 0:
			v[s] = realloc(v[s], sz[s]);
			break;
		case 1:
			free(v[s]);
			v[s] = calloc(1, sz[s]);
			break;
		default:
			free(v[s]);
			v[s] = malloc(sz[s]);
		}
		if (v[s] == NULL)
			abort();
		fill(v[s], sz[s], s);
	}
	for (i = 0; i < SLOTS; i++)
		free(v[i]);
	return NULL;
}

static void
t_threads_stress(void)
{
	pthread_t t[NTHREADS];
	int i;

	for (i = 0; i < NTHREADS; i++)
		CHECK(pthread_create(&t[i], NULL, stress_thread,
		    (void *)(uintptr_t)(i + 1)) == 0);
	for (i = 0; i < NTHREADS; i++)
		pthread_join(t[i], NULL);
}

/* Memory allocated by one thread and freed by another (other pool). */
enum { XN = 4096 };
static void *xv[XN];

static void *
cross_alloc(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < XN; i++) {
		xv[i] = malloc(1 + (i * 37) % 9000);
		fill(xv[i], 1 + (i * 37) % 9000, (unsigned)i);
	}
	return NULL;
}

static void *
cross_free(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < XN; i++) {
		if (!check_fill(xv[i], 1 + (i * 37) % 9000, (unsigned)i))
			abort();
		xv[i] = realloc(xv[i], 100);
		free(xv[i]);
	}
	return NULL;
}

static void
t_threads_cross_free(void)
{
	pthread_t a, b;
	int round;

	for (round = 0; round < 20; round++) {
		CHECK(pthread_create(&a, NULL, cross_alloc, NULL) == 0);
		pthread_join(a, NULL);
		CHECK(pthread_create(&b, NULL, cross_free, NULL) == 0);
		pthread_join(b, NULL);
	}
}

static volatile int stop_spinning;

static void *
spinner(void *arg)
{
	size_t n = 1;

	(void)arg;
	while (!stop_spinning) {
		n = (n * 7 + 13) % 10000;
		free(malloc(n + 1));
	}
	return NULL;
}

/* progress of fork_threads' child, for its alarm's report */
static int child_created, child_done;

static void *
child_worker(void *arg)
{
	int j;

	(void)arg;
	for (j = 0; j < 1000; j++)
		free(malloc((size_t)j * 13));
	__atomic_fetch_add(&child_done, 1, __ATOMIC_RELAXED);
	return NULL;
}

static char *
fmt_int(char *p, int v)
{
	char d[12];
	int n = 0;

	do
		d[n++] = (char)('0' + v % 10);
	while ((v /= 10) > 0 && n < 11);
	while (n > 0)
		*p++ = d[--n];
	return p;
}

/*
 * The child's work takes milliseconds: at 10 s it is stuck.  Say how far
 * it got, then abort, so that a core (where enabled) shows every thread.
 */
static void
child_alarm(int sig)
{
	char buf[128], *p = buf;
	static const char a[] = "fork child stuck: ",
	    b[] = " threads created, ", c[] = " finished\n";

	(void)sig;
	memcpy(p, a, sizeof(a) - 1);
	p = fmt_int(p + sizeof(a) - 1,
	    __atomic_load_n(&child_created, __ATOMIC_RELAXED));
	memcpy(p, b, sizeof(b) - 1);
	p = fmt_int(p + sizeof(b) - 1,
	    __atomic_load_n(&child_done, __ATOMIC_RELAXED));
	memcpy(p, c, sizeof(c) - 1);
	p += sizeof(c) - 1;
	(void)write(STDERR_FILENO, buf, (size_t)(p - buf));
	signal(SIGABRT, SIG_DFL);
	abort();
}

/*
 * fork() while other threads hold malloc locks must not deadlock.  The
 * child runs as many threads as there can be pools, so between them they
 * take every pool lock a spinner might have held at fork time.
 *
 * Two spinners per CPU, up to 16: no more can be inside malloc at the
 * moment of a fork.  More only slow fork() down where libc stops every
 * other thread one by one first (Solaris' suspend_fork(): with 16 busy
 * threads on 2 CPUs, this test took 50-60 s there, with or without
 * obsdmalloc).
 */
static void
t_fork_threads(void)
{
	enum { SPIN_MAX = 16, CHILD = 32 };
	pthread_t t[SPIN_MAX];
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	int i, status, spin;

	spin = ncpu > 0 && ncpu < SPIN_MAX / 2 ? 2 * (int)ncpu : SPIN_MAX;
	for (i = 0; i < spin; i++)
		CHECK(pthread_create(&t[i], NULL, spinner, NULL) == 0);
	for (i = 0; i < 50; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			pthread_t c[CHILD];
			int j;

			signal(SIGALRM, child_alarm);
			alarm(10);
			for (j = 0; j < CHILD; j++) {
				if (pthread_create(&c[j], NULL, child_worker,
				    NULL) != 0)
					_exit(3);
				__atomic_fetch_add(&child_created, 1,
				    __ATOMIC_RELAXED);
			}
			for (j = 0; j < CHILD; j++)
				pthread_join(c[j], NULL);
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			fprintf(stderr, "fork %d: child %s %d (SIGABRT %d: "
			    "stuck at its 10 s alarm; exit 3: "
			    "pthread_create)\n", i,
			    WIFSIGNALED(status) ? "killed by signal" :
			    "exited with", WIFSIGNALED(status) ?
			    WTERMSIG(status) : WEXITSTATUS(status), SIGABRT);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	stop_spinning = 1;
	for (i = 0; i < spin; i++)
		pthread_join(t[i], NULL);
}


static void (*libc_arc4random_buf)(void *, size_t);

static void *
arc4_spinner(void *arg)
{
	/* large: a generator with a lock then holds it nearly all the time */
	static char buf[2][1 << 18];
	char *b = buf[arg != NULL];

	while (!stop_spinning)
		libc_arc4random_buf(b, sizeof(buf[0]));
	return NULL;
}

/*
 * fork() while other threads of the program are inside the C library's
 * arc4random_buf(): malloc must still work in the child, from its first new
 * thread too.  FreeBSD's libc keeps that generator's lock held in the
 * child, and skips it only while the child has one thread: an allocator
 * that seeds itself there hung in the child's first pthread_create(), or
 * in the new thread (found on MidnightBSD, 2026-12-23, by fork_threads
 * under SU; the same on FreeBSD 15.2).  The child itself never calls the C library's generator.
 */
static void
fork_libc_random(int nofile)
{
	pthread_t t[2], c;
	struct rlimit rl;
	int i, n, status;

	*(void **)&libc_arc4random_buf = dlsym(RTLD_DEFAULT, "arc4random_buf");
	if (libc_arc4random_buf == NULL)
		skip("no arc4random in the C library, or a static program");
	for (i = 0; i < 2; i++)
		CHECK(pthread_create(&t[i], NULL, arc4_spinner,
		    i == 0 ? NULL : &t) == 0);
	for (i = 0; i < 20; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			if (nofile) {
				/* a low limit, then use it up: GNU/Hurd's
				 * alone does not stop open().  Before
				 * alarm(), which may allocate there */
				if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
					_exit(4);
				rl.rlim_cur = 64;
				if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
					_exit(5);
				for (n = 0; open("/dev/null", O_RDONLY) != -1;)
					if (++n > 100000)
						_exit(6);
			}
			signal(SIGALRM, child_alarm);
			alarm(10);
			if (pthread_create(&c, NULL, child_worker, NULL) != 0)
				_exit(3);
			child_created = 1;
			pthread_join(c, NULL);
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
	stop_spinning = 1;
	for (i = 0; i < 2; i++)
		pthread_join(t[i], NULL);
}

static void
t_fork_libc_random(void)
{
	fork_libc_random(0);
}

/*
 * OBM FIX (#28): the same in a child that can open no file.  The way
 * around GNU/Hurd's getentropy() must not need a file descriptor.
 */
static void
t_fork_libc_random_nofile(void)
{
	fork_libc_random(1);
}

/*
 * Address space in use, in bytes, on any system that enforces RLIMIT_AS
 * on mmap(): the smallest soft limit under which one more page can still
 * be mapped, less that page, found by bisection.  Before, the test read
 * /proc/self/statm and so ran only on Linux, and nothing checked OBM FIX
 * (#1) on NetBSD, the system it was made for, or anywhere else
 * (2026-12-07).  Returns 0 where the limit cannot be set or is not
 * enforced (a page still maps under a one-page limit).  Nothing else may
 * map memory meanwhile: the test is single-threaded.  Darwin does not
 * enforce it, but Mach reports the size.
 */
#if defined(__has_include)
#if __has_include(<mach/task_info.h>)
#include <mach/task_info.h>
#endif
#endif
#if defined(MACH_TASK_BASIC_INFO)
/* in <mach/task.h>, which PureDarwin's headers lack */
extern kern_return_t	task_info(task_name_t, task_flavor_t, task_info_t,
			    mach_msg_type_number_t *);
#endif

static size_t
vm_size(void)
{
#if defined(MACH_TASK_BASIC_INFO)
	struct mach_task_basic_info ti;
	mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;

	CHECK(task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
	    (task_info_t)&ti, &n) == KERN_SUCCESS);
	return (size_t)ti.virtual_size;
#else
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), lo, hi, mid;
	struct rlimit old, rl;
	void *q;

	if (getrlimit(RLIMIT_AS, &old) != 0)
		return 0;
	rl = old;
	lo = 1;				/* in pages: fails here, ... */
	hi = ((size_t)1 << 46) / pg;	/* ... maps here */
	if (old.rlim_cur != RLIM_INFINITY && old.rlim_cur / pg < hi)
		hi = (size_t)(old.rlim_cur / pg);
	rl.rlim_cur = (rlim_t)lo * pg;
	if (setrlimit(RLIMIT_AS, &rl) != 0)
		return 0;
	q = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (q != MAP_FAILED) {		/* not enforced */
		munmap(q, pg);
		CHECK(setrlimit(RLIMIT_AS, &old) == 0);
		return 0;
	}
	while (hi - lo > 1) {
		mid = lo + (hi - lo) / 2;
		rl.rlim_cur = (rlim_t)mid * pg;
		CHECK(setrlimit(RLIMIT_AS, &rl) == 0);
		q = mmap(NULL, pg, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (q != MAP_FAILED) {
			munmap(q, pg);
			hi = mid;
		} else
			lo = mid;
	}
	CHECK(setrlimit(RLIMIT_AS, &old) == 0);
	return (hi - 1) * pg;
#endif
}

/*
 * OBM FIX (#1): growing a large block in place maps the pages after it.
 * Without a flag that refuses to replace a mapping (NetBSD, Solaris, and
 * the tests' libobm_hintonly.so), the address is only a hint, and when
 * something is already mapped there the kernel puts the pages
 * elsewhere.  Those pages leaked, on every such realloc.  Run with the
 * page cache off ('<<<<<<<'), so freed blocks are really unmapped.
 */
static void
t_realloc_hint_no_leak(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = 64 * 1024, before;
	int i;

	free(malloc(sz));
	before = vm_size();
	if (before == 0)
		skip("the system does not enforce RLIMIT_AS, which this test "
		    "measures with, nor report the size");
	for (i = 0; i < 200; i++) {
		unsigned char *p = malloc(sz), *s, *q;

		CHECK(p != NULL);
		/* occupy the page right after the block, if it is free */
		s = map_at(p + sz, pg);
		fill(p, sz, 9);
		q = realloc(p, 2 * sz);
		CHECK(q != NULL && check_fill(q, sz, 9));
		free(q);
		if (s != MAP_FAILED)
			munmap(s, pg);
	}
	/* 200 leaks would be 12.5 MiB */
	CHECK(vm_size() < before + 2 * 1024 * 1024);
}

/* ------------------------------------------------ random bytes */

/*
 * The allocator randomises (chunk slots, delayed-free slots, cache picks)
 * with random bytes.  Upstream draws all of them from the shared, locked
 * arc4random, 32 bytes at a time, so threads in different pools contended
 * on its one lock.  Each pool now runs its own ChaCha20 generator, seeded
 * from the shared one and reseeded after 1 to 2 MiB: it visits the shared
 * generator about once per pool per megabyte.  Only the static suite can
 * count those visits.
 */
static void
t_random_refills(void)
{
	enum { N = 200000 };
	unsigned long before;
	int i;

	if (obm_test_random_refills == NULL && getenv("OBM_TEST_STATIC") == NULL)
		skip("static suite only");	/* preloaded: hidden */
	CHECK(obm_test_random_refills != NULL);
	before = obm_test_random_refills();
	for (i = 0; i < N; i++)
		free(malloc(32));
	/*
	 * About 4 random bytes per malloc/free pair, 800 KB in all: 32 bytes
	 * per draw (upstream) would be about 25000 draws, 1 KiB about 800,
	 * a reseed per megabyte a handful.
	 */
	CHECK(obm_test_random_refills() - before < N / 1000);
}

/*
 * A fork child must not make the same random choices as its parent: with
 * identical heaps, the same random bytes would hand out the same
 * addresses, in the same order.  The reservoirs must not survive fork.
 */
static int
child_layout_differs(pid_t (*make_child)(void))
{
	enum { N = 64 };
	uintptr_t mine[N], theirs[N];
	int fd[2], i, status;
	pid_t pid;

	for (i = 0; i < 1000; i++)	/* reservoirs in use */
		free(malloc(32));
	CHECK(pipe(fd) == 0);
	pid = make_child();
	CHECK(pid >= 0);
	if (pid == 0) {
		for (i = 0; i < N; i++)
			theirs[i] = (uintptr_t)malloc(32);
		(void)!write(fd[1], theirs, sizeof(theirs));
		_exit(0);
	}
	for (i = 0; i < N; i++)
		mine[i] = (uintptr_t)malloc(32);
	close(fd[1]);
	CHECK(read(fd[0], theirs, sizeof(theirs)) == sizeof(theirs));
	close(fd[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	return memcmp(mine, theirs, sizeof(mine)) != 0;
}

static pid_t
libc_fork(void)
{
	return fork();
}

static void
t_fork_random_diverges(void)
{
	CHECK(child_layout_differs(libc_fork));
}

/*
 * signal_reentry at the exact moment that needs the library's own record
 * of the locks a thread holds (OTTO FIX #8): the pool's lock is held, and
 * OpenBSD's check (d->active) does not know yet.  Without that record,
 * Linux's mutexes deadlock here (hence the short alarm), and those that
 * refuse a second lock (EDEADLK: the BSDs, Solaris, illumos) let the
 * second call into the pool.  signal_reentry hits this moment only by
 * chance.
 */
static void
t_static_lock_reentry(void)
{
	free(malloc(1));
	alarm(5);
	obm_test_lock_pool();
	free(malloc(1));
}

#include "raw_fork.h"
#ifdef HAVE_RAW_FORK

static void
t_raw_clone_random_diverges(void)
{
	CHECK(child_layout_differs(raw_fork));
}
#endif

/*
 * ... not even at first.  Each pool kept a batch of up to 31 unused
 * random bytes in its descriptor, which fork copies, so every child
 * started out making its parent's next choices (found by review:
 * sibling children handed out the same first address 188 times in 200).
 * Two siblings' first allocation must match only by chance: about 1 in
 * 127 for a 32-byte chunk.
 */
static uintptr_t
first_alloc_in_child(pid_t (*make_child)(void))
{
	uintptr_t a = 0;
	int fd[2], status;
	pid_t pid;

	CHECK(pipe(fd) == 0);
	pid = make_child();
	CHECK(pid >= 0);
	if (pid == 0) {
		a = (uintptr_t)malloc(32);
		(void)!write(fd[1], &a, sizeof(a));
		_exit(0);
	}
	close(fd[1]);
	CHECK(read(fd[0], &a, sizeof(a)) == sizeof(a));
	close(fd[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	return a;
}

static void
first_choices_differ(pid_t (*make_child)(void))
{
	int t, i, same = 0;

	for (t = 0; t < 50; t++) {
		for (i = 0; i < 1000 + t; i++)	/* batch partly used */
			free(malloc(32));
		if (first_alloc_in_child(make_child) ==
		    first_alloc_in_child(make_child))
			same++;
	}
	CHECK(same <= 5);
}

static void
t_fork_first_choices(void)
{
	first_choices_differ(libc_fork);
}

#ifdef HAVE_RAW_FORK
static void
t_raw_clone_first_choices(void)
{
	first_choices_differ(raw_fork);
}
#endif

/*
 * False sharing.  Threads in different pools share no lock, but they
 * slowed each other down by 2.6x with 4 threads, in user time: the pool
 * mutexes were packed 40 bytes apart, and each pool descriptor's busiest
 * fields shared a cache line with the end of the previous one.  Every
 * pool's mutex must be alone on its cache line, and no two descriptors
 * may share one.  128 bytes: the line size on Apple M-series and POWER,
 * and two 64-byte lines on x86, whose adjacent-line prefetcher pairs them.
 */
#define LINE	128

static void
t_no_false_sharing(void)
{
	uintptr_t a[3], b[3];
	int i, j, n;

	if (obm_test_pool_layout == NULL && getenv("OBM_TEST_STATIC") == NULL)
		skip("static suite only");	/* preloaded: hidden */
	CHECK(obm_test_pool_layout != NULL);
	free(malloc(1));			/* pools set up */
	n = obm_test_pool_layout(-1, NULL);
	CHECK(n >= 2);
	for (i = 0; i < n; i++) {
		CHECK(obm_test_pool_layout(i, a) == n);
		/* the mutex fits in one line ... */
		CHECK(a[0] / LINE ==
		    (a[0] + sizeof(pthread_mutex_t) - 1) / LINE);
		for (j = 0; j < n; j++) {
			if (j == i)
				continue;
			CHECK(obm_test_pool_layout(j, b) == n);
			/* ... no other pool's mutex is on it ... */
			CHECK(a[0] / LINE != b[0] / LINE);
			/* ... and no two descriptors share a line */
			CHECK((a[2] - 1) / LINE < b[1] / LINE ||
			    (b[2] - 1) / LINE < a[1] / LINE);
		}
	}
}

/*
 * Each pool's lock index lives in its writable descriptor and selects
 * a mutex and a random generator.  If corruption changed it, the next
 * call must abort cleanly, not index those arrays out of bounds.  Tests
 * named static_* need the hidden hooks: the runner skips them unless
 * OBM_TEST_STATIC is set.
 */
static void
corrupt_index_then_allocate(int value)
{
	int i, n;

	free(malloc(1));
	n = obm_test_pool_layout(-1, NULL);
	for (i = 1; i < n; i++)	/* whichever pool this thread uses */
		obm_test_set_pool_index(i, value);
	free(malloc(16));
}

static void
t_static_pool_index_high(void)
{
	corrupt_index_then_allocate(1000);
}

static void
t_static_pool_index_negative(void)
{
	corrupt_index_then_allocate(-5);
}

/* far out of range: even reading the pool table with it would fault */
static void
t_static_pool_index_huge(void)
{
	corrupt_index_then_allocate(0x7fffffff);
}

/*
 * ... nor with another pool's (valid) index: two pools would then share
 * a lock and a random generator.  Found by review.
 */
static void
t_static_pool_index_swapped(void)
{
	int i, n;

	free(malloc(1));
	n = obm_test_pool_layout(-1, NULL);
	for (i = 1; i < n; i++)
		obm_test_set_pool_index(i, i == 1 ? 2 : 1);
	free(malloc(16));
}

/*
 * A detected error must abort even in a thread with a cancellation
 * request pending: the diagnostic is written with write(2), a
 * cancellation point, and acting on the request there would end the
 * thread instead -- with a pool lock held, and the error ignored.
 * Found by review.
 */
static void *
cancelled_double_free(void *arg)
{
	char *p = arg;

	pthread_cancel(pthread_self());	/* pending: deferred */
	free(p);
	free(p);
	return NULL;
}

static void
t_cancel_during_error(void)
{
	pthread_t t;

	CHECK(pthread_create(&t, NULL, cancelled_double_free,
	    malloc(32)) == 0);
	pthread_join(t, NULL);
	sleep(1);			/* not reached if the error aborted */
}

/*
 * ... and the program's SIGABRT handler may take its time there as well.  On
 * Darwin another thread runs it, since a thread with a request pending gets no
 * signals: the library must not go on to SIGKILL meanwhile.
 */
static void
slow_abort_handler(int sig)
{
	struct timespec ts = { 0, 100 * 1000 * 1000 };

	(void)sig;
	(void)nanosleep(&ts, NULL);
	_exit(42);
}

static void
t_cancel_during_error_handler(void)
{
	int i, status;
	pid_t pid;

	for (i = 0; i < 3; i++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			signal(SIGABRT, slow_abort_handler);
			t_cancel_during_error();
			_exit(1);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		if (WIFSIGNALED(status))
			fprintf(stderr, "ended by signal %d, not by the "
			    "handler\n", WTERMSIG(status));
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42);
	}
}

/*
 * A sandbox may refuse to send signals (systemd's SystemCallFilter=~@process
 * with an error number does).  The library then waited a second for a signal
 * that never came, and the program's other threads went on after a detected
 * error.  Even if only signals to threads are refused: the signal to the
 * process ends nothing when its handler returns.  Three tries each: the
 * machine may be busy.
 */
static void
kill_is_refused(void)
{
	obm_test_on_pthread_call("kill", NULL, EPERM);
}

/*
 * A detected error ends the program whatever the rest of it is doing, and by
 * SIGABRT (OBM FIX #76).  POSIX lets abort() write out first what stdio still
 * holds.  FreeBSD's, NetBSD's and Solaris' do: with data for a pipe that nobody
 * reads, the program never ended, and its other threads went on after an error
 * in the heap.  Solaris' also waited for the locks of stdio, which fork() holds
 * while the handlers run, or another thread.
 */
enum error_in { PLAIN, CAUGHT, BLOCKED, IGNORED, HANDLER_FAILS, OWN_ABORT,
	OWN_CRASH, OWN_CRASH_NO_MASK, FULL_PIPE, FULL_STDERR,
	FULL_STDERR_SIGNALS, FULL_STDERR_NO_MASK, FULL_STDERR_HEARTBEAT,
	FULL_STDERR_ABORTED, FULL_SOCKET, FULL_STDERR_JUMPS,
	FULL_STDERR_JUMPS_BLOCKED,
	FULL_STDERR_JUMPS_IGNORED, FULL_STDERR_JUMPS_CAUGHT,
	FULL_STDERR_JUMPS_FULL_MASK, READER_GONE, READER_GONE_JUMPS,
	READER_GONE_THREADS, STREAM_LOCKED, IN_FORK, IN_FORK_CAUGHT,
	ERRORS_IN };
#define JUMPS(w)	((w) >= FULL_STDERR_JUMPS && \
			(w) <= FULL_STDERR_JUMPS_FULL_MASK)
static const char *const error_in_name[] = { "a plain program",
	"one that catches SIGABRT", "one that blocks it",
	"one that ignores it", "one whose handler for it makes one, too",
	"the handler of a program that raised SIGABRT itself",
	"the handler of a program that crashed",
	"the handler of one that crashed, installed with signal()",
	"one with unwritten data for a full pipe",
	"one whose stderr is a full pipe",
	"one whose stderr is a full pipe, with signals all the time",
	"one whose stderr is a full pipe, with signals all the time that it "
	"may not block",
	"one whose stderr is a full pipe, whose handler for SIGABRT hangs, and "
	"whose timer ends it then",
	"one that catches SIGABRT, whose stderr is a full pipe, and somebody "
	"sends it SIGABRT meanwhile",
	"one whose stderr is a full socket",
	"one whose stderr is a full pipe, and a signal handler jumps out",
	"one that blocks SIGABRT, whose stderr is a full pipe, and a signal "
	"handler jumps out",
	"one that ignores SIGABRT, whose stderr is a full pipe, and a signal "
	"handler jumps out",
	"one that catches SIGABRT, whose stderr is a full pipe, and a signal "
	"handler jumps out",
	"one whose stderr is a full pipe, and the handler for a signal to the "
	"thread jumps out and leaves all signals blocked",
	"one whose stderr nobody reads any more",
	"one whose stderr nobody reads any more, and its handler for SIGPIPE "
	"jumps out",
	"one with two threads whose stderr nobody reads any more",
	"one whose other thread has locked a stream",
	"a fork handler", "a fork handler, and the program catches SIGABRT" };
static int abort_seen[2];		/* a pipe: the handler ran */
static FILE *locked_stream;

static void
notes_abort(int sig)
{
	(void)sig;
	(void)!write(abort_seen[1], "x", 1);
}

static void
returns_from_signal(int sig)
{
	(void)sig;
}

/* not with signal(): on Solaris that is for one signal only */
static void
on_every(int sig, void (*handler)(int))
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(sig, &sa, NULL) == 0);
}

static int in_generator;	/* the error is one of the random generator's */
static volatile sig_atomic_t erring;	/* makes_error() has come to it */

static void
makes_error(void)
{
	char *p;

	if (in_generator)	/* a new child: no pool has random bytes */
		obm_test_on_pthread_call("pthread_mutex_lock(&arc4random_mtx)",
		    NULL, 1);
#ifdef __APPLE__
	/* a large one belongs to no zone once it is freed: libmalloc's error */
	p = malloc(100);
#else
	p = malloc(200000);	/* a large block, whatever the page size */
#endif
	free(p);
	erring = 1;
	free(p);
}

static void *
makes_error_thread(void *arg)
{
	makes_error();
	return arg;
}

/* crash reporters allocate, and the heap is damaged */
static void
error_in_handler(int sig)
{
	notes_abort(sig);
	makes_error();
}

/* a crash reporter that takes a lock of its own: called twice, it waits for
   itself */
static void
crash_handler(int sig)
{
	static atomic_flag lock = ATOMIC_FLAG_INIT;

	(void)sig;
	while (atomic_flag_test_and_set(&lock))
		usleep(1000);
	makes_error();
}

static sigjmp_buf out_of_error;

static void
jumps_out(int sig)
{
	struct itimerval again = { { 0, 0 }, { 0, 30000 } };

	if (!erring && sig == SIGALRM)	/* a busy machine: not there yet */
		(void)setitimer(ITIMER_REAL, &again, NULL);
	else
		siglongjmp(out_of_error, 1);
}

static volatile sig_atomic_t hanging;

static void
hangs(int sig)
{
	(void)sig;
	hanging = 1;
	for (;;)
		pause();
}

/* a watchdog: the handler of an interval timer */
static void
heartbeat(int sig)
{
	sigset_t set;

	(void)sig;
	if (!hanging)
		return;
	signal(SIGABRT, SIG_DFL);
	sigemptyset(&set);
	sigaddset(&set, SIGABRT);
	(void)pthread_sigmask(SIG_UNBLOCK, &set, NULL);
	(void)raise(SIGABRT);
}

static void *
only_waits(void *arg)
{
	*(volatile char *)arg = 1;
	for (;;)
		pause();
	return arg;
}

/*
 * A full socket.  On Linux a TCP one that has something in its error queue
 * (here: when data was sent): poll() then says POLLERR for good, and a write()
 * would wait.
 */
static int
full_socket(void)
{
#if OBM_HAVE_SEND
	static char block[4096];
	int fds[2], i;

	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
#ifdef SO_TIMESTAMPING
	{
		struct sockaddr_in to;
		socklen_t n = sizeof(to);
		int in = socket(AF_INET, SOCK_STREAM, 0);
		int out = socket(AF_INET, SOCK_STREAM, 0);
		int when = 1 << 1 | 1 << 4 | 1 << 11;	/* TX_SOFTWARE, */
						/* SOFTWARE, OPT_TSONLY */

		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (in != -1 && out != -1 &&
		    bind(in, (struct sockaddr *)&to, n) == 0 &&
		    listen(in, 1) == 0 &&
		    getsockname(in, (struct sockaddr *)&to, &n) == 0 &&
		    connect(out, (struct sockaddr *)&to, n) == 0 &&
		    setsockopt(out, SOL_SOCKET, SO_TIMESTAMPING, &when,
		    sizeof(when)) == 0)
			fds[1] = out;
	}
#endif
	CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
	for (i = 0; i < 10; i++) {	/* its buffer grows meanwhile */
		while (write(fds[1], block, sizeof(block)) > 0)
			;
		while (write(fds[1], block, 1) > 0)
			;
		usleep(20000);
	}
	CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
	return fds[1];
#else				/* sockets need a library here */
	return open("/dev/null", O_WRONLY);
#endif
}

/* time for another thread to take a signal */
static void
takes_its_time(void)
{
	struct timespec ts = { 0, 100 * 1000 * 1000 };

	(void)nanosleep(&ts, NULL);
}

static void *
interrupts(void *arg)
{
	while (!erring)
		usleep(1000);
	usleep(30000);
	(void)pthread_kill(*(pthread_t *)arg, SIGINT);
	for (;;)
		pause();
	return arg;
}

/* as a service manager does when a program has not answered for too long */
static void *
aborts_process(void *arg)
{
	while (!erring)
		usleep(1000);
	usleep(30000);
	(void)kill(getpid(), SIGABRT);
	for (;;)
		pause();
	return arg;
}

/* can this system take a signal that waits, and forget it? */
static int
takes_signals(void)
{
#if OBM_HAVE_SIGTIMEDWAIT
	struct timespec none = { 0, 0 };
	sigset_t set, was, waiting;
	int taken;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	CHECK(sigprocmask(SIG_BLOCK, &set, &was) == 0);
	signal(SIGUSR2, returns_from_signal);
	CHECK(kill(getpid(), SIGUSR2) == 0);
	taken = sigtimedwait(&set, NULL, &none) == SIGUSR2;
	/* GNU/Hurd's (glibc 2.44) returns it, and it goes on waiting */
	CHECK(sigpending(&waiting) == 0);
	taken = taken && sigismember(&waiting, SIGUSR2) == 0;
	CHECK(sigprocmask(SIG_SETMASK, &was, NULL) == 0);
	return taken;
#else
	return 0;
#endif
}

static void *
locks_stream(void *arg)
{
	flockfile(locked_stream);
	*(volatile char *)arg = 1;
	for (;;)
		pause();
	return arg;
}

/*
 * A signal every half a millisecond, for as long as this process lives, but
 * 15 s at most.  From another process: a timer may tick only 100 times a second
 * (NetBSD).
 */
static void
signals_all_the_time(void)
{
	struct timespec t0, t;
	struct sigaction sa;
	pid_t target = getpid(), pid;
	long i, us;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = returns_from_signal;
	sa.sa_flags = SA_RESTART;
	CHECK(sigaction(SIGALRM, &sa, NULL) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid > 0)
		return;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
	for (i = 1; i < 30000 && getppid() == target; i++) {
		(void)kill(target, SIGALRM);
		do {
			CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
			us = (t.tv_sec - t0.tv_sec) * 1000000 +
			    (t.tv_nsec - t0.tv_nsec) / 1000;
		} while (us < i * 500);
	}
	_exit(0);
}

static void
error_in(enum error_in where)
{
	static volatile char locked;
	static char block[4096];
	struct itimerval every = { { 0, 1000 }, { 0, 30000 } };
	struct sigaction sa;
	sigset_t set;
	pthread_t t, self = pthread_self();
	int fds[2];

	/* only what goes wrong is to be seen */
	CHECK(dup2(open("/dev/null", O_WRONLY), STDERR_FILENO) ==
	    STDERR_FILENO);
	if (where == CAUGHT || where == IN_FORK_CAUGHT ||
	    where == FULL_STDERR_ABORTED || where == FULL_STDERR_JUMPS_CAUGHT)
		on_every(SIGABRT, notes_abort);
	if (where == IGNORED || where == FULL_STDERR_JUMPS_IGNORED)
		signal(SIGABRT, SIG_IGN);
	if (where == HANDLER_FAILS) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = error_in_handler;
		sa.sa_flags = SA_NODEFER;
		CHECK(sigaction(SIGABRT, &sa, NULL) == 0);
	}
	if (where == BLOCKED || where == FULL_STDERR_JUMPS_BLOCKED) {
		sigemptyset(&set);
		sigaddset(&set, SIGABRT);
		CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
	}
	if (where == FULL_STDERR_SIGNALS || where == FULL_STDERR_NO_MASK)
		signals_all_the_time();
	if (where == OWN_ABORT || where == OWN_CRASH ||
	    where == OWN_CRASH_NO_MASK) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = crash_handler;
		if (where == OWN_CRASH) {	/* the others: as signal() */
			sigaddset(&sa.sa_mask, SIGABRT);
			sigaddset(&sa.sa_mask, SIGSEGV);
		}
		CHECK(sigaction(SIGABRT, &sa, NULL) == 0);
		CHECK(sigaction(SIGSEGV, &sa, NULL) == 0);
		(void)raise(where == OWN_ABORT ? SIGABRT : SIGSEGV);
		_exit(4);
	}
	if (where == READER_GONE || where == READER_GONE_JUMPS ||
	    where == READER_GONE_THREADS) {
		CHECK(pipe(fds) == 0 && close(fds[0]) == 0);
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		signal(SIGPIPE, where == READER_GONE_JUMPS ? jumps_out :
		    SIG_DFL);
		if (where == READER_GONE_JUMPS)
			signal(SIGABRT, notes_abort);
	}
	if (where == READER_GONE_THREADS) {	/* SIGPIPE to the process? */
		if (obm_test_on_pthread_call != NULL)
			obm_test_on_pthread_call("obm_raise", takes_its_time,
			    0);
		CHECK(pthread_create(&t, NULL, only_waits, (void *)&locked) ==
		    0);
		while (!locked)
			usleep(1000);
	}
	if (where == FULL_SOCKET)
		CHECK(dup2(full_socket(), STDERR_FILENO) == STDERR_FILENO);
	if (where == FULL_PIPE || where == FULL_STDERR ||
	    where == FULL_STDERR_SIGNALS || where == FULL_STDERR_NO_MASK ||
	    where == FULL_STDERR_HEARTBEAT || where == FULL_STDERR_ABORTED ||
	    JUMPS(where)) {
		CHECK(pipe(fds) == 0);
		CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
		while (write(fds[1], block, sizeof(block)) > 0)
			;
		while (write(fds[1], block, 1) > 0)
			;
		CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
		if (where != FULL_PIPE)
			CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		else {
			locked_stream = fdopen(fds[1], "w");
			CHECK(locked_stream != NULL &&
			    fputs("x", locked_stream) >= 0);
		}
	}
	if (where == STREAM_LOCKED || where == IN_FORK ||
	    where == IN_FORK_CAUGHT) {	/* the last two: a second thread */
		locked_stream = fopen("/dev/null", "w");
		CHECK(locked_stream != NULL && fputs("x", locked_stream) >= 0);
		CHECK(pthread_create(&t, NULL, locks_stream,
		    (void *)&locked) == 0);
		while (!locked)
			usleep(1000);
	}
	if (where == IN_FORK || where == IN_FORK_CAUGHT) {
		CHECK(pthread_atfork(makes_error, NULL, NULL) == 0);
		(void)fork();
	} else if (sigsetjmp(out_of_error,
	    where != FULL_STDERR_JUMPS_FULL_MASK) == 0) {
		if (where == FULL_STDERR_JUMPS_FULL_MASK) {
			memset(&sa, 0, sizeof(sa));
			sa.sa_handler = jumps_out;
			(void)sigfillset(&sa.sa_mask);
			CHECK(sigaction(SIGINT, &sa, NULL) == 0);
			CHECK(pthread_create(&t, NULL, interrupts, &self) ==
			    0);
		} else if (JUMPS(where)) {
			signal(SIGALRM, jumps_out);
			/* only one that waits already: the program's handler
			   for SIGABRT runs with the others open */
			if (where == FULL_STDERR_JUMPS_CAUGHT)
				every.it_interval.tv_usec = 0;
			CHECK(setitimer(ITIMER_REAL, &every, NULL) == 0);
		}
		if (where == FULL_STDERR_ABORTED) {
			/* the signal waits for the thread with the error */
			sigemptyset(&set);
			sigaddset(&set, SIGABRT);
			CHECK(pthread_sigmask(SIG_BLOCK, &set, NULL) == 0);
			CHECK(pthread_create(&t, NULL, aborts_process, NULL) ==
			    0);
			CHECK(pthread_sigmask(SIG_UNBLOCK, &set, NULL) == 0);
		}
		if (where == FULL_STDERR_HEARTBEAT) {
			memset(&sa, 0, sizeof(sa));
			sa.sa_handler = heartbeat;
			CHECK(sigaction(SIGALRM, &sa, NULL) == 0);
			signal(SIGABRT, hangs);
			every.it_interval.tv_usec = 30000;
			CHECK(setitimer(ITIMER_REAL, &every, NULL) == 0);
		}
		if (where == FULL_STDERR_NO_MASK)	/* as a sandbox may */
			obm_test_on_pthread_call("pthread_sigmask", NULL, 1);
		makes_error();
	}
	_exit(3);
}

/* no_abort: the C library's abort() is not needed for it, either */
static void
errors_end_program(int no_abort, unsigned int cases, const char *fails)
{
	int again = 0, bad = 0, early = 0, i, ran, status, tries;
	int most = 1000;
	pid_t pid, ended;
	char x[4];

	for (i = 0; i < ERRORS_IN; i++) {
		if (!(cases & 1U << i))
			continue;
		CHECK(pipe(abort_seen) == 0);
		CHECK(fcntl(abort_seen[0], F_SETFL, O_NONBLOCK) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			if (no_abort)
				obm_test_no_abort(1);
			if (fails != NULL)
				obm_test_on_pthread_call(fails, NULL, 1);
			error_in((enum error_in)i);
		}
		for (tries = ended = 0; tries < most && ended == 0; tries++) {
			ended = waitpid(pid, &status, WNOHANG);
			if (ended == 0)
				usleep(10000);
		}
		if (ended == 0) {
			(void)kill(pid, SIGKILL);
			CHECK(waitpid(pid, &status, 0) == pid);
			fprintf(stderr, "an error in %s does not end it\n",
			    error_in_name[i]);
			bad++;
			most = 100;	/* it has failed: be quick now */
		} else if (JUMPS(i) && WIFEXITED(status) &&
		    WEXITSTATUS(status) == 3 && early++ < 2) {
			/*
			 * A busy machine: the signal came after erring was
			 * set, but before the library had blocked it.
			 */
			close(abort_seen[0]);
			close(abort_seen[1]);
			i--;
			continue;
		} else if (i == IN_FORK_CAUGHT && WIFSIGNALED(status) &&
		    WTERMSIG(status) == SIGKILL) {
			;	/* the last step where fork() blocks SIGABRT */
		} else if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) {
			fprintf(stderr, "an error in %s ended it with status "
			    "%#x\n", error_in_name[i], (unsigned)status);
			bad++;
		}
		/*
		 * The handler runs once, as with abort().  Twice if somebody
		 * else sent the signal, too, and the library cannot take it
		 * away; or if a busy machine sent it late.
		 */
		ran = (int)read(abort_seen[0], x, sizeof(x));
		if (i == FULL_STDERR_ABORTED && ran == 2 &&
		    (fails != NULL || !takes_signals()))
			ran = 1;
		if (i == FULL_STDERR_ABORTED && ran != 1 && again++ < 2)
			i--;
		else if ((i == CAUGHT || i == HANDLER_FAILS ||
		    i == FULL_STDERR_ABORTED ||
		    i == FULL_STDERR_JUMPS_CAUGHT) && ran != 1) {
			fprintf(stderr, "the handler for SIGABRT of %s did not "
			    "run once\n", error_in_name[i]);
			bad++;
		}
		close(abort_seen[0]);
		close(abort_seen[1]);
	}
	CHECK(!bad);
}

static void
t_error_ends_program(void)
{
	errors_end_program(0, ~(1U << FULL_STDERR_NO_MASK), NULL);	/* a hook */
}

/*
 * The message arrives wherever stderr takes it in time, although poll() may
 * say that it does not (a socket in part full, on Linux and Solaris), and
 * although signals interrupt the wait for a slow reader.  In a pipe in packet
 * mode (Linux) each write() takes a slot: a message in pieces waited for the
 * second one, for good.
 */
enum message_to { SOCKET, PACKETS, SLOW_READER, TERMINAL, PLAIN_FILE,
	MESSAGES_TO };
static const char *const message_to_name[] = { "a socket that is a third full",
	"a pipe with room for one packet", "a pipe whose reader is slow",
	"a terminal", "a file" };

static int
fill_fd(int fd, size_t most)
{
	static char block[1000];
	size_t n = 0;
	ssize_t r;

	while (n < most && (r = write(fd, block, sizeof(block))) > 0)
		n += (size_t)r;
	return (int)n;
}

/* does send(2) wait for room in a full local socket, whatever the flags? */
static int
send_waits(void)
{
#if OBM_HAVE_SEND
	int fds[2], status, flags = MSG_DONTWAIT;
	pid_t pid;

#ifdef MSG_NBIO
	flags |= MSG_NBIO;
#endif
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
	(void)fill_fd(fds[1], (size_t)-1);
	while (write(fds[1], "", 1) > 0)
		;
	CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		signal(SIGALRM, SIG_DFL);
		alarm(2);
		(void)!send(fds[1], "x", 1, flags);
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	close(fds[0]);
	close(fds[1]);
	return !WIFEXITED(status);
#else
	return 0;
#endif
}

/* returns 1 if the message arrived, 0 if not, -1 if there is no such stderr */
static int
message_arrives(enum message_to where, int *status)
{
	/* more than a pipe holds: with 64K pages that is 1M */
	static char got[2 << 20];
	static volatile char *ready;	/* the child comes to its error */
	size_t n = 0;
	ssize_t r;
	int fds[2], full, tries;
	pid_t pid, ended = 0;

	if (where == SOCKET) {
#if OBM_HAVE_SEND
		CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
#else
		return -1;
#endif
	} else if (where == PACKETS) {
#ifdef O_DIRECT
		if (pipe2(fds, O_DIRECT) != 0)
			return -1;
#else
		return -1;
#endif
	} else if (where == TERMINAL) {
		fds[0] = posix_openpt(O_RDWR | O_NOCTTY);
		if (fds[0] == -1 || grantpt(fds[0]) != 0 ||
		    unlockpt(fds[0]) != 0 || ptsname(fds[0]) == NULL)
			return -1;
		fds[1] = open(ptsname(fds[0]), O_RDWR | O_NOCTTY);
		if (fds[1] == -1)
			return -1;
	} else if (where == PLAIN_FILE) {
		char name[] = "/tmp/obmtest.XXXXXX";

		fds[1] = mkstemp(name);
		if (fds[1] == -1)
			return -1;
		fds[0] = open(name, O_RDONLY);
		CHECK(unlink(name) == 0 && fds[0] != -1);
	} else
		CHECK(pipe(fds) == 0);
	CHECK(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK) == 0);
	/* GNU/Hurd: to the last byte, or poll() promises room at once */
	while (where == SLOW_READER && write(fds[1], got, 512) > 0)
		;
	full = where < TERMINAL ? fill_fd(fds[1], (size_t)-1) : 0;
	while (where == SLOW_READER && write(fds[1], "", 1) > 0)
		;		/* no room for the message (Solaris) */
	if (where == SOCKET) {
		for (r = tries = 0; r == 0 && tries < 500; tries++) {
			while (read(fds[0], got, sizeof(got)) > 0)
				;	/* Solaris: not all at once */
			r = fill_fd(fds[1], (size_t)full / 3);
			if (r == 0)
				usleep(10000);
		}
		CHECK(r > 0);
	} else if (where == PACKETS)
		CHECK(read(fds[0], got, 1000) == 1000);
	CHECK(fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) & ~O_NONBLOCK) ==
	    0);
	if (ready == NULL)
		ready = mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_SHARED |
		    MAP_ANONYMOUS, -1, 0);
	CHECK(ready != MAP_FAILED);
	*ready = 0;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		if (where == SLOW_READER)
			signals_all_the_time();
		*ready = 1;
		makes_error();
		_exit(3);
	}
	if (where != TERMINAL)	/* what it holds may be lost at the last close */
		close(fds[1]);
	for (tries = 0; where == SLOW_READER && !*ready && tries < 1000;
	    tries++)
		usleep(1000);
	if (where == SLOW_READER)
		usleep(50000);
	for (tries = 0; tries < 1000 && ended == 0; tries++) {
		ended = waitpid(pid, status, WNOHANG);
		if (where == SLOW_READER || ended != 0)
			while (n < sizeof(got) - 1 && (r = read(fds[0], got + n,
			    sizeof(got) - 1 - n)) > 0)
				n += (size_t)r;
		if (ended == 0)
			usleep(10000);
	}
	if (ended == 0) {
		(void)kill(pid, SIGKILL);
		CHECK(waitpid(pid, status, 0) == pid);
	}
	close(fds[0]);
	if (where == TERMINAL)
		close(fds[1]);
	for (full = 0; (size_t)full + 9 <= n; full++)
		if (memcmp(got + full, "in free()", 9) == 0)
			return 1;
	return 0;
}

static void
t_error_message_arrives(void)
{
	int bad = 0, i, n, r, status = 0, tries;

	for (i = 0; i < MESSAGES_TO; i++) {
		/*
		 * A busy machine may be too slow for the slow reader, or hold
		 * up the message until he reads: not every try, and not one.
		 */
		n = i == SLOW_READER ? 5 : 1;
		tries = i == SLOW_READER ? 20 : 1;
		do {
			r = message_arrives((enum message_to)i, &status);
			if (r == 1)
				n--;
		} while (r != -1 && n > 0 && --tries > 0);
		if (r != -1)
			r = n == 0;
		if (r == -1) {
			fprintf(stderr, "%s: there is none here\n",
			    message_to_name[i]);
			continue;
		}
		if (r == 0 && i == SOCKET && WIFSIGNALED(status) &&
		    WTERMSIG(status) == SIGABRT && send_waits()) {
			fprintf(stderr, "%s: the message was lost, as it may "
			    "be here: poll() can say that there is no room, "
			    "and send() waits for it whatever the flags\n",
			    message_to_name[i]);
			continue;
		}
		if (r == 0 || !WIFSIGNALED(status) ||
		    WTERMSIG(status) != SIGABRT) {
			fprintf(stderr, "the message to %s %s, status %#x\n",
			    message_to_name[i], r ? "arrived" : "was lost",
			    (unsigned)status);
			bad++;
		}
	}
	usleep(50000);		/* signals_all_the_time() ends */
	CHECK(!bad);
}

/* A very long program name leaves room for the message itself. */
static void
t_error_long_name(void)
{
	static char name[2000];
	char out[1024];
	size_t n = 0;
	ssize_t r;
	int fds[2], status;
	pid_t pid;

	memset(name, 'n', sizeof(name) - 1);
	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		execl(progpath, name, "double_free_default", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	while (n < sizeof(out) - 1 &&
	    (r = read(fds[0], out + n, sizeof(out) - 1 - n)) > 0)
		n += (size_t)r;
	out[n] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (!WIFSIGNALED(status) || strstr(out, "double free") == NULL)
		fprintf(stderr, "it ended with status %#x and said: %s\n",
		    (unsigned)status, out);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	CHECK(strstr(out, "double free") != NULL);
	if (strspn(out, "n") < 200)	/* Solaris: 127 */
		skip("the C library cuts a program's name short here itself");
}

static void
t_static_error_without_abort(void)
{
	errors_end_program(1, ~0U, NULL);
}

/*
 * Without sigtimedwait() (Darwin, OpenBSD).  Not with the timer: on Linux it
 * does not go on then, which cannot be helped there.
 */
static void
t_static_error_no_sigtimedwait(void)
{
	errors_end_program(1, ~(1U << FULL_STDERR_HEARTBEAT |
	    1U << FULL_STDERR_NO_MASK), "sigtimedwait");
}

/*
 * A sandbox may end a thread, not the program, for a system call that it does
 * not expect; after an error the other threads would go on.  So what arrived
 * meanwhile is asked for only if the message took its time.
 */
static void
sigpending_is_asked(void)
{
	_exit(33);
}

/* 1: the library asked; 0: it did not, and the program ended */
static int
error_asks(int full)
{
	static char block[4096];
	int fds[2], status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(pipe(fds) == 0);
		CHECK(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0);
		while (full && write(fds[1], block, sizeof(block)) > 0)
			;
		CHECK(fcntl(fds[1], F_SETFL, 0) == 0);
		CHECK(dup2(fds[1], STDERR_FILENO) == STDERR_FILENO);
		signal(SIGABRT, returns_from_signal);
		obm_test_on_pthread_call("sigpending", sigpending_is_asked, 0);
		if (!full)	/* on a slow or busy machine, too */
			obm_test_clock(1000);
		makes_error();
		_exit(3);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 33)
		return 1;
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
	return 0;
}

static void
t_static_error_asks_little(void)
{
	CHECK(!error_asks(0));
}

static void
t_static_error_waited_asks(void)
{
	CHECK(error_asks(1));
}

/*
 * poll() may say at once that there is room, and the write() takes long all the
 * same: a file on a busy disk.  A signal that arrives then is one whose handler
 * must not run, since it could jump out of the error.
 */
static void
signal_during_write(void)
{
	(void)kill(getpid(), SIGUSR1);
}

static void
handler_runs(int sig)
{
	(void)sig;
	_exit(34);
}

static void
slow_write_takes(long ns)
{
	int status;
	pid_t pid;

	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		on_every(SIGABRT, returns_from_signal);
		on_every(SIGUSR1, handler_runs);
		obm_test_on_pthread_call("obm_write", signal_during_write, 0);
		obm_test_clock(ns);
		makes_error();
		_exit(3);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 34)
		fprintf(stderr, "another signal's handler ran in the error\n");
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}

static void
t_static_error_slow_write(void)
{
	slow_write_takes(1000000);
}

/* a clock with steps of 10 ms (GNU/Hurd) mostly says that no time went by */
static void
t_static_error_coarse_clock(void)
{
	slow_write_takes(0);
}

static void
raise_is_refused(void)
{
	obm_test_on_pthread_call("obm_raise", raise_is_refused, EPERM);
}

static double
ms_since(const struct timespec *t0)
{
	struct timespec t;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
	return (double)(t.tv_sec - t0->tv_sec) * 1e3 +
	    (double)(t.tv_nsec - t0->tv_nsec) / 1e6;
}

#ifdef CLONE_NEWPID
/*
 * Linux ignores every signal that process 1 of a container sends itself and
 * does not catch, SIGKILL too: only the trap that ends abort() is left.  If the
 * program catches the trap's signal and the handler returns, the trap comes
 * again, for good.
 */
static int
error_ends_pid1(int catches, int old_abort, int refused)
{
	struct timespec t0;
	pid_t pid, ended = 0;
	int status, tries;

	if (unshare(CLONE_NEWUSER | CLONE_NEWPID) != 0)
		return 77;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (refused)
			raise_is_refused();
		if (catches) {
			signal(SIGSEGV, returns_from_signal);
			signal(SIGBUS, returns_from_signal);
			signal(SIGILL, returns_from_signal);
			signal(SIGTRAP, returns_from_signal);
		}
		if (old_abort)
			obm_test_no_abort(2);
		if (getpid() == 1)
			makes_error();
		_exit(3);
	}
	for (tries = 0; tries < 1000 && ended == 0; tries++) {
		ended = waitpid(pid, &status, WNOHANG);
		if (ended == 0)
			usleep(10000);
	}
	if (ended == 0)
		(void)kill(pid, SIGKILL);	/* from outside it works */
	if (refused && ended == pid && ms_since(&t0) >= 1000)
		return 2;
	return ended == pid && WIFSIGNALED(status) ? 0 : 1;
}

static void
errors_end_pid1(int old_abort)
{
	int catches, status, bad = 0;
	pid_t pid;

	for (catches = 0; catches < 2; catches++) {
		pid = fork();		/* one such container for each process */
		CHECK(pid >= 0);
		if (pid == 0)
			_exit(error_ends_pid1(catches, old_abort, 0));
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status));
		if (WEXITSTATUS(status) == 77)
			skip("this program may not make a PID namespace here");
		if (WEXITSTATUS(status) != 0) {
			fprintf(stderr, "an error in process 1 of a container "
			    "did not end it%s\n", catches ? ", which catches "
			    "the signals of faults" : "");
			bad++;
		}
	}
	CHECK(!bad);
}

static void
t_error_ends_pid1(void)
{
	errors_end_pid1(0);
}

/* glibc's abort() before 2.41 (a stand-in for it) */
static void
t_static_old_abort_ends_pid1(void)
{
	errors_end_pid1(1);
}

/*
 * Where a sandbox refuses the signal to the thread, the library waits for the
 * one to the process to end it (static_abort_refused_thread), but not here: the
 * other threads would go on for a second.  Three tries: a busy machine.
 */
static void
t_static_abort_refused_pid1(void)
{
	int status, tries;
	pid_t pid;

	for (tries = 0; tries < 3; tries++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0)
			_exit(error_ends_pid1(0, 0, 1));
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status));
		if (WEXITSTATUS(status) == 77)
			skip("this program may not make a PID namespace here");
		CHECK(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 2);
		if (WEXITSTATUS(status) == 0)
			return;
	}
	fprintf(stderr, "it took a second, three times\n");
	CHECK(tries < 3);
}
#endif

#ifdef HAVE_RAW_FORK
/*
 * An error in a child made past the C library's fork() ends that child, not its
 * parent.  musl's raise(), pthread_kill() and abort() signal the thread ID that
 * the library remembers, which there is one of the parent's.
 */
static void
t_raw_fork_error_spares_parent(void)
{
	pid_t parent, child;
	sigset_t set;
	int control, status;

	free(malloc(1));
	parent = fork();
	CHECK(parent >= 0);
	if (parent == 0) {
		child = raw_fork();
		CHECK(child >= 0);
		if (child == 0) {
			makes_error();
			_exit(3);
		}
		CHECK(waitpid(child, &status, 0) == child);
		CHECK(WIFSIGNALED(status));	/* it ended, in any case */
		if (WTERMSIG(status) == SIGABRT)
			_exit(0);
		child = raw_fork();		/* and without an error? */
		CHECK(child >= 0);
		if (child == 0) {
			sigemptyset(&set);
			(void)pthread_sigmask(SIG_BLOCK, &set, NULL);
			_exit(0);
		}
		CHECK(waitpid(child, &control, 0) == child);
		if (control == status)
			_exit(4);
		fprintf(stderr, "the child ended with status %#x\n",
		    (unsigned)status);
		_exit(1);
	}
	CHECK(waitpid(parent, &status, 0) == parent);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 4)
		skip("the C library's own pthread_sigmask() crashes in such a "
		    "child here; the parent goes on");
	if (WIFSIGNALED(status))
		fprintf(stderr, "the parent was ended by signal %d\n",
		    WTERMSIG(status));
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

static void
t_static_random_error_ends(void)
{
	uintptr_t a[9];

	free(malloc(100));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	in_generator = 1;
	errors_end_program(0, 1U << PLAIN | 1U << HANDLER_FAILS |
	    1U << FULL_STDERR, NULL);
}

/*
 * Without random bytes from the system there is no safe way on: the program
 * ends, with a message, and only that program.  In a child made past the C
 * library's fork(), musl's raise() signals the parent.
 */
static void
t_static_no_entropy(void)
{
	char out[512];
	uintptr_t a[9];
	int fds[2], status, i;
	pid_t pid, child;
	ssize_t n;

	free(malloc(100));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	for (i = 0; i < 2; i++) {
		CHECK(pipe(fds) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
#ifdef HAVE_RAW_FORK
			child = i == 1 ? raw_fork() : 0;
#else
			child = 0;
#endif
			CHECK(child >= 0);
			if (child == 0) {
				CHECK(dup2(fds[1], STDERR_FILENO) ==
				    STDERR_FILENO);
				obm_test_on_pthread_call("getentropy", NULL, 1);
				free(malloc(100));	/* draws anew */
				_exit(3);
			}
			CHECK(waitpid(child, &status, 0) == child);
			_exit(WIFSIGNALED(status) ? 0 : 1);
		}
		close(fds[1]);
		CHECK(waitpid(pid, &status, 0) == pid);
		n = read(fds[0], out, sizeof(out) - 1);
		CHECK(n >= 0);
		out[n] = '\0';
		close(fds[0]);
		fprintf(stderr, "%s: status %#x, message: %s\n", i == 0 ?
		    "a program" : "a child past fork()", (unsigned)status, out);
#ifdef HAVE_RAW_FORK
		if (i == 1) {		/* the parent of such a child goes on */
			CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
			break;
		}
#endif
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
		CHECK(strstr(out, "random bytes") != NULL);
	}
}

/* no signal to the thread, nor a change of what SIGABRT does: a handler that
   returns stays there, and there is nothing to wait for */
static void
sigaction_is_refused(void)
{
	obm_test_on_pthread_call("sigaction", raise_is_refused, EPERM);
}

static void
t_static_abort_at_once(void)
{
	struct timespec t0;
	double ms, least = 1e9;
	int i, status;
	pid_t pid;
	char *p;

	for (i = 0; i < 9; i++) {
		if (i % 3 == 0 && i != 0) {
			CHECK(least < 1000);
			least = 1e9;
		}
		p = malloc(32);
		CHECK(p != NULL && clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			/* ESRCH: Darwin, the one case for a signal to all */
			if (i < 3)
				obm_test_on_pthread_call("obm_raise",
				    kill_is_refused, ESRCH);
			else if (i < 6)
				raise_is_refused();
			else
				obm_test_on_pthread_call("obm_raise",
				    sigaction_is_refused, EPERM);
			on_every(SIGABRT, returns_from_signal);
			free(p);
			free(p);
			_exit(1);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		ms = ms_since(&t0);
		CHECK(WIFSIGNALED(status) && WTERMSIG(status) ==
		    (i < 6 ? SIGABRT : SIGKILL));
		if (ms < least)
			least = ms;
		free(p);
	}
	if (least >= 1000)
		fprintf(stderr, "it took %.0f ms at least\n", least);
	CHECK(least < 1000);
}

/*
 * A sandbox may refuse a signal to one thread and allow it to the process:
 * then SIGABRT must be sent that way.  glibc's abort() ends the program with
 * SIGSEGV otherwise.
 */
static void
kill_is_asked(void)
{
	_exit(33);
}

static void
now_wait_for_kill(void)
{
	obm_test_on_pthread_call("kill", kill_is_asked, 0);
}

static void
t_static_abort_refused(void)
{
	char *p = malloc(32);
	int status, handler;
	pid_t pid;

	CHECK(p != NULL);
	for (handler = 0; handler < 2; handler++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			if (handler)
				signal(SIGABRT, returns_from_signal);
			obm_test_on_pthread_call("obm_raise",
			    now_wait_for_kill, EPERM);
			free(p);
			free(p);
			_exit(1);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 33);
	}
}

static void *
spins(void *arg)
{
	for (;;)
		__asm__ volatile("");
	return arg;
}

/*
 * The same with the error in a second thread: the system gives SIGABRT to the
 * first one, perhaps, and SIGKILL must not come before that thread has taken
 * it.  A crash that leaves no core file, and looks as if somebody had killed
 * the program, is hard to explain.
 * With more busy threads than processors, the first one may have to wait.
 */
static void
t_static_abort_refused_thread(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	int i, status, killed = 0;
	sigset_t set, was;
	pid_t pid;
	pthread_t t;

	n = n < 1 ? 2 : n > 16 ? 32 : 2 * n;
	for (i = 0; i < 30; i++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			raise_is_refused();
			(void)sigfillset(&set);
			CHECK(pthread_sigmask(SIG_BLOCK, &set, &was) == 0);
			while (n-- > 0)
				CHECK(pthread_create(&t, NULL, spins, NULL) ==
				    0);
			CHECK(pthread_sigmask(SIG_SETMASK, &was, NULL) == 0);
			CHECK(pthread_create(&t, NULL, makes_error_thread,
			    NULL) == 0);
			(void)spins(NULL);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFSIGNALED(status));
		if (WTERMSIG(status) != SIGABRT)
			killed++;
	}
	if (killed != 0)
		fprintf(stderr, "%d of 30 ended by another signal\n", killed);
	CHECK(killed == 0);
}

/* C23 requires a valid alignment; 0 is not one. */
static void
t_free_aligned_sized_zero(void)
{
	free_aligned_sized(malloc(32), 0, 32);
}

/*
 * fork() must not deadlock against the C library's own locks.  libc
 * calls malloc while holding them (getline holds its stream's lock;
 * fflush(NULL) holds the stream list lock and waits for each stream;
 * NSS holds its database lock), and fork() takes them after the fork
 * handlers have run.  A fork handler that took the allocator's locks
 * closed a cycle: forking thread (pool locks) -> stream list lock ->
 * stream lock -> pool lock.  Found by review: hung on glibc and musl.
 */
static FILE *io_file;
static volatile int io_stop;

static void *
io_reader(void *arg)
{
	(void)arg;
	while (!io_stop) {
		char *b = NULL;
		size_t n = 0;

		rewind(io_file);
		(void)getline(&b, &n, io_file);
		free(b);
	}
	return NULL;
}

static void *
io_flusher(void *arg)
{
	(void)arg;
	while (!io_stop)
		fflush(NULL);
	return NULL;
}

static void
fork_for(int secs)
{
	time_t t0 = time(NULL);
	int status;

	while (time(NULL) - t0 < secs) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0)
			_exit(0);
		CHECK(waitpid(pid, &status, 0) == pid);
	}
}

static void
t_fork_stdio(void)
{
	pthread_t a, b;

	/*
	 * Any file will do: read our own program, which whatever runs this
	 * test can read.  Not /etc/passwd: a confined SELinux domain
	 * (Fedora's container_t) may not read it.
	 */
	io_file = fopen(progpath, "r");
	CHECK(io_file != NULL);
	CHECK(pthread_create(&a, NULL, io_reader, NULL) == 0);
	CHECK(pthread_create(&b, NULL, io_flusher, NULL) == 0);
	fork_for(3);			/* a deadlock: the runner's alarm */
	io_stop = 1;
	pthread_join(a, NULL);
	pthread_join(b, NULL);
}

#include <pwd.h>

static void *
nss_looker(void *arg)
{
	(void)arg;
	/*
	 * Reentrant calls only: getpwnam() shares one static buffer and is
	 * not thread-safe (musl's has no lock: two threads realloc'ing it
	 * is a use-after-free that the allocator rightly aborts on).
	 */
	while (!io_stop) {
		struct passwd pw, *res;
		char buf[4096];

		(void)getpwuid_r(getuid(), &pw, buf, sizeof(buf), &res);
		(void)getpwnam_r("root", &pw, buf, sizeof(buf), &res);
	}
	return NULL;
}

static void
t_fork_nss(void)
{
	pthread_t a, b;

	CHECK(pthread_create(&a, NULL, nss_looker, NULL) == 0);
	CHECK(pthread_create(&b, NULL, nss_looker, NULL) == 0);
	fork_for(3);
	io_stop = 1;
	pthread_join(a, NULL);
	pthread_join(b, NULL);
}

/*
 * With no lock held across fork(), another thread may be inside the
 * allocator at the moment of the fork.  The child sets such a pool
 * aside: its state may be half-updated.  Freeing its memory in the
 * child must leak it quietly (common: a child freeing what its parent
 * built), new allocations must come from another pool, and anything
 * that needs its metadata (realloc) must abort cleanly.  The hook marks
 * this thread's pool busy, as if another thread were inside it.
 */
static void
t_static_fork_busy_pool_free(void)
{
	char *p = malloc(100), *q;
	int status;
	pid_t pid;

	memset(p, 1, 100);
	obm_test_mark_busy(1);
	pid = fork();
	obm_test_mark_busy(0);
	CHECK(pid >= 0);
	if (pid == 0) {
		free(p);			/* leaked, not used */
		q = malloc(100);		/* from another pool */
		CHECK(q != NULL && q != p);
		memset(q, 2, 100);
		free(q);
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	free(p);			/* the parent's pool is fine */
}

/*
 * OBM FIX (#21): the threads library may allocate while it answers the
 * allocator's own pthread_self() (MidnightBSD 4.0's libthr sets itself up
 * lazily, with calloc).  That allocation must be served, not recurse until
 * the stack runs out: SIGBUS in every program there.  The hook allocates
 * as libthr does, before returning; then malloc and fork must still work.
 */
static void
t_static_self_allocs(void)
{
	pid_t pid;
	int status;
	char *p;

	CHECK(obm_test_self_allocs != NULL);
	CHECK(obm_test_self_allocs() == 1);
	p = malloc(100);
	CHECK(p != NULL);
	memset(p, 1, 100);
	free(p);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		free(malloc(100));
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * Once the threads library has been seen ready, the allocator never asks
 * pthread_self() again (OBM FIX #21, found by review): asking set a
 * thread-local "inside pthread_self()" flag around every lock, and a
 * signal handler that allocated in that moment took no lock while other
 * threads ran.  The stand-in counts its calls; none may follow, in this
 * thread or a new one.
 */
static void *
alloc_some(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < 1000; i++)
		free(malloc((size_t)(i % 300) + 1));
	return NULL;
}

static void
t_static_threads_ready_once(void)
{
	pthread_t t;
	long n;

	CHECK(obm_test_self_calls != NULL);
	free(malloc(10));
	n = obm_test_self_calls();
	CHECK(n >= 1);
	alloc_some(NULL);
	CHECK(pthread_create(&t, NULL, alloc_some, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(obm_test_self_calls() == n);
}

/*
 * fork() waits for busy pools only briefly: the child sets aside any
 * that are still busy, so waiting longer gains nothing.  The wait was
 * 100 sched_yield() calls.  Where each yield gives the CPU to another
 * runnable thread for a whole time slice (Solaris: about 80 ms with 16
 * threads busy in malloc on 2 CPUs), one fork() took up to 8 seconds,
 * and fork_threads ran out of time.  The hook makes each yield sleep
 * 20 ms, as on such a system: fork() must still return within 1 s
 * (a bound in time, not in yields).
 */
static void
t_static_fork_wait_bounded(void)
{
	struct timespec a, b;
	double ms;
	int status;
	pid_t pid;

	free(malloc(1));			/* this thread's pool exists */
	obm_test_slow_yield(20);
	obm_test_mark_busy(1);
	clock_gettime(CLOCK_MONOTONIC, &a);
	pid = fork();
	if (pid == 0)
		_exit(0);
	clock_gettime(CLOCK_MONOTONIC, &b);
	obm_test_mark_busy(0);
	obm_test_slow_yield(0);
	CHECK(pid > 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
	if (ms >= 1000)
		fprintf(stderr, "fork() took %.0f ms with a busy pool\n", ms);
	CHECK(ms < 1000);
}

/*
 * Starts this program again as "<progpath> --options", with one variable
 * added to the environment (var NULL: none), and reads what it writes on
 * standard output (RUN_OUT), standard error (RUN_ERR) or both (RUN_BOTH)
 * into out; what it does not read goes to /dev/null.  Returns the status
 * waitpid() gives.  Not popen(): its /bin/sh may be a 32-bit program
 * (illumos' ksh93), which the dynamic linker kills when the 64-bit
 * library is preloaded, and the empty output then passed
 * conf_notdir_silent on OpenIndiana without running anything
 * (2026-12-22).
 */
enum { RUN_OUT = 1, RUN_ERR = 2, RUN_BOTH = 3 };

static int
run_self(const char *var, const char *val, int what, char *out,
    size_t outsz)
{
	char drain[256];
	size_t n = 0;
	ssize_t r;
	pid_t pid;
	int fds[2], null, st;

	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		null = open("/dev/null", O_WRONLY);
		if (null < 0 || dup2((what & RUN_OUT) ? fds[1] : null, 1) < 0 ||
		    dup2((what & RUN_ERR) ? fds[1] : null, 2) < 0)
			_exit(126);
		close(fds[0]);
		if (var != NULL && setenv(var, val, 1) != 0)
			_exit(126);
		execlp(progpath, progpath, "--options", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	while ((r = read(fds[0], n < outsz - 1 ? out + n : drain,
	    n < outsz - 1 ? outsz - 1 - n : sizeof(drain))) != 0) {
		if (r < 0) {
			CHECK(errno == EINTR);
			continue;
		}
		if (n < outsz - 1)
			n += (size_t)r;
	}
	out[n] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &st, 0) == pid);
	return st;
}

/*
 * Every option letter does what it says, its lowercase undoes it, S and s
 * set and clear the security set, and + - < > stop at their limits.  An
 * administrator's /etc/obsdmalloc.conf turns letters on, and a later
 * source turns them off with the lowercase: a letter that silently did
 * nothing would go unnoticed.  Each case runs in a fresh process
 * (options are read once), which prints what the hook reports.
 */
/*
 * Option M's default, the test's own copy of the rule in obm_port.h
 * (OBM_RANDMAP_DEFAULT): off on GNU/Hurd, where GNU Mach keeps a
 * process's page tables until it exits and random placement used up its
 * kernel map (OBM FIX #22); off on NetBSD, whose kernel panicked freeing
 * the page tables of a process that had used it (OBM FIX #23); on
 * everywhere else.
 */
#if defined(__gnu_hurd__) || defined(__NetBSD__)
#define WANT_M	"0"
#else
#define WANT_M	"1"
#endif

static void
t_static_option_letters(void)
{
	static const struct { const char *opts, *want; } cases[] = {
		/* canaries freecheck freeunmap guard junk realloc xmalloc
		 * cache pools M */
		{ "",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "C",		"1 0 0 0 1 0 0 64 8 " WANT_M },
		{ "Cc",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "F",		"0 1 1 0 1 0 0 64 8 " WANT_M },
		{ "Ff",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "Fu",		"0 1 0 0 1 0 0 64 8 " WANT_M },
		{ "U",		"0 0 1 0 1 0 0 64 8 " WANT_M },
		{ "Uu",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "G",		"0 0 0 1 1 0 0 64 8 " WANT_M },
		{ "Gg",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "J",		"0 0 0 0 2 0 0 64 8 " WANT_M },
		{ "JJJ",	"0 0 0 0 2 0 0 64 8 " WANT_M },
		{ "j",		"0 0 0 0 0 0 0 64 8 " WANT_M },
		{ "jjj",	"0 0 0 0 0 0 0 64 8 " WANT_M },
		{ "R",		"0 0 0 0 1 1 0 64 8 " WANT_M },
		{ "Rr",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "X",		"0 0 0 0 1 0 1 64 8 " WANT_M },
		{ "Xx",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "S",		"1 1 1 1 2 0 0 0 8 " WANT_M },
		{ "Ss",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "CFGSU",	"1 1 1 1 2 0 0 0 8 " WANT_M },
		{ "+",		"0 0 0 0 1 0 0 64 16 " WANT_M },
		{ "+++",	"0 0 0 0 1 0 0 64 32 " WANT_M },
		{ "-",		"0 0 0 0 1 0 0 64 4 " WANT_M },
		{ "---",	"0 0 0 0 1 0 0 64 2 " WANT_M },
		{ "<",		"0 0 0 0 1 0 0 32 8 " WANT_M },
		{ "<<<<<<<",	"0 0 0 0 1 0 0 0 8 " WANT_M },
		{ ">",		"0 0 0 0 1 0 0 128 8 " WANT_M },
		{ ">>>",	"0 0 0 0 1 0 0 256 8 " WANT_M },
		{ "Z",		"0 0 0 0 1 0 0 64 8 " WANT_M },
		{ "M",		"0 0 0 0 1 0 0 64 8 1" },
		{ "m",		"0 0 0 0 1 0 0 64 8 0" },
		{ "mM",		"0 0 0 0 1 0 0 64 8 1" },
		/* m must undo M where M is off by default too (Hurd, NetBSD) */
		{ "Mm",		"0 0 0 0 1 0 0 64 8 0" },
		{ "Sm",		"1 1 1 1 2 0 0 0 8 0" },
		{ "ms",		"0 0 0 0 0 0 0 64 8 0" },	/* s: j too */
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		char got[128];
		size_t n;

		(void)run_self("OBSDMALLOC_OPTIONS", cases[i].opts, RUN_OUT,
		    got, sizeof(got));
		n = strlen(got);
		if (n > 0 && got[n - 1] == '\n')
			got[n - 1] = '\0';
		if (strcmp(got, cases[i].want) != 0)
			fprintf(stderr, "options \"%s\": got \"%s\", want "
			    "\"%s\"\n", cases[i].opts, got, cases[i].want);
		CHECK(strcmp(got, cases[i].want) == 0);
	}
}

/*
 * Option M (the default): mappings land at random addresses, as every
 * mmap() does on OpenBSD.  Linux and FreeBSD randomise only where the
 * mapping area starts and then pack mappings next to each other, so an
 * overflow off the end of one large block ran into the next, and one
 * leaked address gave away the others.  Of 64 large blocks allocated in
 * a row, few may lie within 1 MiB of the one before (kernel placement:
 * all of them; random placement in 64 MiB windows: about 2).  Where
 * there is only a hint and the kernel ignores hints (the hint-only run
 * on FreeBSD), there is nothing to check.
 */
static void
t_mmap_scattered(void)
{
	enum { N = 64 };
	size_t sz = 256 * 1024;
	char *p[N];
	int i, close = 0;

	if (getenv("OBM_TEST_HINT_ONLY") != NULL)
		skip("this run places mappings by hints only, which the "
		    "kernel may ignore");
	for (i = 0; i < N; i++) {
		p[i] = malloc(sz);
		CHECK(p[i] != NULL);
		p[i][0] = 1;
	}
	for (i = 1; i < N; i++) {
		uintptr_t a = (uintptr_t)p[i - 1], b = (uintptr_t)p[i];

		if ((a > b ? a - b : b - a) < 1024 * 1024)
			close++;
	}
	if (close > 16)
		fprintf(stderr, "%d of %d blocks next to the previous one\n",
		    close, N - 1);
	CHECK(close <= 16);
	for (i = 0; i < N; i++)
		free(p[i]);
}

/*
 * Option M's range must hold neither this thread's stack (its growth
 * space below it) nor the space the system keeps for the data segment:
 * from the end of the program up to its data size limit, where that is
 * finite (FreeBSD: 32 GB; the hard limit, which a program may raise its
 * soft one to), else 4 GiB from the break.  NetBSD aarch64 puts programs
 * at 8 GiB, inside a range from 4 GiB up.  FreeBSD maps from the bottom
 * up, just above that space, and a range from 4 GiB up to the kernel's mappings put
 * every mapping in it, where a program's sbrk() would run out early.
 * FreeBSD 15 also places the main stack low (kern.elf64.aslr.stack), so
 * the stack cannot mark the top of the address space either.  The growth
 * space is the stack's size limit below it, the hard one where finite (a
 * program may raise its soft one to it), else the soft one, else the
 * 512 MiB the library assumes.  Until 2026-12-07 only the stack's own
 * address was checked (mutant randmap_stack_growth).
 */
static void
t_static_randmap_range(void)
{
	extern char end;
	uintptr_t r[2], here = (uintptr_t)&r, d0 = (uintptr_t)&end, d1 = 0;
	uintptr_t cap = (uintptr_t)1 << 40, s0 = (uintptr_t)512 << 20;
	struct rlimit rl;

	free(malloc(1));	/* set up (a static DragonFly program waits) */
	obm_test_randmap_range(r);
	CHECK(r[1] != 0);		/* there must be one */
	CHECK(r[0] < r[1]);
	if (getrlimit(RLIMIT_STACK, &rl) == 0) {
		if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < cap)
			s0 = (uintptr_t)rl.rlim_max;
		else if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < cap)
			s0 = (uintptr_t)rl.rlim_cur;
	}
	s0 = here > s0 ? here - s0 : 0;
	if (!(r[1] <= s0 || r[0] > here))
		fprintf(stderr, "range %#lx..%#lx overlaps the stack at %#lx "
		    "or its growth space from %#lx\n", (unsigned long)r[0],
		    (unsigned long)r[1], (unsigned long)here,
		    (unsigned long)s0);
	CHECK(r[1] <= s0 || r[0] > here);
#if OBM_HAVE_SBRK
	d0 = (uintptr_t)sbrk(0);	/* the break: Linux puts it past end */
	d1 = d0 + ((uintptr_t)4 << 30);	/* no finite limit: 4 GiB */
#endif
	/* the hard limit, as a program may raise its soft one */
	if (getrlimit(RLIMIT_DATA, &rl) == 0) {
		if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < cap)
			d1 = d0 + (uintptr_t)rl.rlim_max;
		else if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < cap)
			d1 = d0 + (uintptr_t)rl.rlim_cur;
	}
	if (d1 != 0) {
		if (!(r[1] <= d0 || r[0] >= d1))
			fprintf(stderr, "range %#lx..%#lx overlaps the data "
			    "segment's space %#lx..%#lx\n", (unsigned long)r[0],
			    (unsigned long)r[1], (unsigned long)d0,
			    (unsigned long)d1);
		CHECK(r[1] <= d0 || r[0] >= d1);
	}
}

/*
 * The test's own number for mseal(2), so that a library built with headers
 * that lack it fails here instead of being excused (OBM FIX #37).
 */
#if defined(__linux__) && !defined(SYS_mseal) && !defined(__alpha__) && \
    !defined(__mips__) && !(defined(__x86_64__) && defined(__ILP32__))
#define SYS_mseal	462
#endif

/*
 * Can this kernel lock a mapping's protection for good?  Asked of a
 * scratch mapping, independently of the library: Linux 6.10+ mseal(2),
 * FreeBSD's PROT_MAX.  0: the library cannot either, nothing to check.
 */
static int
kernel_can_seal(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	int ok = 0;
	void *p;

#if defined(SYS_mseal)
	p = mmap(NULL, pg, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED)
		return 0;
	ok = syscall(SYS_mseal, p, pg, 0) == 0 &&
	    mprotect(p, pg, PROT_READ | PROT_WRITE) != 0;
	if (!ok)
		munmap(p, pg);
#elif defined(PROT_MAX)
	p = mmap(NULL, pg, PROT_READ | PROT_MAX(PROT_READ),
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED)
		return 0;
	ok = mprotect(p, pg, PROT_READ | PROT_WRITE) != 0;
	munmap(p, pg);
#else
	(void)pg;
	(void)p;
#endif
	return ok;
}

/*
 * OpenBSD makes the options page (the option values and the table of
 * pools) and the block of pool descriptors with its guard pages immutable
 * (mimmutable(2)): not even mprotect() can then make the page writable
 * or the guard pages accessible.  Here: mseal(2) on Linux 6.10+,
 * PROT_MAX on FreeBSD.  Before, read-only was only PROT_READ, which any
 * code that could call mprotect() could undo.
 *
 * The pools' random bytes are in OpenBSD's descriptors, so in immutable
 * memory; here they have a mapping of their own (OBM FIX #5), whose guard
 * pages could still be opened until 2026-12-28 (OBM FIX #31).
 */
/*
 * Can the protection of the page at p, now has, still be changed?  Linux's
 * mseal(2) refuses every mprotect(), even one that changes nothing.
 * FreeBSD's PROT_MAX refuses only a right the page may never get: ask for
 * the one it lacks, without the other of the two, since a system may forbid
 * memory that is both writable and executable whether it is sealed or not
 * (until 2026-12-28 these tests then showed nothing).  Put back at once, so
 * that a failing test does not crash.
 */
static int
page_opens(uintptr_t p, int has)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *page = (void *)(p & ~((uintptr_t)pg - 1));
	int ask = has;

#if !defined(SYS_mseal)
	ask = PROT_READ | ((has & PROT_WRITE) ? PROT_EXEC : PROT_WRITE);
#endif
	if (mprotect(page, pg, ask) != 0)
		return 0;
	(void)mprotect(page, pg, has);
	return 1;
}

static int
rw_page_opens(uintptr_t p, const char *what)
{
	if (!page_opens(p, PROT_READ | PROT_WRITE))
		return 0;
	fprintf(stderr, "the %s can still be changed by mprotect()\n", what);
	return 1;
}

static const char *sealed_name[] = { "options page", "pool block",
    "random state", "process-wide generator" };

static void
check_sealed(void)
{
	uintptr_t a[9];
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	int i, n;

	obm_test_sealed_areas(a);
	CHECK(a[0] != 0 && a[2] != 0 && a[4] != 0);
	if (mprotect((void *)a[0], a[1], PROT_READ | PROT_WRITE) == 0)
		fprintf(stderr, "options page made writable again\n");
	CHECK(mprotect((void *)a[0], a[1], PROT_READ | PROT_WRITE) != 0);
	/*
	 * the first and last guard pages of the pool block and of the random
	 * state can never be made writable (FreeBSD's PROT_MAX cannot say
	 * "no access", so there they may become readable at most)
	 */
	for (n = 1; n < 4; n++) {
		int lo, hi;

		i = n == 3 ? 7 : 2 * n;
		if (n == 3 && a[i] == 0)
			break;		/* the C library's generator */

		lo = mprotect((void *)a[i], pg, PROT_READ | PROT_WRITE);
		hi = mprotect((void *)(a[i] + a[i + 1] - pg), pg,
		    PROT_READ | PROT_WRITE);
		if (lo == 0 || hi == 0)
			fprintf(stderr, "guard pages of the %s opened\n",
			    sealed_name[n]);
		CHECK(lo != 0 && hi != 0);
		/* ... and what they guard, first page and last */
		lo = rw_page_opens(a[i] + pg, sealed_name[n]);
		hi = rw_page_opens(a[i] + a[i + 1] - 2 * pg, sealed_name[n]);
		CHECK(lo == 0 && hi == 0);
	}
}

/*
 * OBM FIX (#52): the process-wide generator, which every pool's is seeded
 * from, was in an ordinary mapping: a program's own next one could be right
 * below it, and an overflow there reached its counters and its key.
 */
static void
t_static_generator_guarded(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	uintptr_t a[9];

	free(malloc(1));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	CHECK(a[7] % pg == 0 && a[8] >= 3 * pg && a[8] % pg == 0);
	CHECK(faults((volatile char *)a[7]));
	CHECK(faults((volatile char *)(a[7] + pg - 1)));
	CHECK(!faults((volatile char *)(a[7] + pg)));
	CHECK(faults((volatile char *)(a[7] + a[8] - pg)));
	/* also where they are not sealed, which closes them by itself */
	obm_test_random_area(a);
	CHECK(a[0] != 0 && a[1] >= 3 * pg);
	CHECK(faults((volatile char *)a[0]));
	CHECK(!faults((volatile char *)(a[0] + pg)));
	CHECK(faults((volatile char *)(a[0] + a[1] - pg)));
}

/*
 * OBM FIX (#51): the generators' code left their key on the stack, below the
 * frame of whoever called malloc(): from it follow all their later output, and
 * their key was then in fork children and core dumps after all.  Look for it
 * there after the calls in which the key changed.
 */
enum { DEAD_WORDS = 8192 };
static uint32_t dead_stack[DEAD_WORDS];

static __attribute__((__noinline__)) void
clear_dead_stack(void)
{
	volatile uint32_t w[DEAD_WORDS + 1024];
	int i;

	for (i = 0; i < DEAD_WORDS + 1024; i++)
		w[i] = 0;
	(void)w[0];
}

static __attribute__((__noinline__)) void *
malloc_and_look(size_t sz)
{
	volatile uint32_t *sp;
	void *p;
	int i;

	p = malloc(sz);
	sp = (volatile uint32_t *)((uintptr_t)__builtin_frame_address(0) &
	    ~(uintptr_t)15) - DEAD_WORDS;
	for (i = 0; i < DEAD_WORDS; i++)
		dead_stack[i] = sp[i];
	return p;
}

static void
t_static_no_key_on_stack(void)
{
	static uint32_t key[2][10];
	static void *keep[256];
	int i, j, k, w, now = 0, rekeys = 0, found = 0;

	for (i = 0; rekeys < 5; i++) {
		CHECK(i < 200000);
		clear_dead_stack();
		free(keep[i % 256]);
		CHECK((keep[i % 256] = malloc_and_look(24)) != NULL);
		now = !now;
		obm_test_pool_key(key[now]);
		if (memcmp(key[0], key[1], sizeof(key[0])) == 0)
			continue;
		rekeys++;
		for (k = 0; k < 2; k++)
			for (w = 0; w < 10; w++)
				for (j = 0; j < DEAD_WORDS; j++)
					if (key[k][w] != 0 &&
					    dead_stack[j] == key[k][w]) {
						found++;
						break;
					}
	}
	if (found != 0)
		fprintf(stderr, "%d words of the random generator's keys left "
		    "on the stack by %d changes of key\n", found, rekeys);
	CHECK(found == 0);
}

/*
 * OBM FIX (#55): where addresses have 39 bits, a limit on the data segment
 * that is larger than that left nothing to place mappings at random in, and
 * option M was off without a word.
 */
static void
t_static_data_limit(void)
{
	const uintptr_t g = (uintptr_t)1 << 30;
	uintptr_t r[2] = { 4 * g, 256 * g - g / 16 };

	obm_test_data_cut(r, 5 << 20, 300 * g);		/* not PIE */
	if (r[1] <= r[0] || r[1] - r[0] < 32 * g)
		fprintf(stderr, "%ld GiB of 252 are left\n",
		    r[1] > r[0] ? (long)((r[1] - r[0]) / g) : 0L);
	CHECK(r[1] > r[0] && r[1] - r[0] >= 32 * g);
	r[0] = 4 * g;
	r[1] = 256 * g - g / 16;
	obm_test_data_cut(r, 170 * g, 1000 * g);	/* PIE */
	CHECK(r[1] > r[0] && r[1] - r[0] >= 32 * g);
	/* where there is room for all of it, none of it is used */
	r[0] = 4 * g;
	r[1] = 131072 * g;
	obm_test_data_cut(r, 8 * g, 1000 * g);
	CHECK(r[0] >= 1008 * g && r[1] == 131072 * g);
	CHECK(r[0] <= 1009 * g);	/* and no more than that is taken */
	r[0] = 4 * g;
	r[1] = 131072 * g;
	obm_test_data_cut(r, 1 * g, 2 * g);		/* below the range */
	CHECK(r[0] == 4 * g && r[1] == 131072 * g);
}

/*
 * OBM FIX (#52): the counts of random bytes left say where to read them and
 * what to clear, and were not checked.
 */
static void *volatile spoil_sink;

static void
t_static_random_spoiled(void)
{
	int i;

	free(malloc(1));
	obm_test_spoil_random(0);
	for (i = 0; i < 100; i++)
		spoil_sink = malloc(16);
}

static void
t_static_generator_spoiled(void)
{
	int i;

	free(malloc(1));
	obm_test_spoil_random(1);
	for (i = 0; i < 100; i++)
		spoil_sink = malloc(16);
}

/*
 * OBM FIX (#60): a stack that began in the last 64 MiB below the top of the
 * range was taken to be outside, and its growth space was not kept free.
 */
static void
t_static_stack_cut(void)
{
	const uintptr_t m = (uintptr_t)1 << 20, g = m << 10, top = 131072 * g;
	const uintptr_t grow = 8 * g;
	uintptr_t at[5], r[2];
	int i, bad = 0;

	at[0] = top - 2 * m;		/* above the range, which ends here */
	at[1] = top - 64 * m;
	at[2] = top - 70 * m;		/* in it, near its end */
	at[3] = 60000 * g;		/* in it */
	at[4] = 100 * g;		/* in it, near its start */
	for (i = 0; i < 5; i++) {
		r[0] = 4 * g;
		r[1] = top - 64 * m;
		obm_test_stack_cut(r, at[i], grow);
		if (r[1] <= r[0] || !(r[1] <= at[i] - grow || r[0] > at[i])) {
			fprintf(stderr, "stack at %#lx: the range is "
			    "%#lx..%#lx\n", (unsigned long)at[i],
			    (unsigned long)r[0], (unsigned long)r[1]);
			bad++;
		}
		CHECK(r[1] <= r[0] || r[1] - r[0] > 50000 * g);
	}
	CHECK(bad == 0);
	/* a stack below the range costs nothing, nor one far above it */
	r[0] = 200 * g;
	r[1] = 1000 * g;
	obm_test_stack_cut(r, 150 * g, grow);
	obm_test_stack_cut(r, 2000 * g, grow);
	CHECK(r[0] == 200 * g && r[1] == 1000 * g);
	/*
	 * Where addresses have 38 or 39 bits (riscv64, aarch64), a high limit
	 * on the stack's size must not take all of the range, nor nearly all
	 * of it, nor together with one on the data segment.
	 */
	for (i = 38; i <= 39; i++) {
		uintptr_t end = ((uintptr_t)1 << i) - g, lim;

		for (lim = 8 * g; lim <= 1024 * g; lim += g / 2) {
			r[0] = 4 * g;
			r[1] = end;
			obm_test_stack_cut(r, end + 700 * m, lim);
			if (r[1] > r[0] && r[1] - r[0] >= (end - 4 * g) / 2 - g)
				obm_test_data_cut(r, 5 << 20, 1000 * g);
			if (r[1] > r[0] && r[1] - r[0] >= (end - 4 * g) / 4 - g)
				continue;
			fprintf(stderr, "%d bits, a stack of up to %lu MiB: "
			    "the range is %#lx..%#lx\n", i,
			    (unsigned long)(lim / m), (unsigned long)r[0],
			    (unsigned long)r[1]);
			CHECK(0);
		}
	}
}

/*
 * A page for small blocks at hand (in the cache), but no memory for the
 * records of its blocks: malloc() fails, and the page goes back.  (Not with
 * S, which has no cache, nor with G, where a block of a page takes two.)
 */
static void
t_static_chunk_info_nomem(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *p[40], *q;
	int i;

	free(malloc(1));
	/* a pool that has made no small block yet */
	obm_test_set_thread_pool(obm_test_thread_pool() == 3 ? 4 : 3);
	for (i = 0; i < 40; i++)
		CHECK((p[i] = malloc(pg)) != NULL);
	for (i = 0; i < 40; i++)
		free(p[i]);
	CHECK(obm_test_cached_page(0) != NULL);
	obm_test_nomem(0, 0);
	for (i = 0; i < 100; i++) {
		errno = 0;
		q = malloc(16 + 16 * (i % 8));
		CHECK(q == NULL && errno == ENOMEM);
	}
	obm_test_nomem(-1, 0);
	CHECK(obm_test_cached_page(0) != NULL);
	CHECK((q = malloc(16)) != NULL);
	memset(q, 1, 16);
	free(q);
}

/*
 * OBM FIX (#58): with no memory for a larger table of pages and large blocks,
 * malloc() failed when half of the old one was in use, and each failed call
 * for a small block lost the record of its page: a program that tried again
 * and again used up all the memory that was left.
 */
static void
t_static_table_nomem(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), t[2];
	long i, n, before, fails = 0;

	free(malloc(1));
	obm_test_nomem(-1, 8);
	for (i = 0; malloc(pg) != NULL; i++)
		CHECK(i < 1000000);
	CHECK(errno == ENOMEM);
	obm_test_table(t);
	if (t[1] * 4 > t[0])
		fprintf(stderr, "%zu of %zu slots were still free\n", t[1],
		    t[0]);
	CHECK(t[1] * 4 <= t[0]);
	/* each of the four lists of pages is full only after some more tries */
	for (i = n = 0; n < 1000; i++) {
		n = malloc(1) != NULL ? 0 : n + 1;
		CHECK(i < 10000000);
	}
	before = obm_test_mmaps();
	for (i = 0; i < 50000; i++)
		fails += malloc(1) == NULL;
	CHECK(fails == 50000);
	if (obm_test_mmaps() - before > 1)
		fprintf(stderr, "50000 failed calls made %ld mappings\n",
		    obm_test_mmaps() - before);
	CHECK(obm_test_mmaps() - before <= 1);
	/* and it recovers */
	obm_test_nomem(-1, 0);
	for (i = 0; i < 100000; i++)
		CHECK(malloc(1) != NULL);
}

/*
 * OBM FIX (#59): a fork child sets up afresh each pool that was busy at the
 * fork.  With no memory for the lists of cached pages it aborted, inside
 * fork(), even if all it was to do was to start another program.
 */
static void
t_static_fork_reset_nomem(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *p[200];
	int i, j, status;
	pid_t pid;

	free(malloc(1));
	obm_test_mark_busy(1);
	obm_test_nomem(0, 0);
	pid = fork();
	obm_test_nomem(-1, 0);
	obm_test_mark_busy(0);
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(20);
		for (j = 0; j < 3; j++) {
			for (i = 0; i < 200; i++) {
				p[i] = malloc(i % 3 == 0 ? 100 :
				    (size_t)i * pg);
				if (p[i] == NULL)
					_exit(1);
				memset(p[i], 1, 100);
			}
			for (i = 0; i < 200; i++)
				free(p[i]);
		}
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFSIGNALED(status))
		fprintf(stderr, "the child died of signal %d\n",
		    WTERMSIG(status));
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

#ifdef HAVE_NOT_DUMPED
/*
 * OBM FIX (#56): the options page holds the canaries' key, and the address of
 * the random state.
 */
static void
t_static_secrets_nodump(void)
{
	uintptr_t a[9];
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);

	free(malloc(1));
	obm_test_sealed_areas(a);
	CHECK(not_dumped((void *)(a[4] + pg), a[5] - 2 * pg));
	CHECK(a[7] == 0 || not_dumped((void *)(a[7] + pg), pg));
	CHECK(not_dumped((void *)a[0], a[1]));
}

#if defined(MADV_DONTDUMP) && defined(MADV_DODUMP)
/*
 * Solaris' fork children do not inherit MADV_DONTDUMP: the keys and all memory
 * from malloc_conceal() were in their core files.  Linux' children do, so a
 * hook takes the marks away when the library starts to put the child in order.
 */
static struct {
	char *p;
	size_t len;
} unmarked[13];
static int unmark_errors, unmarks;

static void
unmark_in_child(void)
{
	int i;

	unmarks++;
	for (i = 0; i < 13; i++)
		/* no allocation here: it would put the child in order */
		if (unmarked[i].len != 0 && madvise(unmarked[i].p,
		    unmarked[i].len, MADV_DODUMP) != 0)
			unmark_errors++;
}

static void
t_static_fork_nodump(void)
{
	static const size_t sizes[4] = { 40, 2000, 100000, 3 << 20 };
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = 0;
	uintptr_t a[9];
	pid_t pid;
	int i, status;

	free(malloc(1));
	obm_test_sealed_areas(a);
	for (i = 0; i < 4; i++) {
		char *p = malloc_conceal(sizes[i]);
		char *lo = (char *)((uintptr_t)p & ~(pg - 1));

		CHECK(p != NULL);
		unmarked[n].p = lo;
		unmarked[n++].len = ((size_t)(p - lo) + sizes[i] + pg - 1) &
		    ~(pg - 1);
		if (i > 0)
			continue;
		/* where the blocks are, and what is known of small ones */
		unmarked[n].p = obm_test_record(10, NULL);
		unmarked[n++].len = pg;
		unmarked[n].p = (char *)((uintptr_t)obm_test_record(11, p) &
		    ~(pg - 1));
		CHECK(unmarked[n].p != NULL);
		unmarked[n++].len = pg;
	}
	unmarked[n].p = obm_test_record(15, NULL);	/* for new records */
	CHECK(unmarked[n].p != NULL);
	unmarked[n++].len = pg;
	unmarked[n].p = (char *)a[0];
	unmarked[n++].len = a[1];
	unmarked[n].p = (char *)(a[4] + pg);
	unmarked[n++].len = a[5] - 2 * pg;
	if (a[7] != 0) {
		unmarked[n].p = (char *)(a[7] + pg);
		unmarked[n++].len = pg;
	}
	obm_test_on_pthread_call("pthread_mutex_init(&obm_mutexes[i].s.m)",
	    unmark_in_child, 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		CHECK(unmarks == 1 && unmark_errors == 0);
		for (i = 0; i < (int)n; i++) {
			if (!not_dumped(unmarked[i].p, unmarked[i].len))
				fprintf(stderr, "area %d would be in a core "
				    "file\n", i);
			CHECK(not_dumped(unmarked[i].p, unmarked[i].len));
		}
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#define HAVE_FORK_NODUMP

#ifdef HAVE_RAW_FORK
/*
 * A child that ran no fork handlers, such as one made in a signal handler on
 * Solaris, marks the keys and the random state when it first draws.
 */
static void
t_static_raw_fork_nodump(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	uintptr_t a[9];
	pid_t pid;
	int i, status;

	free(malloc(1));
	obm_test_sealed_areas(a);
	unmarked[0].p = (char *)a[0];
	unmarked[0].len = a[1];
	unmarked[1].p = (char *)(a[4] + pg);
	unmarked[1].len = a[5] - 2 * pg;
	if (a[7] != 0) {
		unmarked[2].p = (char *)(a[7] + pg);
		unmarked[2].len = pg;
	}
	pid = raw_fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		unmark_in_child();
		CHECK(unmark_errors == 0);
		free(malloc(1));
		for (i = 0; i < 3; i++) {
			if (unmarked[i].len == 0)
				continue;
			if (!not_dumped(unmarked[i].p, unmarked[i].len))
				fprintf(stderr, "area %d would be in a core "
				    "file\n", i);
			CHECK(not_dumped(unmarked[i].p, unmarked[i].len));
		}
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#define HAVE_RAW_FORK_NODUMP
#endif
#endif
#elif defined(HAVE_CORE_FILE)
/*
 * The child writes these areas into a file straight from where they are;
 * nothing of them may be in its core file.
 */
enum { SECRET_AREAS = 6 };
static struct secret_area {
	const char *what;
	uintptr_t at;
	size_t len;
	int min;		/* look at 32 bytes if so many count */
} secret_areas[SECRET_AREAS];
static int secrets_fd = -1;

static void
fill_secrets(void)
{
	unsigned char *p = malloc(100);
	int i;

	if (p == NULL)
		_exit(1);
	core_mark(p, 0);		/* ordinary memory is dumped */
	/* new records of small blocks: 16 bytes, a size not used before */
	if (secret_areas[5].len != 0 && ((p = malloc_conceal(16)) == NULL ||
	    ((uintptr_t)obm_test_record(11, p) & ~(secret_areas[5].len - 1)) !=
	    secret_areas[5].at))
		_exit(1);
	for (i = 0; i < SECRET_AREAS; i++)
		if (secret_areas[i].len != 0 && write(secrets_fd,
		    (void *)secret_areas[i].at, secret_areas[i].len) !=
		    (ssize_t)secret_areas[i].len)
			_exit(1);
}

/*
 * 32 bytes of what fill_secrets() wrote; how many are neither 0 nor 0xff.
 * Those two do not count, or the test may look for the map of free chunks,
 * often 26 bytes 0xff and 6 zeros: Solaris' libc has the same in its code.
 */
static int
secret_part(unsigned char *part, off_t at)
{
	int j, k = 0;

	CHECK(pread(secrets_fd, part, 32, at) == 32);
	for (j = 0; j < 32; j++)
		k += part[j] != 0 && part[j] != 0xff;
	return k;
}

static void
look_secrets(const unsigned char *core, size_t len)
{
	unsigned char part[32];
	size_t at, j;
	off_t off = 0;
	int i, k, parts, found, most, min;

	CHECK(core_has_mark(core, len, 0));
	for (i = 0; i < SECRET_AREAS; i++) {
		parts = found = most = 0;
		for (at = 0; at + 32 <= secret_areas[i].len; at += 32)
			if ((k = secret_part(part, off + (off_t)at)) > most)
				most = k;
		/*
		 * A few parts of each that are not mostly zeros.  Now and then
		 * none has as many other bytes as usual, since a byte of a key
		 * or an address may be 0, too: then those that have the most.
		 */
		CHECK(secret_areas[i].len == 0 || most >= 8);
		min = most < secret_areas[i].min ? most : secret_areas[i].min;
		for (at = 0; at + 32 <= secret_areas[i].len && parts < 4;
		    at += 32) {
			if (secret_part(part, off + (off_t)at) < min)
				continue;
			parts++;
			for (j = 0; j + 32 <= len; j++)
				if (core[j] == part[0] &&
				    memcmp(core + j, part, 32) == 0)
					break;
			if (j + 32 <= len) {
				found++;
				fprintf(stderr, "bytes %zu to %zu of %s are "
				    "in the core file\n", at, at + 31,
				    secret_areas[i].what);
			}
		}
		CHECK(found == 0);
		CHECK(secret_areas[i].len == 0 || parts > 0);
		off += (off_t)secret_areas[i].len;
	}
}

/* the options page, and both random states */
static void
secret_keys_areas(FILE *f)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	uintptr_t a[9];

	free(malloc(1));
	obm_test_sealed_areas(a);
	secrets_fd = fileno(f);
	secret_areas[0].what = "the options page";
	secret_areas[0].at = a[0];
	secret_areas[0].len = a[1];
	secret_areas[0].min = secret_areas[1].min = secret_areas[2].min = 24;
	secret_areas[1].what = "the pools' random state";
	secret_areas[1].at = a[4] + pg;
	secret_areas[1].len = a[5] - 2 * pg;
	secret_areas[2].what = "the process-wide random state";
	secret_areas[2].at = a[7] + pg;
	secret_areas[2].len = a[7] == 0 ? 0 : pg;
}

static void
t_static_secrets_nodump(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	FILE *f = tmpfile();
	void *p = NULL;
	int i;

	CHECK(f != NULL);
	secret_keys_areas(f);
	/* addresses and sizes, which have more zeros in them */
	for (i = 0; i < 40; i++)
		CHECK((p = malloc_conceal(i < 20 ? 100 * pg + i : 40)) != NULL);
	secret_areas[3].what = "the table of malloc_conceal()'s blocks";
	secret_areas[3].at = (uintptr_t)obm_test_record(10, NULL);
	secret_areas[3].len = pg;
	secret_areas[3].min = 12;
	secret_areas[4].what = "the records of malloc_conceal()'s small blocks";
	secret_areas[4].at = (uintptr_t)obm_test_record(11, p) & ~(pg - 1);
	secret_areas[4].len = pg;
	secret_areas[4].min = 12;
	secret_areas[5].what = "new records of malloc_conceal()'s blocks";
	secret_areas[5].at = (uintptr_t)obm_test_record(15, NULL);
	secret_areas[5].len = pg;
	secret_areas[5].min = 12;
	search_core_files(fill_secrets, look_secrets);
	fclose(f);
}

#ifdef HAVE_RAW_FORK
/*
 * A child that ran no fork handlers, such as one made in a signal handler on
 * Solaris, marks the keys and the random state when it first draws.  Not what
 * malloc_conceal() gave out (see SECURITY.md).
 */
static void
t_static_raw_fork_nodump(void)
{
	FILE *f = tmpfile();

	CHECK(f != NULL);
	secret_keys_areas(f);
	core_fork = raw_fork;
	search_core_files(fill_secrets, look_secrets);
	fclose(f);
}
#define HAVE_RAW_FORK_NODUMP
#endif
#endif

/*
 * OBM FIX (#53): a set-ID program ignores OBSDMALLOC_OPTIONS, but passed it
 * on: a program that it starts, once it has taken on its new IDs for good,
 * obeyed the options of whoever started the first.  Twice in the
 * environment, since a shell passes on the last one.  "1" makes test builds
 * act as in a set-ID program.
 */
static void
t_static_setid_env(void)
{
	char out[512];
	int st;

	CHECK(setenv("OBM_TEST_PRINT_ENV", "1", 1) == 0);
	st = run_self("OBSDMALLOC_OPTIONS", "cfgujm", RUN_OUT, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	CHECK(strcmp(out, "OBSDMALLOC_OPTIONS=cfgujm\n"
	    "OBSDMALLOC_OPTIONS=second\n") == 0);
	CHECK(setenv("OBM_TEST_SETID", "1", 1) == 0);
	st = run_self("OBSDMALLOC_OPTIONS", "cfgujm", RUN_OUT, out, sizeof(out));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	if (strstr(out, "cfgujm") != NULL || strstr(out, "second") != NULL)
		fprintf(stderr, "passed on: %s", out);
	CHECK(strcmp(out, "OBSDMALLOC_OPTIONS=\nOBSDMALLOC_OPTIONS=\n") == 0);
}

/*
 * A program's first call to the library may be one that fails: in a
 * constructor that runs before the library's, as here in the static suite,
 * or anywhere in a static program on DragonFly (OBM FIX #18).  Before the
 * other constructors here, which allocate.  Nothing else may be called that
 * opens a file: there that crashes so early, whatever the malloc.
 */
static volatile size_t first_call_size = SIZE_MAX - 10;

__attribute__((constructor(101)))
static void
first_call(void)
{
	const char *f = getenv("OBM_TEST_FIRST_CALL");
	long o[10];
	void *p = NULL;

	if (f == NULL)
		return;
	if (obm_test_options == NULL || obm_test_options(o))
		_exit(99);		/* set up already: nothing to see */
	ext_resolve();			/* runs later; does not allocate here */
	alarm(10);
	if (strcmp(f, "pvalloc") == 0)
		p = pvalloc(first_call_size);
	else if (strcmp(f, "reallocarray") == 0)
		p = reallocarray(NULL, first_call_size, 3);
	else if (strcmp(f, "calloc") == 0)
		p = calloc(first_call_size, 3);
	else if (strcmp(f, "memalign") == 0)
		p = memalign(64, first_call_size);
	_exit(p == NULL && errno == ENOMEM ? 0 : 98);
}

/* OBM FIX (#77): the first two ignored the option X then. */
static void
t_static_xmalloc_first_call(void)
{
	static const char *const ways[] = {
		"pvalloc", "reallocarray", "calloc", "memalign"
	};
	char out[512];
	size_t i;
	int st, failures = 0;

	for (i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
		CHECK(setenv("OBM_TEST_FIRST_CALL", ways[i], 1) == 0);
		st = run_self("OBSDMALLOC_OPTIONS", "x", RUN_ERR, out,
		    sizeof(out));
		if (WIFEXITED(st) && WEXITSTATUS(st) == 99)
			skip("the library is set up before this program's first "
			    "constructor here");
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
		st = run_self("OBSDMALLOC_OPTIONS", "X", RUN_ERR, out,
		    sizeof(out));
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGABRT ||
		    strstr(out, "out of memory") == NULL) {
			fprintf(stderr, "%s: status %#x, \"%s\"\n", ways[i],
			    (unsigned)st, out);
			failures++;
		}
	}
	CHECK(failures == 0);
}

/*
 * An empty value is left alone: a program that sets it itself, to be on the
 * safe side, may do so with a string that cannot be written.  In a page of its
 * own: clang puts the program's strings into .data.rel.ro on powerpc64, which
 * FreeBSD makes read-only only when the constructors have run.
 */
__attribute__((constructor(101)))
static void
empty_value_read_only(void)
{
	static const char empty[] = "OBSDMALLOC_OPTIONS=";
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	extern char **environ;
	char **e, *p;

	if (getenv("OBM_TEST_EMPTY_ENV") == NULL)
		return;
	p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1,
	    0);
	if (p == MAP_FAILED)
		_exit(125);
	memcpy(p, empty, sizeof(empty));
	if (mprotect(p, pg, PROT_READ) != 0)
		_exit(125);
	for (e = environ; *e != NULL; e++)
		if (strncmp(*e, empty, sizeof(empty) - 1) == 0)
			*e = p;
}

static void
t_static_setid_env_empty(void)
{
	char out[512];
	int st;

	CHECK(setenv("OBM_TEST_SETID", "1", 1) == 0);
	CHECK(setenv("OBM_TEST_EMPTY_ENV", "1", 1) == 0);
	st = run_self("OBSDMALLOC_OPTIONS", "x", RUN_OUT, out, sizeof(out));
	if (WIFSIGNALED(st))
		fprintf(stderr, "killed by signal %d\n", WTERMSIG(st));
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/*
 * OBM FIX (#57): getauxval() returns 0 for an entry that the kernel did not
 * give, too: AT_SECURE missing was taken for "not a set-ID program".
 */
static void
t_static_setid_errno(void)
{
	int plain;

	errno = 0;
	plain = obm_test_issetugid();
	CHECK(errno == 0);
	/* the program's own errno neither changes the answer nor is changed */
	errno = ENOENT;
	CHECK(obm_test_issetugid() == plain);
	CHECK(errno == ENOENT);
}

#if !OBM_HAVE_ISSETUGID && OBM_HAVE_GETAUXVAL
static void
t_static_no_at_secure(void)
{
	char def[256], out[1024];

	CHECK(unsetenv("OBSDMALLOC_OPTIONS") == 0);
	(void)run_self(NULL, NULL, RUN_OUT, def, sizeof(def));
	CHECK(setenv("OBSDMALLOC_OPTIONS", "CFGU", 1) == 0);
	(void)run_self(NULL, NULL, RUN_OUT, out, sizeof(out));
	CHECK(strcmp(def, out) != 0);		/* it is obeyed */
	(void)run_self("OBM_TEST_SETID", "missing", RUN_OUT, out, sizeof(out));
	CHECK(strcmp(def, out) == 0);
	(void)run_self("OBM_TEST_SETID", "missing", RUN_ERR, out, sizeof(out));
	CHECK(strstr(out, "OBSDMALLOC_OPTIONS ignored") != NULL);
}
#endif

static void
t_static_sealed(void)
{
	long opts[10];
	int i, n;
	void *p;

	free(malloc(1));
	if (!kernel_can_seal())
		skip("obsdmalloc cannot seal memory here: no mseal, no "
		    "PROT_MAX, or a sandbox refuses it");
	check_sealed();
	/* the arrays of cached pages, of every pool but malloc_conceal()'s */
	CHECK(obm_test_options(opts));
	n = obm_test_pool_layout(-1, NULL);
	CHECK(n > 1);
	for (i = 1; i < n; i++) {
		p = obm_test_cache_arrays(i);
		CHECK((p != NULL) == (opts[7] != 0));	/* < and S: no cache */
		CHECK(p == NULL || !rw_page_opens((uintptr_t)p,
		    "arrays of cached pages"));
	}
}

/*
 * OpenBSD's ld.so and kernel also make the program's and the libraries' own
 * segments immutable, libc's malloc among them: code, constants, the
 * relocated pointers (RELRO), data.  The shared library seals its own
 * (OBM FIX #33): none may be made writable or executable that is not
 * already.  Asked of the segments the loader reports for the object that
 * holds malloc().
 */
#if !defined(OBM_EXT_LINKED) && (defined(SYS_mseal) || defined(PROT_MAX))
#define HAVE_LIB_SEGMENTS
static int
segment_opens(uintptr_t lo, uintptr_t hi, int has, const char *what)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	int n = 0;

	/* every page: the options page is sealed apart from the data */
	for (lo &= ~((uintptr_t)pg - 1); lo < hi; lo += pg)
		n += page_opens(lo, has);
	if (n != 0)
		fprintf(stderr, "the library's %s can be opened up again "
		    "(%d pages)\n", what, n);
	return n != 0;
}

/* arg: malloc's address in; out, bit 0: code checked, bit 1: data checked */
static int
check_segments(struct dl_phdr_info *info, size_t size, void *arg)
{
	uintptr_t *a = arg, base = info->dlpi_addr, lo, hi;
	int i, mine = 0, bad = 0;

	(void)size;
	for (i = 0; i < info->dlpi_phnum; i++) {
		lo = base + info->dlpi_phdr[i].p_vaddr;
		hi = lo + info->dlpi_phdr[i].p_memsz;
		if (info->dlpi_phdr[i].p_type == PT_LOAD && a[0] >= lo &&
		    a[0] < hi)
			mine = 1;
	}
	if (!mine)
		return 0;
	for (i = 0; i < info->dlpi_phnum; i++) {
		int f = info->dlpi_phdr[i].p_flags;

		lo = base + info->dlpi_phdr[i].p_vaddr;
		hi = lo + info->dlpi_phdr[i].p_memsz;
		if (hi == lo)
			continue;
		if (info->dlpi_phdr[i].p_type == PT_GNU_RELRO)
			/* its last page may be shared with the data */
			bad |= segment_opens(lo, lo + 1, PROT_READ,
			    "relocated pointers");
		else if (info->dlpi_phdr[i].p_type != PT_LOAD)
			continue;
		else if (f & PF_W) {
			bad |= segment_opens(lo, hi, PROT_READ | PROT_WRITE,
			    "data");
			a[1] |= 2;
		} else if (f & PF_X) {
			bad |= segment_opens(lo, hi, PROT_READ | PROT_EXEC,
			    "code");
			a[1] |= 1;
		} else
			bad |= segment_opens(lo, hi, PROT_READ, "constants");
	}
	CHECK(!bad);
	return 1;
}
#endif

/*
 * Is the program's own data sealed?  The library must leave it alone, like
 * every other library: a program may change its own memory, and unload a
 * library.  (Where new memory cannot be changed like that either, there is
 * no telling: then 0.)
 */
static int
own_data_sealed(void)
{
	static char data[2 * 65536];		/* holds a whole page */
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *q = mmap(NULL, pg, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	int sealed;

	sealed = q != MAP_FAILED &&
	    page_opens((uintptr_t)q, PROT_READ | PROT_WRITE) &&
	    !page_opens((uintptr_t)data + pg - 1, PROT_READ | PROT_WRITE);
	if (q != MAP_FAILED)
		munmap(q, pg);
	return sealed;
}

static void
t_library_sealed(void)
{
#ifdef OBM_EXT_LINKED
	skip("linked into the program, whose segments are its own business");
#else
	if (!kernel_can_seal())
		skip("obsdmalloc cannot seal memory here: no mseal, no "
		    "PROT_MAX, or a sandbox refuses it");
#ifdef HAVE_LIB_SEGMENTS
	{
		uintptr_t a[2] = { (uintptr_t)dlsym(RTLD_DEFAULT, "malloc"),
		    0 };

		CHECK(a[0] != 0);
		CHECK(dl_iterate_phdr(check_segments, a) == 1);
		/* constants and RELRO only where the linker made them */
		CHECK(a[1] == 3);
		free(malloc(100));	/* and it still works */
	}
	if (own_data_sealed()) {
		char out[64];

		/* by the system itself?  Ask without the library. */
		CHECK(unsetenv("LD_PRELOAD") == 0);
		run_self("OBM_TEST_PRINT_OWN", "1", RUN_OUT, out, sizeof(out));
		if (strncmp(out, "sealed", 6) != 0)
			fprintf(stderr, "the library sealed the program's own "
			    "data\n");
		CHECK(strncmp(out, "sealed", 6) == 0);
	}
#endif
#endif
}

/*
 * The fork child sets aside pools that were busy at the fork (OBM FIX
 * #4).  It used to write fresh ones into the table on the options page,
 * which therefore had to stay unsealed.  Now each busy pool's number is
 * pointed at a spare slot set up at the start: the page stays sealed,
 * and the child allocates as before.
 */
static void
t_static_fork_sealed(void)
{
	char *p = malloc(100);
	int status;
	pid_t pid;

	obm_test_mark_busy(1);
	pid = fork();
	obm_test_mark_busy(0);
	CHECK(pid >= 0);
	if (pid == 0) {
		char *q = malloc(100);

		CHECK(q != NULL && q != p);
		memset(q, 2, 100);
		free(q);
		free(p);			/* the lost pool's: leaked */
		if (kernel_can_seal())
			check_sealed();
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	free(p);
}

/*
 * A chain of forks, each with this thread's pool busy, deeper than there
 * are spare slots (32 pools in all): when the spares run out, a busy
 * pool's number goes to another live pool, never to a lost one, and
 * allocation goes on.
 */
static void
t_static_fork_chain(void)
{
	int depth, status;
	pid_t pid;

	for (depth = 0; depth < 40; depth++) {
		char *q;

		obm_test_mark_busy(1);
		pid = fork();
		obm_test_mark_busy(0);
		CHECK(pid >= 0);
		if (pid != 0) {
			CHECK(waitpid(pid, &status, 0) == pid);
			if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0))
				fprintf(stderr, "fork chain failed at depth "
				    "%d\n", depth + 1);
			_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
		}
		q = malloc(1000);
		CHECK(q != NULL);
		memset(q, 3, 1000);
		free(q);
	}
	/* the deepest child: allocate in every way once more */
	free(calloc(10, 10));
	free(malloc(100000));
	free(ext_malloc_conceal(50));
	_exit(failures != 0);
}

/*
 * An options file that is there but cannot be read warns (conf_test),
 * but a missing one is the normal case and says nothing, also when a
 * directory on its path is a file (ENOTDIR): every program would print
 * the warning.  The test builds read /dev/null/obsdmalloc.conf, which is
 * just that, so this program, started again, must write nothing on
 * stderr while the library sets itself up.
 */
static void
t_conf_notdir_silent(void)
{
	char out[512];
	size_t n;
	int st;

	st = run_self(NULL, NULL, RUN_ERR, out, sizeof(out));
	n = strlen(out);
	/* 2 when preloaded (no options hook), but it must have run */
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) <= 2);
	if (n != 0)
		fprintf(stderr, "unexpected output at startup: %s", out);
	CHECK(n == 0);
}

/*
 * Sealing refused by a sandbox: container runtimes and systemd filter
 * system calls with seccomp, and one missing from an older filter list
 * fails with EPERM (or EACCES), not ENOSYS.  The library must then run
 * unsealed, as on a kernel without mseal, not abort every program at
 * startup.  Any other failure (EINVAL: a bug) still aborts.  The static
 * suite's hooks build reads OBM_TEST_SEAL_ERRNO and makes every sealing
 * call fail with that errno; each case starts this program again.  The
 * errno goes by its macro's value, never a number written here: GNU/Hurd's
 * EPERM is 0x40000001, and "1" made the library abort there.
 */
static int
run_with_seal_errno(int e, char *out, size_t outsz)
{
	char val[32];

	snprintf(val, sizeof(val), "%d", e);
	return run_self("OBM_TEST_SEAL_ERRNO", val, RUN_BOTH, out, outsz);
}

static void
t_static_seal_refused(void)
{
	char out[512];
	int st;

	st = run_with_seal_errno(EPERM, out, sizeof(out));
	if (st != 0)
		fprintf(stderr, "EPERM: status %d, output %s\n", st, out);
	CHECK(st == 0);
	st = run_with_seal_errno(EACCES, out, sizeof(out));
	CHECK(st == 0);
	st = run_with_seal_errno(EINVAL, out, sizeof(out));
	CHECK(st != 0 && strstr(out, "seal") != NULL);
}

/*
 * A fork child never seals: a sandbox is often set up after the program
 * started (Chromium's renderers, systemd services), and one that kills a
 * process on an unknown system call (SIGSYS) would kill the child that
 * resets a busy pool and seals its new caches.  Here every sealing call
 * would fail with EINVAL (and abort) from the fork on; the child must
 * reset its busy pool and allocate without one.
 */
static void
t_static_fork_no_seal(void)
{
	char e[16];
	int status;
	pid_t pid;

	free(malloc(100));
	snprintf(e, sizeof(e), "%d", EINVAL);
	setenv("OBM_TEST_SEAL_ERRNO", e, 1);
	obm_test_mark_busy(1);
	pid = fork();
	obm_test_mark_busy(0);
	CHECK(pid >= 0);
	if (pid == 0) {
		free(malloc(100));
		_exit(0);
	}
	unsetenv("OBM_TEST_SEAL_ERRNO");
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * Which threads share a pool.  OpenBSD takes the kernel's thread id modulo
 * the number of pools, and its kernel picks thread ids at random, so an
 * attacker who can make a program start threads cannot tell which of them
 * will allocate next to each other.  With sequential numbers, as until
 * 2026-12-28 (OBM FIX #32), the first and the eighth always shared a pool.
 * Even so, threads must be spread over the pools evenly: each round of as
 * many threads as there are pools for them uses every pool once.
 */
#define POOL_ROUNDS	8
#define MAX_POOLS	32

static void *
note_pool(void *arg)
{
	free(malloc(1));
	*(int *)arg = obm_test_thread_pool();
	return NULL;
}

/* the pools of n new threads, started one after the other */
static void
note_pools(int *out, int n)
{
	pthread_t t;
	int i;

	for (i = 0; i < n; i++) {
		CHECK(pthread_create(&t, NULL, note_pool, &out[i]) == 0);
		CHECK(pthread_join(t, NULL) == 0);
	}
}

static void
t_static_thread_pools(void)
{
	int a[POOL_ROUNDS * MAX_POOLS], i, j, n, k, periodic = 1;

	note_pool(&a[0]);			/* this thread is the first */
	n = obm_test_pool_layout(-1, NULL) - 1;	/* pool 0: malloc_conceal */
	CHECK(n > 1 && n < MAX_POOLS);
	note_pools(a + 1, POOL_ROUNDS * n - 1);
	for (i = 0; i < POOL_ROUNDS * n; i += n)
		for (j = i; j < i + n; j++) {
			CHECK(a[j] >= 1 && a[j] <= n);
			for (k = i; k < j; k++)
				CHECK(a[j] != a[k]);	/* evenly spread */
		}
	for (i = 0; i < (POOL_ROUNDS - 1) * n; i++)
		if (a[i] != a[i + n])
			periodic = 0;
	if (periodic)
		fprintf(stderr, "threads i and i + %d always share a pool\n",
		    n);
	CHECK(!periodic);			/* by chance: 7!^-7 */
}

/*
 * A block of another thread's pool: findpool() starts where it found the
 * last one, since a thread that frees what another one allocates usually
 * frees many.  So after the first free of an owner's blocks, each looks
 * into one other pool.  Two owners: their pools differ, so in a fixed order
 * at most one of them can be the first.  Taking turns, every block must
 * still be found, in any pool.
 */
#define FOREIGN	64
static void *foreign[2][FOREIGN];

static void *
alloc_foreign(void *arg)
{
	int i;

	for (i = 0; i < FOREIGN; i++)
		CHECK((((void **)arg)[i] = malloc(100 + i * 100)) != NULL);
	return NULL;
}

static void
t_static_findpool_last(void)
{
	pthread_t t;
	long before, tries;
	int i, j, n;

	free(malloc(1));
	n = obm_test_pool_layout(-1, NULL);
	if (n < 4)
		skip("too few pools for three threads with one each");
	for (i = 0; i < 2; i++) {
		CHECK(pthread_create(&t, NULL, alloc_foreign, foreign[i]) == 0);
		CHECK(pthread_join(t, NULL) == 0);
	}
	for (j = 0; j < 2; j++) {
		free(foreign[j][0]);
		before = obm_test_pools_searched();
		for (i = 1; i < FOREIGN / 2; i++)
			free(foreign[j][i]);
		tries = obm_test_pools_searched() - before;
		if (tries != FOREIGN / 2 - 1)
			fprintf(stderr, "%d blocks of one owner: %ld pools "
			    "searched\n", FOREIGN / 2 - 1, tries);
		CHECK(tries == FOREIGN / 2 - 1);
	}
	for (i = FOREIGN / 2; i < FOREIGN; i++)
		for (j = 0; j < 2; j++) {
			before = obm_test_pools_searched();
			free(foreign[j][i]);
			tries = obm_test_pools_searched() - before;
			CHECK(tries >= 1 && tries < n);
		}
}

/*
 * A thread keeps its pool's number in memory a program may overwrite: one
 * out of range must stop the program, not index past the pool table.
 */
static void
t_static_thread_pool_range(void)
{
	free(malloc(1));
	obm_test_set_thread_pool(obm_test_pool_layout(-1, NULL));
	free(malloc(1));
}

/*
 * The table of pages and large blocks is at most half full: fuller, the
 * linear probing in it walks long runs.
 */
static void
t_static_table_half_full(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), t[2];
	int i;

	for (i = 0; i < 3000; i++) {
		CHECK(malloc(pg) != NULL);
		obm_test_table(t);
		if (t[1] + 1 < t[0] / 2)
			fprintf(stderr, "%zu of %zu slots free\n", t[1], t[0]);
		CHECK(t[1] + 1 >= t[0] / 2);
	}
}

/*
 * The pools' random state takes the room of the pools in use, not of the
 * most there can be: every fork child clears it.
 */
static void
t_static_random_state_size(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n;
	uintptr_t a[9];

	free(malloc(1));
	n = (size_t)obm_test_pool_layout(-1, NULL);
	obm_test_sealed_areas(a);
	CHECK(a[5] == ((n * a[6] + pg - 1) & ~(pg - 1)) + 2 * pg);
}

/* ... nor may the order be the same in every process. */
static void
t_static_thread_pools_differ(void)
{
	char first[64], out[64];
	int i, st, differ = 0;

	for (i = 0; i < 16; i++) {
		st = run_self("OBM_TEST_PRINT_POOL", "1", RUN_OUT,
		    i == 0 ? first : out, sizeof(out));
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
		CHECK(strncmp(i == 0 ? first : out, "pool ", 5) == 0);
		if (i > 0 && strcmp(first, out) != 0)
			differ = 1;
	}
	if (!differ)
		fprintf(stderr, "the first thread's pool is always %s", first);
	CHECK(differ);				/* by chance: 7^-15 */
}

/*
 * ... nor in two children of one process: an attacker who took over one
 * child of a forking server would know its siblings' order.
 */
static void
t_static_fork_thread_pools(void)
{
	int a[2][3 * MAX_POOLS], i, n, fds[2], status;
	size_t len;
	pid_t pid;

	free(malloc(1));
	n = obm_test_pool_layout(-1, NULL) - 1;
	CHECK(n > 1 && n < MAX_POOLS);
	len = 3 * n * sizeof(a[0][0]);
	for (i = 0; i < 2; i++) {
		CHECK(pipe(fds) == 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			note_pools(a[i], 3 * n);
			CHECK(write(fds[1], a[i], len) == (ssize_t)len);
			_exit(failures != 0);
		}
		CHECK(read(fds[0], a[i], len) == (ssize_t)len);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		close(fds[0]);
		close(fds[1]);
	}
	if (memcmp(a[0], a[1], len) == 0)
		fprintf(stderr, "two fork children spread their threads over "
		    "the pools in the same order\n");
	CHECK(memcmp(a[0], a[1], len) != 0);	/* by chance: 7!^-2 at most */
}

/*
 * A fork child starts a new placement window for option M: with the
 * parent's, an attacker who learned the parent's layout (a forking
 * server) would know where the child's next mappings go.
 */
static void
t_static_fork_new_window(void)
{
	int status;
	pid_t pid;

	free(malloc(300000));		/* a mapping: there is a window */
	if (obm_test_randmap_window() == 0)
		skip("random placement, option M, is off here");
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(obm_test_randmap_window() != 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * When no random address can be had (a crowded address space, or Linux's
 * limit on the number of mappings), the kernel places the mapping: an
 * allocation never fails for want of a random spot.
 */
static void
t_static_randmap_fallback(void)
{
	char *p[8];
	int i;

	obm_test_randmap_fail(1);
	for (i = 0; i < 8; i++) {
		p[i] = malloc(300000);
		CHECK(p[i] != NULL);
		memset(p[i], 1, 300000);
	}
	obm_test_randmap_fail(0);
	for (i = 0; i < 8; i++)
		free(p[i]);
}

/*
 * OBM FIX (#35): malloc(0) crashed when memory ran out.  Its page is made
 * inaccessible before the page's record is made; when that failed, the page
 * went to the cache, which writes junk to it.  One child for each number of
 * mappings that may still succeed, so that each step fails in one of them.
 * The last child has mappings, but its table of pages cannot grow: since OBM
 * FIX #58 that makes malloc() fail only once the table is three quarters
 * full, which the others reach with 4K pages, but not with larger ones.
 * The allocator is set up first: without memory for that it aborts, as it
 * should.  In gcc's fully static program on DragonFly, which cannot register
 * the fork handlers early, nothing else has called malloc by now.
 */
static void
t_static_malloc0_nomem(void)
{
	int bad = 0, status;
	long n, i;
	pid_t pid;

	free(malloc(1));
	for (n = 0; n <= 24; n++) {
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			obm_test_nomem(n < 24 ? n : -1, n < 24 ? 0 : 8);
			for (i = 0; malloc(0) != NULL; i++)
				CHECK(i < 10000000);
			CHECK(errno == ENOMEM);
			/* and it recovers */
			obm_test_nomem(-1, 0);
			for (i = 0; i < 1000; i++)
				CHECK(malloc(0) != NULL && malloc(100) != NULL);
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		if (WIFSIGNALED(status))
			fprintf(stderr, "%ld mappings, then %s: malloc(0) "
			    "died of signal %d\n", n, n < 24 ? "none" :
			    "more, but no larger table", WTERMSIG(status));
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			bad++;
	}
	CHECK(bad == 0);
}

/*
 * OBM FIX (#36): the results of mprotect() were ignored.  Freeing the last
 * block of a page of malloc(0) opens the page for the cache; when that
 * failed, writing the junk crashed.  Enough blocks for some twenty pages of
 * any size: free() holds a few blocks back, and with only one page in each
 * of the four lists (5000 blocks, 64K pages) they kept every page in use.
 */
static void
t_static_malloc0_reopen_fails(void)
{
	size_t i, n = 5000 * ((size_t)sysconf(_SC_PAGESIZE) / 4096);
	void **p = malloc(n * sizeof(*p));

	CHECK(p != NULL);
	for (i = 0; i < n; i++)
		CHECK((p[i] = malloc(0)) != NULL);
	obm_test_nomem(-1, 1);
	for (i = 0; i < n; i++)
		free(p[i]);
	obm_test_nomem(-1, 0);
	for (i = 0; i < n; i++)
		CHECK((p[i] = malloc(1 + i % 100)) != NULL);
}

/*
 * ... and with option U, a block that could not be made inaccessible
 * stayed in the cache, open: a use after free went unnoticed.
 */
static void
t_static_close_fails(void)
{
	size_t sz = 3 * (size_t)sysconf(_SC_PAGESIZE);
	volatile char *p = malloc(sz);

	CHECK(p != NULL);
	memset((char *)p, 1, sz);
	obm_test_nomem(-1, 1);
	free((char *)p);
	obm_test_nomem(-1, 0);
	fprintf(stderr, "read after free: %d\n", p[0]);
}

/*
 * ... and so did the spare pages mapped along with a new one.  A thread that
 * starts gets a pool nobody has used, so its first block brings such pages.
 * Look at what the cache holds, not at the addresses near the block: pages
 * given back may be in use again at once, for something else.
 */
static void *
close_fails_fresh(void *arg)
{
	int i, noprot = *(int *)arg;
	void *q;

	obm_test_nomem(-1, noprot);
	CHECK(malloc(100) != NULL);
	obm_test_nomem(-1, 0);
	for (i = 0; i < 8 && (q = obm_test_cached_page(i)) != NULL; i++)
		CHECK(faults(q));
	if (!noprot)
		CHECK(i == 8);		/* there are such pages */
	return arg;
}

static void
t_static_close_fails_fresh(void)
{
	long opts[10];
	pthread_t t;
	int noprot;

	free(malloc(1));
	CHECK(obm_test_options(opts));
	if (opts[7] == 0 || opts[8] < 4)
		skip("no page cache, or no pool for each of three threads");
	for (noprot = 0; noprot < 2; noprot++) {
		CHECK(pthread_create(&t, NULL, close_fails_fresh, &noprot) ==
		    0);
		CHECK(pthread_join(t, NULL) == 0);
	}
}

/*
 * OBM FIX (#38): with option U, a block that cannot be closed does not go to
 * the cache, but by then the big cache may have dropped another to make room.
 * That one's slot must be empty: its memory is unmapped, and may be
 * anybody's by now.
 * (Without junk, which would write all 40 pages of every block.)
 */
static void
t_static_close_fails_evicts(void)
{
	size_t sz = 40 * (size_t)sysconf(_SC_PAGESIZE);
	static void *p[600];
	int i;

	for (i = 0; i < 600; i++)
		CHECK((p[i] = malloc(sz)) != NULL);
	for (i = 0; i < 300; i++)
		free(p[i]);			/* fills the cache */
	obm_test_nomem(-1, 1);
	for (; i < 600; i++)
		free(p[i]);
	obm_test_nomem(-1, 0);
	for (i = 0; i < 600; i++) {
		p[i] = malloc(sz);
		if (p[i] == NULL)
			fprintf(stderr, "no memory for block %d\n", i);
		CHECK(p[i] != NULL);
		memset(p[i], i, 100);
	}
	for (i = 0; i < 600; i++)
		CHECK(*(unsigned char *)p[i] == (unsigned char)i);
}

/*
 * Every way to give memory back or to resize it, for every kind of block.
 * Most mistakes found in this code were in one such path that forgot what the
 * others do.  After each step, in all the memory that belonged to the block
 * and can still be read, outside the block that is live now:
 * - no canary is left (option C) but the live block's own;
 * - nothing is left of the program's data, where the interface says that it
 *   is cleared: freezero(), recallocarray(), malloc_conceal()'s blocks;
 * and the live block holds the data it should.  A step that fails must leave
 * the block as it was.  The system may refuse to close pages (1), to unmap
 * them (2), or both (3).
 */
enum { W_FREE, W_FREEZERO, W_FREEZERO_PART, W_FREE_SIZED, W_RECALLOC_LESS,
    W_RECALLOC_MORE, W_HALF, W_LESS, W_SOME, W_DOUBLE, W_PAGE, W_WAYS };
static const char *way_name[W_WAYS] = { "free", "freezero",
    "freezero of a part", "free_sized", "recallocarray to half",
    "recallocarray to double", "realloc to half", "realloc to 1 less",
    "realloc to a little more", "realloc to double", "realloc to a page - 15" };
#define SECRET	0x5a

static sigjmp_buf out_of_peek;
static volatile sig_atomic_t peeking;

static void
page_is_closed(int sig)
{
	if (peeking)
		siglongjmp(out_of_peek, 1);
	signal(sig, SIG_DFL);	/* not peek()'s: an error, which comes again */
}

/*
 * Read memory that may be closed or gone: -1 if it cannot be read.  Not by
 * giving it to write(): GNU/Hurd's copies it in the program, and crashes.
 */
static int
peek(uintptr_t at, unsigned char *buf, size_t n)
{
	struct stat st;

	if (sigsetjmp(out_of_peek, 0) != 0) {
		peeking = 0;
		/*
		 * On GNU/Hurd, two such jumps in a row make the next mapping
		 * call fail once (measured without obsdmalloc).  Any call that
		 * sends a message in between prevents that.
		 */
		(void)fstat(STDERR_FILENO, &st);
		return -1;
	}
	peeking = 1;
	atomic_signal_fence(memory_order_seq_cst);
	memcpy(buf, (const void *)at, n);
	atomic_signal_fence(memory_order_seq_cst);
	peeking = 0;
	return 0;
}

/*
 * Fill a block with the program's data, or count how much of it is still
 * there: of a long one the ends and the middle only.
 */
static size_t
secret(unsigned char *p, size_t n, size_t upto, int fill)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, from, to;

	for (i = 0; i < 3; i++) {
		from = i == 0 ? 0 : i == 1 ? n / 2 - pg : n - 2 * pg;
		to = from + 2 * pg;
		if (n <= 16 * pg) {
			from = 0;
			to = n;
			i = 3;
		}
		if (to > upto)
			to = upto;
		if (fill)
			memset(p + from, SECRET, to - from);
		for (; !fill && from < to; from++)
			if (p[from] != SECRET)
				return from;
	}
	return upto;
}

struct relblock {
	unsigned char	*p;		/* the block, NULL: gone */
	size_t		 n;		/* as asked for */
	int		 conceal, aligned;
	uintptr_t	 mem[2];	/* all that belongs to it */
};

/* What is wrong with the memory of block o, now that l is live?  NULL: nothing */
static const char *
left_behind(const struct relblock *o, const struct relblock *l,
    int cleared, uintptr_t *where)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, step, canary = 0, data = 0;
	uintptr_t at, a, live = (uintptr_t)l->p, end = live + l->n, own = 0;
	uintptr_t old = (uintptr_t)o->p;
	static unsigned char buf[4096];

	/*
	 * A block that shrinks by less than half may stay as it is, its size
	 * and its canary too: malloc_usable_size() says where that is.
	 */
	if (l->p != NULL)
		own = live + malloc_usable_size(l->p);

	for (at = o->mem[0]; at < o->mem[1]; at += step) {
		step = sizeof(buf) - at % sizeof(buf);
		if (step > o->mem[1] - at)
			step = o->mem[1] - at;
		/* of long blocks, the ends, and around the old and new end */
		if (at > o->mem[0] + 3 * pg && at + 4 * pg < o->mem[1] &&
		    (at + pg < old + o->n || at > old + o->n + pg) &&
		    (l->p == NULL || at + pg < end || at > end + pg))
			continue;
		if (peek(at, buf, step) == -1) {
			canary = data = 0;
			continue;
		}
		for (i = 0; i < step; i++) {
			a = at + i;
			*where = a;
			if (l->p != NULL && a >= own && a < own + 32)
				canary = 0;	/* its own */
			else if (buf[i] == SECRET)
				;	/* four canary bytes may be this too */
			else if (buf[i] == obm_test_canary((void *)a)) {
				if (++canary == 4)
					return "a canary";
			} else
				canary = 0;
			/* if it is gone, or moved: all that belonged to it */
			if (cleared && (l->p == NULL || live != old ||
			    (a >= old && a < old + o->n)) &&
			    !(l->p != NULL && a >= live && a < end) &&
			    buf[i] == SECRET) {
				if (++data == 4)
					return "data";
			} else
				data = 0;
		}
	}
	/* and what the block brought along from its old place, past its data */
	for (at = live + (l->n < o->n ? l->n : o->n), canary = 0;
	    l->p != NULL && live != old && at < own && at < live + o->n + 32;
	    at++) {
		*where = old + (at - live);
		if (*(unsigned char *)at != obm_test_canary((void *)*where))
			canary = 0;
		else if (++canary == 4)
			return "copied, a canary";
	}
	return NULL;
}

/* One step; the block afterwards in b (p NULL: gone).  0: nothing to do */
static int
release_step(struct relblock *b, int way, int refuse, char *what,
    size_t whatsz)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, keep, lock;
	struct relblock o = *b;
	const char *wrong;
	uintptr_t at = 0;
	int cleared = b->conceal;

	if ((way == W_FREE_SIZED && b->aligned) || (way >= W_RECALLOC_LESS &&
	    b->n < 40))
		return 0;
	secret(b->p, b->n, b->n, 1);
	CHECK(obm_test_extent(b->p, o.mem) == 1);
	/*
	 * Linux clears pages that it is told to take back, and so hides what
	 * the library left there, unless they are locked.
	 */
	lock = refuse && o.mem[1] - o.mem[0] <= 6 * pg ? b->n : 0;
	if (lock)
		(void)mlock(b->p, lock);
	obm_test_nomem(-1, refuse);
	switch (way) {
	case W_FREE:
		free(b->p);
		b->n = 0;
		break;
	case W_FREEZERO:
		freezero(b->p, b->n);
		b->n = 0;
		cleared = 1;
		break;
	case W_FREEZERO_PART:
		freezero(b->p, b->n > 10 ? 10 : b->n);
		b->n = 0;
		break;
	case W_FREE_SIZED:
		free_sized(b->p, b->n);
		b->n = 0;
		break;
	case W_RECALLOC_LESS:
	case W_RECALLOC_MORE:
		b->n = way == W_RECALLOC_LESS ? b->n / 2 : b->n * 2;
		b->p = recallocarray(b->p, o.n, b->n, 1);
		cleared = 1;
		break;
	default:
		b->n = way == W_HALF ? b->n / 2 : way == W_LESS ? b->n - 1 :
		    way == W_SOME ? b->n + b->n / 9 : way == W_DOUBLE ? b->n * 2 :
		    pg - 15;
		b->p = realloc(b->p, b->n);
		break;
	}
	obm_test_nomem(-1, 0);
	if (b->n == 0)
		b->p = NULL;
	else if (b->p == NULL) {	/* failed: it is still there, whole */
		CHECK(refuse);
		*b = o;
	}
	keep = b->n < o.n ? b->n : o.n;
	if ((i = keep == 0 ? 0 : secret(b->p, o.n, keep, 0)) < keep)
		snprintf(what, whatsz, "byte %zu of %zu is lost", i, b->n);
	else if ((wrong = left_behind(&o, b, cleared, &at)) != NULL) {
		snprintf(what, whatsz, "%s left at byte %ld", wrong,
		    (long)(at - (uintptr_t)o.p));
	}
	if (lock)
		(void)munlock(o.p, lock);
	return 1;
}

static void
t_static_release_ways(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), k, bad = 0, steps = 0;
	size_t pairs = 0;
	const struct { size_t align, n; } kind[] = {
		{ 0, 1 }, { 0, 16 }, { 0, 100 }, { 0, 193 }, { 0, 900 },
		{ 0, pg / 4 }, { 0, pg / 2 - 7 }, { 0, pg / 2 },
		{ 0, pg / 2 + 1 }, { 0, pg - 100 }, { 0, pg - 16 },
		{ 0, pg - 1 }, { 0, pg }, { 0, pg + 1 }, { 0, 2 * pg - 20 },
		{ 0, 3 * pg + 100 }, { 0, 40 * pg + 5 }, { 0, 600 * pg + 7 },
		{ 256, 100 }, { 256, pg / 4 * 3 }, { pg, 100 },
		{ pg, pg - 100 }, { pg, pg - 15 }, { 4 * pg, 2 * pg + 5 },
	};
	int w1, w2, r1, r2, conceal, skip;
	struct sigaction sa;
	char what[100];
	unsigned char *page;
	struct relblock b;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = page_is_closed;
	sa.sa_flags = SA_NODEFER;	/* peek() jumps out of it */
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	page = mmap(NULL, pg, PROT_NONE
#ifdef PROT_MPROTECT
	    | PROT_MPROTECT(PROT_READ | PROT_WRITE)	/* NetBSD: to be opened */
#endif
	    , MAP_PRIVATE | MAP_ANON, -1, 0);
	CHECK(page != MAP_FAILED);
	CHECK(peek((uintptr_t)page, (unsigned char *)what, 10) == -1);
	CHECK(mprotect(page, pg, PROT_READ) == 0);
	CHECK(peek((uintptr_t)page, (unsigned char *)what, 10) == 0);
	free(malloc(1));
	for (k = 0; k < 2 * sizeof(kind) / sizeof(kind[0]); k++)
	for (w1 = 0; w1 < W_WAYS; w1++)
	for (r1 = 0; r1 < 4; r1++)
	for (w2 = 0; w2 < W_WAYS; w2++)
	for (r2 = 0; r2 < 4; r2++) {
		size_t al = kind[k / 2].align;
		int once = kind[k / 2].n > 16 * pg;	/* these take long */
		void *q = NULL;

		conceal = k % 2;
		if (conceal && al != 0)
			break;		/* there is no such call */
		if (r1 != 0 && r2 != 0 && r1 != r2)
			continue;
		/*
		 * Larger pages take longer: not every pair there.  Every first
		 * step once, but not again for a pair that is left out: with
		 * 64K pages that took most of a minute.
		 */
		skip = !once && pairs++ % (pg / 4096 | 1) != 0;
		if (skip && (w2 != 0 || r2 != 0))
			continue;
		memset(&b, 0, sizeof(b));
		b.n = kind[k / 2].n;
		b.conceal = conceal;
		b.aligned = al != 0;
		if (al != 0)
			CHECK(posix_memalign(&q, al, b.n) == 0);
		else
			q = conceal ? malloc_conceal(b.n) : malloc(b.n);
		CHECK(q != NULL);
		b.p = q;
		what[0] = 0;
		steps += (size_t)release_step(&b, w1, r1, what,
		    sizeof(what));
		if (what[0] != 0) {
			if (bad++ < 40)
				fprintf(stderr, "%s%s%zu bytes, %s%s: %s\n",
				    conceal ? "conceal, " : "",
				    al ? "aligned, " : "", kind[k / 2].n,
				    way_name[w1], r1 ? r1 == 1 ?
				    " (closing refused)" : r1 == 2 ?
				    " (unmapping refused)" : " (both refused)" :
				    "", what);
			w2 = W_WAYS;	/* the second step says no more */
			r2 = 4;
		} else if (b.p != NULL && !once) {
			if (skip) {
				free(b.p);
				continue;
			}
			b.aligned = 0;
			steps += (size_t)release_step(&b, w2, r2, what,
			    sizeof(what));
			if (what[0] != 0 && bad++ < 40)
				fprintf(stderr, "%s%s%zu bytes, %s (%d), then "
				    "%s (%d): %s\n", conceal ? "conceal, " :
				    "", al ? "aligned, " : "", kind[k / 2].n,
				    way_name[w1], r1, way_name[w2], r2, what);
		} else {
			w2 = W_WAYS;	/* there is no second step */
			r2 = 4;
		}
		free(b.p);
	}
	if (bad > 0)
		fprintf(stderr, "%zu of %zu steps left something behind\n",
		    bad, steps);
	CHECK(steps > 1000);
	CHECK(bad == 0);
}

/*
 * OBM FIX (#36): a cached block that could not be opened again was returned
 * closed.  It must be NULL, and the block must still be good afterwards.
 */
static void
t_static_open_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz;
	char *p, *q;
	long opts[10];
	int i;

	free(malloc(1));
	CHECK(obm_test_options(opts));
	if (opts[7] == 0)
		skip("the page cache is off: every block is new memory");
	/* a page of chunks, the small cache, the big one */
	for (i = 0; i < 3; i++) {
		sz = i == 0 ? 100 : i == 1 ? 3 * pg : 40 * pg;
		p = malloc(3 * pg);
		q = malloc(40 * pg);
		CHECK(p != NULL && q != NULL);
		free(p);
		free(q);
		obm_test_nomem(-1, 1);
		errno = 0;
		while ((p = malloc(sz)) != NULL && sz < pg)
			memset(p, 1, sz);	/* from pages open already */
		CHECK(p == NULL && errno == ENOMEM);
		obm_test_nomem(-1, 0);
		p = malloc(sz);
		CHECK(p != NULL);
		memset(p, 1, sz);
		free(p);
	}
}

/*
 * OBM FIX (#38): at Linux's limit on mappings, mprotect() and munmap() of a
 * part of a mapping fail, and that aborted the program.  Here every
 * mprotect() fails: no guard page means no memory, never a block without
 * one, and all is well afterwards.
 */
static void
t_static_guard_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz;
	volatile char *p;
	char *old;
	void *q;
	int i;

	old = malloc(3 * pg);
	CHECK(old != NULL);
	memset(old, 7, 3 * pg);
	/* a small block of pages, one for the big cache, one for neither */
	for (i = 0; i < 3; i++) {
		sz = (i == 0 ? 3 : i == 1 ? 40 : 600) * pg;
		obm_test_nomem(-1, 1);
		errno = 0;
		CHECK(malloc(sz) == NULL && errno == ENOMEM);
		q = NULL;
		CHECK(posix_memalign(&q, 4 * pg, sz) == ENOMEM);
		CHECK(realloc(old, sz + pg) == NULL);
		obm_test_nomem(-1, 0);
		p = malloc(sz);
		CHECK(p != NULL);
		memset((char *)p, 1, sz);
		CHECK(faults(p + sz));
		free((char *)p);
		CHECK(posix_memalign(&q, 4 * pg, sz) == 0);
		memset(q, 1, sz);
		CHECK(faults((char *)q + sz));
		free(q);
	}
	CHECK(old[0] == 7 && old[3 * pg - 1] == 7);
	free(old);
}

/*
 * ... and a block that shrinks keeps its pages, but is otherwise as if it
 * had shrunk: the size, the canary, and no old canary left to read.
 */
static void
t_static_shrink_guard_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = 8 * pg - 100;
	size_t small = 2 * pg + 100, i, same = 0;
	unsigned char *p, *q, canary[32];
	long opts[10];

	free(malloc(1));
	CHECK(obm_test_options(opts));
	p = malloc(sz);
	CHECK(p != NULL);
	for (i = 0; i < sz; i++)
		p[i] = (unsigned char)i;
	memcpy(canary, p + sz, sizeof(canary));
	obm_test_nomem(-1, 1);
	q = realloc(p, small);
	obm_test_nomem(-1, 0);
	if (opts[5] != 0)
		skip("option R is on: realloc() always moves the block");
	CHECK(q == p);
	for (i = 0; i < small; i++)
		CHECK(q[i] == (unsigned char)i);
	for (i = 0; i < sizeof(canary); i++)
		same += p[sz + i] == canary[i];
	if (opts[0] != 0)		/* option C: there is a canary */
		CHECK(same < sizeof(canary) / 2);
	CHECK(malloc_usable_size(q) == small);
	/* its size is the new one for everyone */
	q = recallocarray(q, small, small + 1, 1);
	CHECK(q != NULL && q[small - 1] == (unsigned char)(small - 1) &&
	    q[small] == 0);
	freezero(q, small + 1);
}

/*
 * OBM FIX (#43): a block that kept its pages when it shrank has its canary
 * in the middle of them.  When it was resized again, to fewer pages than it
 * had, that canary became data: readable, and so good for a forgery.
 */
static void
t_static_shrink_regrow_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, j, k, same;
	size_t first[2] = { 2 * pg + 100, 4 * pg + 100 };
	size_t second[4] = { 3 * pg, 4 * pg, 5 * pg + 10, 6 * pg };
	unsigned char *p, *q, canary[32];

	for (i = 0; i < 2; i++) {
		for (j = 0; j < 4; j++) {
			p = malloc(8 * pg);
			CHECK(p != NULL);
			memset(p, 0x11, 8 * pg);
			obm_test_nomem(-1, 1);
			q = realloc(p, first[i]);
			obm_test_nomem(-1, 0);
			if (q != p)
				skip("option R is on: realloc() always moves "
				    "the block");
			memcpy(canary, p + first[i], sizeof(canary));
			q = realloc(p, second[j]);
			CHECK(q != NULL);
			/* in the page that is closed now, if it shrank */
			if (second[j] >= first[i] + sizeof(canary)) {
				same = 0;
				for (k = 0; k < sizeof(canary); k++)
					same += q[first[i] + k] == canary[k];
				CHECK(same < sizeof(canary) / 2);
			}
			free(q);
		}
	}
}

/*
 * OBM FIX (#45): a small allocation that failed left whatever errno the
 * system had set.
 */
static void
t_static_nomem_errno(void)
{
	size_t i, n = 0;
	void *p;

	free(malloc(1));
	obm_test_nomem(0, 4);
	for (i = 0; i < 100000; i++) {
		errno = 0;
		p = malloc(100);
		if (p == NULL) {
			n++;
			CHECK(errno == ENOMEM);
			break;
		}
	}
	errno = 0;
	p = malloc_conceal(100);
	CHECK(p == NULL && errno == ENOMEM);
	obm_test_nomem(-1, 0);
	CHECK(n == 1);
}

static void
t_static_shrink_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	volatile char *p = malloc(8 * pg);

	CHECK(p != NULL);
	obm_test_nomem(-1, 1);
	p = realloc((char *)p, 2 * pg + 100);
	obm_test_nomem(-1, 0);
	if (p == NULL) {		/* R: it had to move, and could not */
		p = malloc(2 * pg + 100);
		CHECK(p != NULL);
	}
	p[2 * pg + 100] ^= 0x5a;
	free((char *)p);
}

/*
 * ... and here every munmap() fails: free() and realloc() lose the pages,
 * aligned allocation fails, and what must be cleared is.
 */
static void
t_static_munmap_fails(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, n = 3000;
	unsigned char *p, *big[70];
	static void *small[3000];
	void *q = NULL;
	pid_t child;
	int r, k, fd[2];
	char c;

	for (i = 0; i < n; i++)
		CHECK((small[i] = malloc(2000)) != NULL);
	/* more than the big cache holds, and one that no cache takes */
	for (i = 0; i < 70; i++)
		CHECK((big[i] = malloc((40 + i) * pg)) != NULL);
	p = malloc(600 * pg);
	CHECK(p != NULL);
	obm_test_nomem(-1, 2);
	for (i = 0; i < n; i++)
		free(small[i]);
	for (i = 0; i < 70; i++)
		free(big[i]);
	free(p);
	p = malloc(20 * pg);
	CHECK(p != NULL);
	memset(p, 3, 20 * pg);
	p = realloc(p, 5 * pg);
	CHECK(p != NULL && p[0] == 3 && p[5 * pg - 1] == 3);
	free(p);
	r = posix_memalign(&q, 4 * pg, 3 * pg);
	CHECK(r == ENOMEM);
	/*
	 * no cache takes these.  Locked, as secrets often are, and shared
	 * with a child: the kernel then does not drop the contents by
	 * itself (Linux: if locked; Solaris, which lets only root lock
	 * memory: if shared).
	 */
	for (k = 0; k < 3; k++) {
		p = malloc_conceal(3 * pg);
		CHECK(p != NULL);
		(void)mlock(p, 1);
		memset(p, 0x5a, 3 * pg);
		CHECK(pipe(fd) == 0);
		child = fork();
		CHECK(child != -1);
		if (child == 0) {
			/* until the parent is done, or gone */
			close(fd[1]);
			_exit(read(fd[0], &c, 1) == 0 ? 0 : 1);
		}
		close(fd[0]);
		/* all of the block, even if told to clear less: OBM FIX (#50) */
		if (k < 2)
			freezero(p, k == 0 ? 3 * pg : 10);
		else
			free(p);
		for (i = 0; i < 3 * pg; i++)
			if (((volatile unsigned char *)p)[i] != 0)
				break;
		if (i < 3 * pg)
			fprintf(stderr, "byte %zu is still there after %s\n",
			    i, k == 0 ? "freezero() of all of it" : k == 1 ?
			    "freezero() of 10 bytes" : "free()");
		CHECK(i == 3 * pg);
		close(fd[1]);
		CHECK(waitpid(child, &r, 0) == child && r == 0);
	}
	obm_test_nomem(-1, 0);
	for (i = 0; i < n; i++) {
		CHECK((small[i] = malloc(2000)) != NULL);
		memset(small[i], 1, 2000);
	}
	for (i = 0; i < n; i++)
		free(small[i]);
}

/*
 * How many pages of the whole system wait to be written to swap; -1 where
 * that is not known.  Only FreeBSD has this queue.
 */
static long
pages_for_swap(void)
{
#if defined(__has_include)
#if __has_include(<sys/sysctl.h>) && defined(MINCORE_SUPER)
	unsigned int v = 0;
	size_t len = sizeof(v);

	if (sysctlbyname("vm.stats.vm.v_laundry_count", &v, &len, NULL,
	    0) == 0 && len == sizeof(v))
		return (long)v;
#endif
#endif
	return -1;
}

/*
 * Does mincore() say of a page just written that it is modified?  FreeBSD's
 * says 0 for every page on powerpc64 (e5500), which means nothing.
 */
static int
mincore_tells(const unsigned char *p, size_t pg)
{
#if defined(MINCORE_MODIFIED) && defined(MINCORE_MODIFIED_OTHER)
	char v = 0;

	return mincore((void *)(uintptr_t)p, pg, &v) == 0 &&
	    (v & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER)) != 0;
#else
	(void)p;
	(void)pg;
	return 0;
#endif
}

/*
 * How many of these n pages still hold data, as far as the kernel is
 * concerned.  All were filled with bytes other than 0.  A page given back
 * reads as 0 at once on some systems.  Others take it when they need memory,
 * and until then only no longer count it as modified.  FreeBSD's mincore()
 * says so after MADV_DONTNEED too, but then the page waits to be written to
 * swap: before is what pages_for_swap() said before the pages were advised.
 * ask: what mincore_tells() said; if not, only the contents count.
 */
static size_t
pages_held(const unsigned char *p, size_t n, size_t pg, long before, int ask)
{
	long now = pages_for_swap();
	size_t i, held = 0;

	(void)ask;
	for (i = 0; i < n; i++) {
#if defined(MINCORE_MODIFIED) && defined(MINCORE_MODIFIED_OTHER)
		char v = 0;

		if (ask && mincore((void *)(uintptr_t)(p + i * pg), pg, &v) ==
		    0 &&
		    !(v & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER)))
			continue;
#endif
		if (((const volatile unsigned char *)p)[i * pg + pg - 1] != 0)
			held++;
	}
	if (held == 0 && before >= 0 && now - before > (long)(n / 2))
		held = (size_t)(now - before);
	return held;
}

/*
 * OBM FIX (#42): pages that could not be unmapped are lost, but their memory
 * must go back to the system.  MADV_DONTNEED does that on Linux only.
 */
static void
t_static_munmap_fails_memory(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = 600, held;
	unsigned char *p, *q;
	long before;
	int ask;

	/* more than any cache takes, and enough to stand out in a count */
	if (n * pg < 16 * 1024 * 1024)
		n = 16 * 1024 * 1024 / pg;
	p = malloc(n * pg);
	CHECK(p != NULL);
	memset(p, 0x5a, n * pg);
	ask = mincore_tells(p, pg);
	CHECK(pages_held(p, n, pg, -1, ask) == n);
	before = pages_for_swap();
	obm_test_nomem(-1, 2);
	free(p);
	obm_test_nomem(-1, 0);
	held = pages_held(p, n, pg, before, ask);
	if (held == 0)
		return;
	/*
	 * Does this system take memory back at all, and show it?  MADV_FREE
	 * first: after MADV_DONTNEED Solaris has the pages on their way to
	 * swap, and keeps them (OBM FIX #47).
	 */
	q = mmap(NULL, n * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	CHECK(q != MAP_FAILED);
	memset(q, 0x5a, n * pg);
	before = pages_for_swap();
#ifdef MADV_FREE
	(void)madvise((void *)q, n * pg, MADV_FREE);
#endif
#ifdef MADV_DONTNEED
	(void)madvise((void *)q, n * pg, MADV_DONTNEED);
#endif
	if (pages_held(q, n, pg, before, ask) != 0)
		skip("madvise() gives no memory back here, or does not show it");
	fprintf(stderr, "%zu of %zu lost pages keep their memory\n", held, n);
	CHECK(held == 0);
}

/*
 * OBM FIX (#61): nor may pages of malloc(0) that can be neither opened nor
 * unmapped keep theirs.  They are pages that were used before: the cache's.
 */
static int
by_address(const void *a, const void *b)
{
	uintptr_t x = (uintptr_t)*(void *const *)a;
	uintptr_t y = (uintptr_t)*(void *const *)b;

	return x < y ? -1 : x > y;
}

static void
t_static_malloc0_lost_memory(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = 10000 * (pg / 4096), i;
	void **p = malloc(n * sizeof(*p));
	uintptr_t page = 0;
	size_t pages = 0, held = 0;
	unsigned char *q;
	void *used[300];

	CHECK(p != NULL);
	for (i = 0; i < 300; i++) {
		CHECK((used[i] = malloc(pg)) != NULL);
		memset(used[i], 0x5a, pg);
	}
	for (i = 0; i < 300; i++)
		free(used[i]);
	for (i = 0; i < n; i++)
		CHECK((p[i] = malloc(0)) != NULL);
	obm_test_nomem(-1, 3);
	for (i = 0; i < n; i++)
		free(p[i]);
	/* let go of the blocks that free() holds back */
	for (i = 0; i < 2000; i++)
		free(malloc(100));
	obm_test_nomem(-1, 0);
	qsort(p, n, sizeof(*p), by_address);
	for (i = 0; i < n; i++) {
		if (((uintptr_t)p[i] & ~(uintptr_t)(pg - 1)) == page)
			continue;		/* its neighbour's */
		page = (uintptr_t)p[i] & ~(uintptr_t)(pg - 1);
		if (mprotect((void *)page, pg, PROT_READ | PROT_WRITE) != 0)
			continue;
		pages++;
		held += pages_held((void *)page, 1, pg, -1, 0);
	}
	CHECK(pages > 10);
	if (held <= pages / 4)
		return;		/* those that were still in use */
	/*
	 * The system's own way, on a page in the middle of a mapping, as those
	 * are: NetBSD 11.1 gives such a part nothing back, but a whole one.
	 */
	q = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	CHECK(q != MAP_FAILED);
	memset(q, 0x5a, 3 * pg);
	q += pg;
	CHECK(mprotect(q, pg, PROT_NONE) == 0);
#ifdef MADV_FREE
	(void)madvise((void *)q, pg, MADV_FREE);
#endif
#ifdef MADV_DONTNEED
	(void)madvise((void *)q, pg, MADV_DONTNEED);
#endif
	CHECK(mprotect(q, pg, PROT_READ | PROT_WRITE) == 0);
	if (pages_held(q, 1, pg, -1, 0) != 0)
		skip("madvise() gives no memory back here, or does not show it");
	fprintf(stderr, "%zu of %zu lost pages keep their memory\n", held,
	    pages);
	CHECK(held <= pages / 4);
}

/*
 * OBM FIX (#39): in a fork child, freezero() of a block from a pool that
 * was busy at the fork left the contents in memory.
 */
static void
t_static_fork_freezero(void)
{
	size_t sizes[3] = { 100, 3000, 100000 }, i;
	volatile unsigned char *p[3];
	int j, status;
	pid_t pid;

	for (j = 0; j < 3; j++) {
		p[j] = malloc(sizes[j]);
		CHECK(p[j] != NULL);
		memset((void *)p[j], 0x5a, sizes[j]);
	}
	obm_test_mark_busy(1);
	pid = fork();
	obm_test_mark_busy(0);
	CHECK(pid >= 0);
	if (pid == 0) {
		for (j = 0; j < 3; j++) {
			freezero((void *)p[j], sizes[j]);
			for (i = 0; i < sizes[j]; i++)
				if (p[j][i] != 0)
					break;
			if (i < sizes[j])
				fprintf(stderr, "freezero() of %zu bytes left "
				    "them readable\n", sizes[j]);
			CHECK(i == sizes[j]);
		}
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * A chunk_info whose page holds only ones that are in use (free = 0) or only
 * free ones (1), as obm_test_record() finds them: a page of them is full
 * after some hundred pages of two chunks each.
 */
static void *
chunk_info_page(int want_free)
{
	size_t sz = (size_t)sysconf(_SC_PAGESIZE) / 2 - 100;
	void *p, *info;
	int i;

	do
		CHECK((p = malloc(sz)) != NULL);
	while (obm_test_record(2, p) != NULL);
	info = obm_test_record(1, p);
	if (!want_free)
		return info;
	/* the next page of chunks needs a new page of records */
	do
		CHECK((p = malloc(sz)) != NULL);
	while ((info = obm_test_record(2, p)) == NULL);
	free(p);
	for (i = 0; i < 2000; i++)	/* until p is no longer delayed */
		free(malloc(100));
	return info;
}

/*
 * OBM FIX (#44): there, freezero() cleared whatever its caller pointed it
 * at.  Memory that a pool of the child uses is certainly not a lost block.
 */
static void
t_static_fork_freezero_bogus(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), i, n = 6 * pg;
	const char *what[11] = { "a pointer into a live block",
	    "a size that reaches into a live block",
	    "a size that wraps around", "a block freed before (small)",
	    "a block freed before (big)", "a page of chunks",
	    "the table of regions", "a chunk_info in use",
	    "a free chunk_info", "the caches' arrays",
	    "the pool's descriptor" };
	unsigned char *lost, *p, *big, *chunk;
	int c, fd[2], status;
	char msg[200];
	ssize_t r;
	pid_t pid;

	lost = malloc(100);
	CHECK(lost != NULL);
	for (c = 0; c < 11; c++) {
		CHECK(pipe(fd) == 0);
		obm_test_mark_busy(1);
		pid = fork();
		obm_test_mark_busy(0);
		CHECK(pid >= 0);
		if (pid == 0) {
			no_core();
			dup2(fd[1], 2);
			p = malloc(n);
			big = malloc(100 * pg);
			chunk = malloc(200);
			CHECK(p != NULL && big != NULL && chunk != NULL);
			memset(p, 0x77, n);
			switch (c) {
			case 0:
				freezero(p + pg, pg);
				break;
			case 1:
				freezero(p - pg, 2 * pg);
				break;
			case 2:
				freezero(lost, SIZE_MAX - 10);
				break;
			case 3:
				freezero(p, n);
				freezero(p, n);
				break;
			case 4:
				freezero(big, 100 * pg);
				freezero(big, 100 * pg);
				break;
			case 5:
				freezero((unsigned char *)((uintptr_t)chunk &
				    ~(uintptr_t)(pg - 1)) - 1, 2);
				break;
			case 6:
				freezero(obm_test_record(0, NULL), 1);
				break;
			case 7:
				freezero(chunk_info_page(0), 1);
				break;
			case 8:
				freezero(chunk_info_page(1), 1);
				break;
			case 9:
				freezero(obm_test_record(3, NULL), 1);
				break;
			case 10:
				freezero(obm_test_record(4, NULL), 1);
				break;
			}
			for (i = 0; i < n; i++)
				if (c < 2 && p[i] != 0x77)
					_exit(3);
			_exit(4);
		}
		close(fd[1]);
		/* the message comes in several pieces */
		for (i = 0; i < sizeof(msg) - 1; i += (size_t)r) {
			r = read(fd[0], msg + i, sizeof(msg) - 1 - i);
			if (r <= 0)
				break;
		}
		msg[i] = '\0';
		close(fd[0]);
		CHECK(waitpid(pid, &status, 0) == pid);
		if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT ||
		    strstr(msg, "bogus pointer") == NULL) {
			fprintf(stderr, "%s: status %#x, \"%s\"\n", what[c],
			    status, msg);
			failures++;
		}
	}
	CHECK(failures == 0);
}

/*
 * OBM FIX (#40): the canary of a freed block stayed in memory, for the next
 * owner to read and to use for an overflow of a later block there.  By
 * chance a byte of junk equals the canary's: count.
 */
static void
canary_gone(size_t sz)
{
	unsigned char canary[15];	/* the slot's: 208 bytes or more */
	void *keep[64];
	volatile unsigned char *p;
	size_t i, same = 0;

	for (i = 0; i < 64; i++)	/* keep its page in use */
		CHECK((keep[i] = malloc(sz)) != NULL);
	p = malloc(sz);
	CHECK(p != NULL);
	for (i = 0; i < sizeof(canary); i++)
		canary[i] = p[sz + i];
	free((void *)p);
	if (faults((volatile char *)p))
		skip("freed memory is out of reach here");
	for (i = 0; i < sizeof(canary); i++)
		same += p[sz + i] == canary[i];
	if (same >= sizeof(canary) / 2)
		fprintf(stderr, "%zu of %zu canary bytes readable after free() "
		    "of %zu bytes\n", same, sizeof(canary), sz);
	CHECK(same < sizeof(canary) / 2);
	for (i = 0; i < 64; i++)
		free(keep[i]);
}

static void
t_free_hides_canary(void)
{
	canary_gone(193);
}

static void
t_free_hides_canary_large(void)
{
	canary_gone((size_t)sysconf(_SC_PAGESIZE) + 900);
}

/*
 * OBM FIX (#49): a block resized to just under a page starts where its page
 * does, but counts as shifted to the page's end.  realloc() wrote a canary
 * behind it, and free() neither checked nor removed it: the next owner could
 * read it.  Such blocks have a canary since #67; none may be left after free().
 */
static void
t_realloc_page_no_canary(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz = pg - 15, i, j, same;
	size_t from[3] = { pg, pg / 4 * 3, pg - 1 };
	unsigned char canary[15];
	volatile unsigned char *p;

	for (i = 0; i < 3; i++) {
		p = malloc(from[i]);
		CHECK(p != NULL);
		memset((void *)p, 0x11, from[i]);
		p = realloc((void *)p, sz);
		CHECK(p != NULL && p[0] == 0x11 && p[pg / 4 * 3 - 1] == 0x11);
		for (j = 0; j < sizeof(canary); j++)
			canary[j] = p[sz + j];
		free((void *)p);
		if (faults((volatile char *)p))
			skip("freed memory is out of reach here");
		for (same = 0, j = 0; j < sizeof(canary); j++)
			same += p[sz + j] == canary[j];
		if (same >= sizeof(canary) / 2)
			fprintf(stderr, "the canary of a block of %zu bytes "
			    "that had %zu is readable after free()\n", sz,
			    from[i]);
		CHECK(same < sizeof(canary) / 2);
	}
}

/*
 * The test's own copy of the ways a kernel can zero a mapping in fork
 * children (obm_wipe_on_fork(), obm_port.h).
 */
#if defined(MADV_WIPEONFORK) || defined(INHERIT_ZERO) || \
    defined(MAP_INHERIT_ZERO) || defined(MC_INHERIT_ZERO)
#define WANT_WIPE	1
#else
#define WANT_WIPE	0
#endif

/*
 * Wherever the headers offer a way, obm_wipe_on_fork() must use it: a
 * fork child finds the range zeroed, also one that is not a whole number
 * of pages (the embedded generator's state), and the pools' random
 * reservoir is marked as wiped.  Without it, the callers fall back to a
 * pid check, and every child keeps a copy of its parent's generator
 * state until it next allocates (OBM FIX #25: illumos' MC_INHERIT_ZERO
 * was not used).  Elsewhere it must say it did nothing.
 */
static void
t_static_wipe_on_fork(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), len = pg + 100, i;
	unsigned char *p;
	int r, status;
	pid_t pid;

	free(malloc(1));
	p = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
	    -1, 0);
	CHECK(p != MAP_FAILED);
	memset(p, 0xa5, 2 * pg);
	errno = 0;
	r = obm_test_wipe_on_fork(p, len);
	if (!WANT_WIPE) {
		CHECK(r == -1);
		CHECK(obm_test_reservoir_wiped() == 0);
		CHECK(munmap(p, 2 * pg) == 0);
		return;
	}
	if (r != 0)
		fprintf(stderr, "obm_wipe_on_fork: %d (errno %d)\n", r, errno);
	CHECK(r == 0);
	CHECK(obm_test_reservoir_wiped() == 1);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		for (i = 0; i < len; i++)
			if (p[i] != 0)
				_exit(1);
		_exit(0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	for (i = 0; i < 2 * pg; i++)		/* the parent keeps its own */
		CHECK(p[i] == 0xa5);
	CHECK(munmap(p, 2 * pg) == 0);
}

static int
all_zero(uintptr_t p, size_t n)
{
	const unsigned char *b = (const unsigned char *)p;

	while (n--)
		if (*b++ != 0)
			return 0;
	return 1;
}

/*
 * A fork child holds nothing of its parent's arc4random state (the
 * embedded generator's) once the fork handler has run, before it draws a
 * byte.  Where the kernel cannot wipe it (Solaris; -DOBM_RANDOM_FALLBACK
 * pretends so), the handler only marked it for replacement: until its
 * first draw, every child kept the parent's key and buffered keystream,
 * from which the parent's next output, the seeds of its pools' generators,
 * follows (OBM FIX #26).  Nothing to check with libc's arc4random.
 */
static void
t_static_fork_random_cleared(void)
{
	uintptr_t s[4];
	int status;
	pid_t pid;

	free(malloc(1));			/* seeds a pool's generator */
	obm_test_random_state(s);
	if (s[1] == 0)
		skip("this build uses the C library's arc4random");
	CHECK(s[0] != 0 && s[2] != 0);
	CHECK(!all_zero(s[2], s[3]));
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(!(all_zero(s[0], s[1]) && all_zero(s[2], s[3])));
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(!all_zero(s[2], s[3]));		/* the parent keeps its own */
}

/*
 * ... and it is cleared in the safe order: the key and the buffered bytes
 * first, the counts last.  The other way round, a draw in between would leave
 * counts that vouch for a key of zeros.
 */
static uintptr_t half_state[4];
static volatile int half_seen;

static void
half_cleared(void)
{
	half_seen = all_zero(half_state[2], half_state[3]) &&
	    !all_zero(half_state[0], half_state[1]) ? 1 : 2;
}

static void
t_static_fork_random_order(void)
{
	int status;
	pid_t pid;

	free(malloc(1));
	obm_test_random_state(half_state);
	if (half_state[1] == 0)
		skip("this build uses the C library's arc4random");
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		/* the kernel may have cleared it already: fill it again */
		memset((void *)half_state[0], 1, half_state[1]);
		memset((void *)half_state[2], 1, half_state[3]);
		obm_test_random_half_cleared(half_cleared);
		obm_random_forked();
		if (half_seen != 1)
			_exit(1 + half_seen);
		_exit(!(all_zero(half_state[0], half_state[1]) &&
		    all_zero(half_state[2], half_state[3])));
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
t_static_fork_busy_pool_realloc(void)
{
	char *p = malloc(100);
	pid_t pid;
	int status;

	obm_test_mark_busy(1);
	pid = fork();
	obm_test_mark_busy(0);
	if (pid == 0)
		p = realloc(p, 200);		/* must abort */
	else {
		CHECK(waitpid(pid, &status, 0) == pid);
		/* pass the child's fate on to the runner */
		if (WIFSIGNALED(status))
			raise(WTERMSIG(status));
	}
	_exit(0);
}

/*
 * OBM FIX (#6): recallocarray() with equal old and new sizes returned p
 * at once, before any check: a freed (or never allocated) pointer came
 * back as live, and a freed large block could then be handed out twice.
 * Found by review (upstream behaviour).
 */
static void
t_recallocarray_same_size(void)
{
	char *p = calloc(1, 100), *q;

	memset(p, 7, 100);
	q = recallocarray(p, 100, 100, 1);
	CHECK(q == p && q[99] == 7);
	free(q);
}

static void
t_recallocarray_same_freed_small(void)
{
	char *keep = malloc(32), *p = malloc(32);

	free(p);
	(void)recallocarray(p, 32, 32, 1);
	free(keep);
}

static void
t_recallocarray_same_freed_large(void)
{
	char *p = malloc(100000);

	free(p);
	(void)recallocarray(p, 100000, 100000, 1);
}

/*
 * ... nor a block moved to its page's end, passed by its page's start:
 * findpool() accepts that pointer, so only the same-size path's own
 * pointer check catches it.  (Found while porting OBM 6 to ottomalloc.)
 */
static void
t_recallocarray_same_page_start(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), n = pg - 100;
	char *p = malloc(n);
	char *page = (char *)((uintptr_t)p & ~(uintptr_t)(pg - 1));

	CHECK(p != NULL);
	CHECK(page != p);	/* such sizes move to the page's end */
	(void)recallocarray(page, n, n, 1);
}

static void
t_recallocarray_same_stack(void)
{
	char buf[64];

	free(malloc(1));
	(void)recallocarray(buf, 8, 8, 1);
}

/*
 * OBM FIX (#7): aligned blocks between half a page and a page (and any
 * smaller request with an alignment of a page or more) are laid out as a
 * whole page from its start.  Upstream recorded only the page, so with
 * canaries the slack after the request went unchecked.  Found by review.
 */
static size_t
scaled(size_t n)	/* n of 4096 bytes: the same part of a real page */
{
	return n * ((size_t)sysconf(_SC_PAGESIZE) / 4096);
}

static void *volatile stale_sink;

/*
 * OBM FIX (#62): without canaries, realloc() took any pointer into a page of
 * small blocks: freed long ago, it came back as live, and the next malloc()
 * of that size returned it once more.
 */
static void
t_realloc_freed_long_ago(void)
{
	char *near[64], *p;
	int i;

	for (i = 0; i < 64; i++)	/* keep its page in use */
		CHECK((near[i] = malloc(100)) != NULL);
	p = near[32];
	free(p);
	/*
	 * No longer among those held back.  Blocks of another size, which
	 * cannot be the same one again: that hid the error now and then.
	 */
	for (i = 0; i < 2000; i++)
		free(malloc(1000));
	stale_sink = realloc(p, 100);
}

static void
t_realloc_chunk_interior(void)
{
	volatile size_t off = 16;
	char *p = malloc(100);

	CHECK(p != NULL);
	stale_sink = realloc(p + off, 100);
}

static void
t_realloc_zero_interior(void)
{
	volatile size_t off = 5;
	char *p = malloc(0);

	CHECK(p != NULL);
	stale_sink = realloc(p + off, 0);
}

/*
 * OBM FIX (#63): a realloc() that left the block in place overwrote its
 * canary without a look at it: an overflow before that went unnoticed.
 */
static void
overflow_then_realloc(size_t sz, size_t newsz)
{
	volatile char *p = malloc(sz);
	volatile size_t at = sz;

	CHECK(p != NULL);
	p[at] ^= 1;
	free(realloc((void *)p, newsz));
}

static void
t_realloc_canary_chunk(void)
{
	overflow_then_realloc(20, 24);
}

static void
t_realloc_canary_same_pages(void)
{
	overflow_then_realloc(scaled(5000), scaled(5100));
}

static void
t_realloc_canary_shrink(void)
{
	overflow_then_realloc(scaled(9000), scaled(5000));
}

/*
 * OBM FIX (#64): malloc_usable_size() says that all of a small block may be
 * used, but calloc() cleared only what was asked for: the rest was junk, or
 * what the last owner had left.
 */
static void
t_calloc_usable_zero(void)
{
	static const size_t sizes[] = { 1, 17, 100, 700, 1025, 2000 };
	size_t i, j, k, n, bad = 0;
	char *p, *q;

	for (k = 0; k < 2; k++)
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
	for (j = 0; j < 50; j++) {
		p = malloc(sizes[i]);
		CHECK(p != NULL);
		memset(p, 0x5a, malloc_usable_size(p));
		if (k == 0) {
			free(p);
			q = calloc(1, sizes[i]);
		} else {
			memset(p, 0, malloc_usable_size(p));
			q = recallocarray(p, 1, sizes[i] + 1, 1);
		}
		CHECK(q != NULL);
		for (n = 0; n < malloc_usable_size(q); n++)
			if (q[n] != 0)
				break;
		if (n < malloc_usable_size(q))
			bad++;
		free(q);
	}
	if (bad != 0)
		fprintf(stderr, "%zu of 600 blocks are not all zero\n", bad);
	CHECK(bad == 0);
}

/*
 * OBM FIX (#65): a realloc() to more than half of a large block's pages keeps
 * them all, and recorded nothing: an overflow of up to half of the block went
 * unnoticed, and the old size still counted as the block's.
 */
static void
t_realloc_shrink_recorded(void)
{
	size_t was = scaled(40000), is = scaled(25000);
	char *p = malloc(was);

	CHECK(p != NULL);
	p = realloc(p, is);
	CHECK(p != NULL);
	if (malloc_usable_size(p) != is)
		fprintf(stderr, "usable size %zu, not %zu\n",
		    malloc_usable_size(p), is);
	CHECK(malloc_usable_size(p) == is);
	/* the block may be resized and freed as any other */
	p = recallocarray(p, is, is + 100, 1);
	CHECK(p != NULL && malloc_usable_size(p) >= is + 100);
	p = realloc(p, was);
	CHECK(p != NULL);
	p = realloc(p, is);
	CHECK(p != NULL);
	free_sized(p, is);
}

static void
t_realloc_shrink_overflow(void)
{
	volatile char *p = malloc(scaled(40000));
	volatile size_t at = scaled(25000);

	CHECK(p != NULL);
	p = realloc((void *)p, at);
	CHECK(p != NULL);
	p[at] ^= 1;
	free((void *)p);
}

/*
 * OBM FIX (#66): recallocarray() copied from a pointer into the middle of a
 * block before it looked at it, and crashed on the guard page.
 */
static void
t_recallocarray_interior_copy(void)
{
	volatile size_t off = scaled(4000);
	char *p = malloc(scaled(5000));

	CHECK(p != NULL);
	stale_sink = recallocarray(p + off, scaled(5000), scaled(6000), 1);
}

/*
 * OBM FIX (#67): a block of half a page to a page lies at the end of its
 * page, but for up to 15 bytes, which had no canary.
 */
static void
t_shifted_C(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), sz;
	char *p;

	/* no overflow: every way to such a block, and on from it */
	for (sz = pg / 2 + 1; sz < pg; sz += pg / 512 + 1) {
		p = malloc(sz);
		CHECK(p != NULL);
		memset(p, 1, sz);
		p = realloc(p, pg / 2 + 1 + (sz * 7) % (pg / 2 - 1));
		CHECK(p != NULL);
		p = realloc(p, 3 * pg);
		CHECK(p != NULL);
		p = realloc(p, sz);
		CHECK(p != NULL && p[0] == 1);
		p = realloc(p, 2 * pg);
		CHECK(p != NULL);
		free(p);
		p = calloc(1, sz);
		CHECK(p != NULL && p[sz - 1] == 0);
		p = recallocarray(p, sz, pg - 1, 1);
		CHECK(p != NULL);
		freezero(p, pg - 1);
	}
}

/* ... and the canary of one that was shrunk without an overflow is good */
static void
t_realloc_shrink_recorded_C(void)
{
	char *p = malloc(scaled(40000));

	CHECK(p != NULL);
	p = realloc(p, scaled(25000));
	CHECK(p != NULL);
	p = realloc(p, scaled(39000));
	CHECK(p != NULL);
	p = realloc(p, scaled(24000));
	CHECK(p != NULL);
	free(p);
}

/* recallocarray() that changes nothing looked at no canary either (#63) */
static void
overflow_then_recalloc(size_t sz)
{
	volatile char *p = malloc(sz);
	volatile size_t at = sz;

	CHECK(p != NULL);
	p[at] ^= 1;
	stale_sink = recallocarray((void *)p, sz, sz, 1);
}

static void
t_recalloc_same_canary(void)
{
	overflow_then_recalloc(20);
}

static void
t_recalloc_same_canary_large(void)
{
	overflow_then_recalloc(scaled(5000));
}

static void
t_shifted_overflow(void)
{
	volatile size_t at = scaled(3072) - 7;
	volatile char *p = malloc(at);

	CHECK(p != NULL);
	p[at] ^= 1;
	free((void *)p);
}

static void
t_shifted_overflow_realloc(void)
{
	volatile size_t at = scaled(3072) - 7;
	volatile char *p = malloc(at + 500);

	CHECK(p != NULL);
	p = realloc((void *)p, at);
	CHECK(p != NULL);
	p[at] ^= 1;
	free((void *)p);
}

/* shifted by 0 bytes (OBM FIX #49) */
static void
t_shifted_overflow_last(void)
{
	volatile size_t at = (size_t)sysconf(_SC_PAGESIZE) - 3;
	volatile char *p = malloc(at);

	CHECK(p != NULL);
	p[at] ^= 1;
	free((void *)p);
}

static void
aligned_overflow(size_t al, size_t sz)
{
	char *p = NULL;

	CHECK(posix_memalign((void **)&p, al, sz) == 0);
	CHECK(((uintptr_t)p & (al - 1)) == 0);
	p[sz] ^= 0xff;		/* one byte past the request */
	free(p);
}

/* named after their sizes with 4K pages */
static void
t_aligned_canary_64_3000(void)
{
	aligned_overflow(64, scaled(3000));
}

static void
t_aligned_canary_4096_100(void)
{
	aligned_overflow(scaled(4096), 100);
}

static void
t_aligned_canary_4096_2100(void)
{
	aligned_overflow(scaled(4096), scaled(2100));
}

static void
t_aligned_canary_8192_100(void)
{
	aligned_overflow(scaled(8192), 100);
}

/* ... and their true size is used everywhere, with canaries on. */
static void
t_aligned_canary_sizes(void)
{
	const size_t cases[][2] = {		/* alignment, size */
		{ 64, scaled(3000) }, { scaled(4096), 100 },
		{ scaled(4096), scaled(2100) }, { scaled(8192), 100 },
		{ scaled(4096), 0 }, { scaled(65536), scaled(4000) },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		size_t al = cases[i][0], sz = cases[i][1];
		unsigned char *p = NULL, *q;

		const char *o = getenv("OBSDMALLOC_OPTIONS");

		CHECK(posix_memalign((void **)&p, al, sz) == 0);
		if (o != NULL && strchr(o, 'C') != NULL)
			CHECK(malloc_usable_size(p) == sz);	/* exact */
		else
			CHECK(malloc_usable_size(p) >= sz);
		memset(p, 0x33, malloc_usable_size(p));		/* all usable */
		fill(p, sz, 6);
		q = realloc(p, sz + scaled(5000));	/* grows */
		CHECK(q != NULL && check_fill(q, sz, 6));
		free(q);

		CHECK(posix_memalign((void **)&p, al, sz) == 0);
		fill(p, sz, 6);
		q = realloc(p, sz / 2 + 1);		/* shrinks */
		CHECK(q != NULL && check_fill(q, sz / 2 + 1 < sz ?
		    sz / 2 + 1 : sz, 6));
		free(q);

		CHECK(posix_memalign((void **)&p, al, sz) == 0);
		fill(p, sz, 6);
		q = recallocarray(p, sz, sz + 10, 1);
		CHECK(q != NULL && check_fill(q, sz, 6));
		free(q);

		CHECK(posix_memalign((void **)&p, al, sz) == 0);
		free_sized(p, sz);
		CHECK(posix_memalign((void **)&p, al, sz) == 0);
		freezero(p, sz);
		p = aligned_alloc(al, sz);
		CHECK(p != NULL);
		free_aligned_sized(p, al, sz);
	}
}

/* recallocarray() with a larger old size than was asked for, too */
static void
t_aligned_canary_recalloc_big(void)
{
	char *p = NULL;
	size_t sz = scaled(3000);

	CHECK(posix_memalign((void **)&p, 64, sz) == 0);
	(void)recallocarray(p, sz + 1, scaled(4000), 1);
}

/* realloc() moving the block copies the request, not its canary */
static void
t_aligned_canary_realloc_no_leak(void)
{
	unsigned char *p = NULL, *q;
	size_t sz = scaled(3000), i;

	CHECK(posix_memalign((void **)&p, 64, sz) == 0);
	memset(p, 0, sz);
	q = realloc(p, scaled(20000));		/* a new block */
	CHECK(q != NULL);
	for (i = sz; i < sz + 32; i++)
		CHECK(q[i] == 0 || q[i] == 0xdb || q[i] == 0xdf);
	free(q);
}

static void
t_aligned_canary_free_sized_big(void)
{
	char *p = NULL;
	size_t sz = scaled(3000);

	CHECK(posix_memalign((void **)&p, 64, sz) == 0);
	free_sized(p, sz + 1);		/* more than was asked for */
}

/*
 * OBM FIX (#8): realloc() of a pointer into the middle of a large block
 * was accepted (free() rejects it): the data slid, bytes past the block
 * were read, and the interior pointer could come back as live.  Found
 * while fixing the above (upstream).
 */
static void
t_realloc_large_interior_shrink(void)
{
	char *p = malloc(100000);

	(void)realloc(p + 16, 90000);
}

static void
t_realloc_large_interior_moved(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	char *p = malloc(pg * 3 / 4);		/* moved to the page's end */

	(void)realloc(p + 16, pg * 7 / 8);
}

/*
 * OBM FIX (#9): with canaries, realloc() copied the old chunk's canary
 * bytes into the new block, and growing a chunk in place exposed them:
 * readable canary bytes help forge an overflow that keeps them.  A canary
 * byte is never 0 or a junk byte, and the bytes past the old request
 * must not be canary.
 */
static int
no_canary_bytes(const unsigned char *p, size_t from, size_t to)
{
	for (; from < to; from++)
		if (p[from] != 0 && p[from] != 0xdb && p[from] != 0xdf)
			return 0;
	return 1;
}

static void
t_realloc_no_canary_leak(void)
{
	int i;

	for (i = 0; i < 100; i++) {
		unsigned char *a = malloc(10), *b;

		memset(a, 0, 10);
		b = realloc(a, 40);			/* a new chunk */
		CHECK(b != NULL && no_canary_bytes(b, 10, 40));
		free(b);
		a = malloc(20);
		memset(a, 0, 20);
		b = realloc(a, 30);			/* in place, same bucket */
		CHECK(b != NULL && no_canary_bytes(b, 20, 30));
		free(b);
	}
}

/* ... nor when a large block grows within its pages */
static void
t_realloc_no_canary_leak_large(void)
{
	size_t n = (size_t)sysconf(_SC_PAGESIZE) + 900;
	int i;

	for (i = 0; i < 50; i++) {
		unsigned char *a = malloc(n), *b;

		memset(a, 0, n);
		b = realloc(a, n + 1000);		/* same two pages */
		CHECK(b != NULL && no_canary_bytes(b, n, n + 1000));
		free(b);
	}
}

/* ... nor when a large block grows in place into the pages after it */
static void
t_realloc_no_canary_leak_grow(void)
{
	/* more than one page: a smaller block is moved to its page's end */
	size_t sz = 16 * (size_t)sysconf(_SC_PAGESIZE), n = sz - 100;
	int try;

	(void)malloc(1);
	for (try = 0; try < 256; try++) {
		unsigned char *p, *q, *r;

		/* make room after the block, as realloc_in_place does */
		r = mmap(NULL, 3 * sz, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		CHECK(r != MAP_FAILED);
		munmap(r, 2 * sz);
		p = malloc(n);
		CHECK(p != NULL);
		munmap(r + 2 * sz, sz);
		q = map_at(p + sz, sz);
		if (q == MAP_FAILED)
			continue;	/* occupied; leak p and try again */
		munmap(q, sz);
		memset(p, 0, n);
		q = realloc(p, 2 * sz);
		CHECK(q != NULL);
		/* moved (a hint the kernel ignored): nothing was exposed */
		if (q == p)
			CHECK(no_canary_bytes(q, n, sz));
		free(q);
		return;
	}
	CHECK(!"no block with free space after it");
}

/* ------------------------------------------------ replacement-only */

/*
 * Fork handlers that allocate.  This constructor runs early: before the
 * library's in the statically linked suite (obmtest_static), where it is
 * also the program's first allocation, made from inside pthread_atfork().
 * The library must neither deadlock there (registering its own handlers
 * from inside malloc would, in glibc) nor abort when these handlers,
 * registered before its own, allocate while it holds every lock.
 */
static volatile int atfork_armed;

/*
 * Also a page-aligned block: in a program linked with the library, free()
 * on Darwin asked the system's zone about it, which takes a lock the
 * forking thread holds.  Any chunk that starts a page did the same, about
 * one malloc(100) in 128, so that alone failed one run in four.
 */
static volatile size_t atfork_page;

static volatile int atfork_raises;	/* fork_handler_forks */
static void (*volatile atfork_prepare_does)(void);
static void (*volatile atfork_parent_does)(void);
static void (*volatile atfork_child_does)(void);

static void
atfork_prepare(void)
{
	if (atfork_prepare_does != NULL)
		atfork_prepare_does();
}

static void
atfork_parent(void)
{
	if (atfork_parent_does != NULL)
		atfork_parent_does();
}

static void
atfork_child(void)
{
	if (atfork_child_does != NULL)
		atfork_child_does();
}

static void
atfork_alloc(void)
{
	void *p;

	if (atfork_raises)
		raise(SIGUSR1);
	if (atfork_armed) {
		free(malloc(100));
		if (posix_memalign(&p, atfork_page, atfork_page) == 0)
			free(p);
	}
}

/*
 * Where a static program cannot call pthread_atfork() that early
 * (DragonFly: tests/static_atfork_probe.c), the fully static suite
 * registers the handlers in the test instead.
 */
#if !defined(OBM_TEST_NO_EARLY_ATFORK)
__attribute__((constructor(101)))
#endif
static void
register_atfork_early(void)
{
	pthread_atfork(atfork_alloc, atfork_alloc, atfork_alloc);
	pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
}

static void
t_fork_handlers_allocate(void)
{
	int i, status;

#if defined(OBM_TEST_NO_EARLY_ATFORK)
	register_atfork_early();
#endif
	atfork_page = (size_t)sysconf(_SC_PAGESIZE);
	atfork_armed = 1;
	for (i = 0; i < 20; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			free(malloc(10));
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
}

/*
 * OBM FIX (#68): a signal handler that forks, as one that replaces a dead
 * worker does, may interrupt fork() itself, between the library's handlers:
 * the inner fork() waited for the lock that the outer one held.  The early
 * handlers above run in that very moment, and raise the signal there.  (Where
 * they do not, static_raw_fork_forks shows that fork() takes no such lock.)
 */
static volatile sig_atomic_t forks_in_handler;

static void
handler_forks(int sig)
{
	int saved = errno, status;
	pid_t pid;

	(void)sig;
	atfork_raises = 0;		/* not in this fork() too */
	pid = fork();
	if (pid == 0)
		_exit(0);
	if (pid > 0 && waitpid(pid, &status, 0) == pid && status == 0)
		forks_in_handler++;
	errno = saved;
}

/*
 * Whether fork() itself hangs then, without the library: asks
 * fork_handler_control, which is next to this program or in tests/.
 */
static int
fork_control(char *arg)
{
	static const char name[] = "fork_handler_control";
	const char *slash = strrchr(progpath, '/');
	char path[1024];
	int status;
	pid_t pid;

	snprintf(path, sizeof(path), "%.*s%s",
	    slash == NULL ? 0 : (int)(slash - progpath) + 1, progpath, name);
	if (access(path, X_OK) != 0)
		snprintf(path, sizeof(path), "tests/%s", name);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		unsetenv("LD_PRELOAD");
		unsetenv("DYLD_INSERT_LIBRARIES");
		execl(path, path, arg, (char *)NULL);
		_exit(127);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
		fprintf(stderr, "cannot run %s\n", path);
	return status;
}

static int
fork_itself_hangs(void)
{
	int status = fork_control(NULL);

	return WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM;
}

static int
fork_itself_refuses(void)
{
	static char arg[] = "direct";
	int status = fork_control(arg);

	return WIFEXITED(status) && WEXITSTATUS(status) == 3;
}

#ifdef HAVE_RAW_FORK
/* a child made past the C library's fork() does not work here at all? */
static int
raw_fork_breaks(int again)
{
	static char raw[] = "raw", raw_again[] = "raw-again";
	int status = fork_control(again ? raw_again : raw);

	return WIFEXITED(status) && WEXITSTATUS(status) == 4;
}
#define RAW_FORK_BREAKS	"a child made past the C library's fork() breaks here " \
	"with the system's malloc too"
#endif

/* Darwin's stops the program: a lock of its own, taken twice */
static int
fork_itself_traps(int sig)
{
	static char arg[] = "direct";
	int status = fork_control(NULL);

	if (!WIFSIGNALED(status) || WTERMSIG(status) != sig)
		status = fork_control(arg);
	return WIFSIGNALED(status) && WTERMSIG(status) == sig;
}

static void
forks_in_handlers(void)
{
	struct sigaction sa;
	sigset_t before, after;
	int i, sig, status;
	pid_t pid;

	free(malloc(10));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler_forks;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	CHECK(sigemptyset(&before) == 0 && sigaddset(&before, SIGUSR2) == 0);
	CHECK(sigprocmask(SIG_SETMASK, &before, NULL) == 0);
	for (i = 1; i <= 20; i++) {
		atfork_raises = 1;
		pid = fork();
		CHECK(pid >= 0);
		CHECK(forks_in_handler >= i);	/* in the child too */
		/* and the program's signal mask is what it was */
		CHECK(sigprocmask(SIG_SETMASK, NULL, &after) == 0);
		for (sig = 1; sig < 32; sig++)
			CHECK(sig == SIGKILL || sig == SIGSTOP ||
			    sigismember(&before, sig) ==
			    sigismember(&after, sig));
		free(malloc(100));
		if (pid == 0)
			_exit(failures != 0);
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
}

#define REFUSED_STATUS	80	/* all is well, but the inner fork() failed */

static void
may_hang(void (*test)(void))
{
	int status;
	pid_t pid;

#if defined(OBM_TEST_NO_EARLY_ATFORK)
	register_atfork_early();
#endif
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(20);
		test();
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM &&
	    fork_itself_hangs())
		skip("fork() while a handler of another fork() runs hangs here "
		    "with the system's malloc too");
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGTRAP &&
	    fork_itself_traps(SIGTRAP))
		skip("fork() while a handler of another fork() runs ends the "
		    "program here with the system's malloc too");
	/*
	 * Where the C library refuses the inner fork() (Solaris), going on
	 * after that is all there is to test.
	 */
	if (WIFEXITED(status) && WEXITSTATUS(status) == REFUSED_STATUS &&
	    fork_itself_refuses())
		return;
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
t_fork_handler_forks(void)
{
	may_hang(forks_in_handlers);
}

static void forks_in_fork_handlers(void);

static void
t_fork_in_fork_handler(void)
{
	may_hang(forks_in_fork_handlers);
}

/*
 * The first version of that fix blocked all signals between the library's
 * handlers.  A garbage collector stops the other threads with a signal and
 * waits for their answer: with a thread stopped that held a lock of the C
 * library, the one in fork() waited for that lock and never answered.  And a
 * thread that another library's handler started kept all signals blocked, and
 * what such a handler changed in the mask was undone.
 */
static volatile sig_atomic_t masks_seen, masks_wrong;

static void
looks_at_mask(void)
{
	sigset_t now;
	int sig;

	masks_seen++;
	if (sigprocmask(SIG_SETMASK, NULL, &now) != 0)
		masks_wrong++;
	for (sig = 1; sig < 32; sig++)
		if (sigismember(&now, sig) != (sig == SIGUSR2))
			masks_wrong++;
}

static void
changes_mask(void)
{
	sigset_t more;

	looks_at_mask();
	(void)sigemptyset(&more);
	(void)sigaddset(&more, SIGPIPE);
	(void)sigprocmask(SIG_BLOCK, &more, NULL);
}

static void
t_fork_handlers_signals(void)
{
	sigset_t mask, now;
	int status;
	pid_t pid;

#if defined(OBM_TEST_NO_EARLY_ATFORK)
	register_atfork_early();
#endif
	free(malloc(10));
	CHECK(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGUSR2) == 0);
	CHECK(sigprocmask(SIG_SETMASK, &mask, NULL) == 0);
	atfork_prepare_does = atfork_parent_does = looks_at_mask;
	atfork_child_does = changes_mask;
	pid = fork();
	CHECK(pid >= 0);
	CHECK(masks_seen == 2);
	if (masks_wrong)
		fprintf(stderr, "in the %s: %d signals are blocked or open "
		    "that were not\n", pid == 0 ? "child" : "parent",
		    (int)masks_wrong);
	CHECK(masks_wrong == 0);
	if (pid == 0) {
		CHECK(sigprocmask(SIG_SETMASK, NULL, &now) == 0);
		CHECK(sigismember(&now, SIGPIPE) == 1);
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* A fork handler that forks itself: it waited for the outer fork()'s lock. */
static volatile sig_atomic_t inner_forks, inner_refused;

static void
forks_once(void)
{
	int status;
	pid_t pid;

	atfork_prepare_does = atfork_parent_does = atfork_child_does = NULL;
	pid = fork();
	if (pid == 0) {
		free(malloc(100));
		_exit(0);
	}
	if (pid < 0)
		inner_refused = 1;
	if (pid > 0 && waitpid(pid, &status, 0) == pid && status == 0)
		inner_forks++;
}

static void
forks_in_fork_handlers(void)
{
	int i, status;
	pid_t pid;

	free(malloc(10));
	for (i = 0; i < 3; i++) {
		inner_forks = 0;
		atfork_prepare_does = i == 0 ? forks_once : NULL;
		atfork_parent_does = i == 1 ? forks_once : NULL;
		atfork_child_does = i == 2 ? forks_once : NULL;
		pid = fork();
		CHECK(pid >= 0);
		free(malloc(100));
		if (pid == 0)
			_exit(failures != 0 || (i == 2 && inner_forks != 1 &&
			    !inner_refused));
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		CHECK(i == 2 || inner_forks == 1 || inner_refused);
	}
	if (inner_refused && failures == 0)
		_exit(REFUSED_STATUS);
}

/*
 * OBM FIX (#69): in the child, handlers run in the order they were
 * registered in.  One that was registered before the library's, and
 * allocates, waited for ever for a lock whose holder is not in the child.
 */
static atomic_int pool_taken;

static void *
takes_pool_1(void *arg)
{
	obm_test_set_thread_pool(1);
	free(malloc(100));
	if (arg != NULL)
		obm_test_lock_init();
	obm_test_lock_pool();
	atomic_store(&pool_taken, 1);
	for (;;)
		pause();
	return NULL;
}

/*
 * Where the library is a malloc zone (Darwin), libSystem's fork() has it lock
 * every pool, and waits as long as that takes: no pool may be held for good.
 */
static void
needs_fork_with_busy_pool(void)
{
#ifdef MALLOC_PTR_IN_USE_RANGE_TYPE
	skip("fork() waits for all pools here, and this test holds one");
#endif
}

/*
 * End a test in which that thread still holds pool 1: not through exit(), at
 * which a fully static program's C++ runtime frees memory and would wait.
 */
static void
leave_pool_taken(int status)
{
	fflush(NULL);
	_exit(status);
}

static uint32_t early_lost;
static char *early_block;

static void
early_child_allocates(void)
{
	early_lost = obm_test_lost();
	obm_test_set_thread_pool(1);
	early_block = malloc(100);
	if (early_block != NULL)
		memset(early_block, 0x3c, 100);
	/* as a thread that this handler made would be: at work in pool 3 */
	obm_test_set_thread_pool(3);
	free(malloc(100));
	obm_test_mark_busy(1);
}

static void
t_static_fork_early_child(void)
{
	pthread_t t;
	pid_t pid;
	int i, status;

	free(malloc(10));
	if (!obm_test_reservoir_wiped())
		skip("this kernel cannot clear memory in fork children, which "
		    "is how the library notices");
	CHECK(pthread_create(&t, NULL, takes_pool_1, NULL) == 0);
	while (!atomic_load(&pool_taken))
		usleep(1000);
	obm_test_set_thread_pool(2);
	atfork_child_does = early_child_allocates;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(10);
		if (early_lost != 0)
			_exit(77);	/* the library's handler was first */
		/* pool 1 set aside, and pool 3 not, which the second would */
		if (obm_test_lost() != (uint32_t)1 << 1)
			fprintf(stderr, "pools set aside: %#x\n",
			    (unsigned)obm_test_lost());
		CHECK(obm_test_lost() == (uint32_t)1 << 1);
		obm_test_mark_busy(0);
		CHECK(early_block != NULL);
		for (i = 0; i < 100; i++)
			CHECK(early_block[i] == 0x3c);
		free(early_block);
		for (i = 1; i < 4; i++) {
			obm_test_set_thread_pool(i);
			free(malloc(5000));
		}
		_exit(failures != 0);
	}
	alarm(10);			/* also for a child stuck in fork() */
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
		fprintf(stderr, "the library's fork handler runs first here\n");
		leave_pool_taken(SKIP_STATUS);
	}
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	leave_pool_taken(failures != 0);
}

/*
 * A system may accept the request to zero memory in fork children and not
 * do it (QEMU's user-mode emulation did).  The library's handler must not
 * take a child for one that is in order already because of that.
 */
static void
t_static_fork_not_wiped(void)
{
	pthread_t t;
	pid_t pid;
	int status;

	needs_fork_with_busy_pool();
	free(malloc(10));
	CHECK(pthread_create(&t, NULL, takes_pool_1, NULL) == 0);
	while (!atomic_load(&pool_taken))
		usleep(1000);
	obm_test_set_thread_pool(2);
	obm_test_not_wiped();
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(10);
		CHECK(obm_test_lost() == (uint32_t)1 << 1);
		obm_test_set_thread_pool(1);
		free(malloc(100));
		_exit(failures != 0);
	}
	alarm(20);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	leave_pool_taken(failures != 0);
}

/*
 * Two threads that such a handler started, and no allocation before that: only
 * one of them may put the allocator in order, and the other waits until that
 * is done.  It took a pool that was then set up anew under it.
 */
/*
 * Wait until *flag is set, but no longer than ms.  By the clock: usleep(2000)
 * takes 20 ms where the system's clock ticks 100 times a second (NetBSD).
 */
static void
wait_for(atomic_int *flag, long ms)
{
	struct timespec t0, t;

	if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
		return;
	while (!atomic_load(flag)) {
		usleep(2000);
		if (clock_gettime(CLOCK_MONOTONIC, &t) != 0 ||
		    (t.tv_sec - t0.tv_sec) * 1000L +
		    (t.tv_nsec - t0.tv_nsec) / 1000000L >= ms)
			break;
	}
}

static atomic_int first_is_in, first_is_done, second_is_done;
static uint32_t second_lost;
static const char *first_waits_at;	/* the first thread, in its reset */
static unsigned int second_pool;

static int sleep_refused;

static void
first_is_there(void)
{
	unsigned long before = obm_test_yields();
	int i;

	atomic_store(&first_is_in, 1);
	/* the second would take a moment to get into its pool */
	wait_for(&second_is_done, 500);
	/* on a busy machine, each of its yields may take a few milliseconds */
	for (i = 0; sleep_refused && i < 7000 &&
	    obm_test_yields() - before <= 100; i++)
		usleep(1000);
	atomic_store(&first_is_in, 2);
}

/*
 * pthread_create() may allocate in the child, always or (NetBSD) now and then:
 * then the child is in order before a new thread runs, and there is nothing to
 * see.  Such a child ends with ALLOCATED_STATUS, and the test tries another.
 */
#define ALLOCATED_STATUS	78
#define NOT_BETWEEN		76	/* fork() came back after the reset */
#define ALLOCATED_TRIES		20
#define ALLOCATED	"pthread_create() allocates here, so that the child is " \
			"in order before another thread runs"

static void *
first_in_child(void *arg)
{
	if (obm_test_lost() != 0)
		_exit(ALLOCATED_STATUS);
	obm_test_set_thread_pool(1);
	obm_test_on_pthread_call(first_waits_at, first_is_there, 0);
	free(malloc(100));
	atomic_store(&first_is_done, 1);
	return arg;
}

/*
 * How often the second yields while it waits for the first, about half a
 * second: a thread that does nothing else never lets one of lower real-time
 * priority go on.
 */
static unsigned long waiting_yields;

static void *
second_in_child(void *arg)
{
	unsigned long before;
	char *p;
	int i;

	/*
	 * It never comes, or was here already, where pthread_create()
	 * allocated: then the two do not meet.
	 */
	wait_for(&first_is_in, 200);
	if (atomic_load(&first_is_in) != 1)
		_exit(ALLOCATED_STATUS);
	obm_test_set_thread_pool(second_pool);
	before = obm_test_yields();
	p = malloc(100);
	waiting_yields = obm_test_yields() - before;
	if (p != NULL)
		memset(p, 0x3c, 100);
	second_lost = obm_test_lost();
	if (second_pool != 1)		/* the first one uses that */
		obm_test_mark_busy(1);	/* at work in there */
	atomic_store(&second_is_done, 1);
	wait_for(&first_is_done, 5000);	/* it has done all it does */
	if (second_pool != 1)
		obm_test_mark_busy(0);
	for (i = 0; p != NULL && i < 100; i++)
		if (p[i] != 0x3c)
			second_lost = ~(uint32_t)0;
	free(p);
	return arg;
}

static void
early_child_threads(void)
{
	pthread_t a, b;

	early_lost = obm_test_lost();
	if (early_lost != 0)
		return;
	alarm(10);
	if (pthread_create(&a, NULL, first_in_child, NULL) != 0 ||
	    pthread_create(&b, NULL, second_in_child, NULL) != 0)
		_exit(3);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
}

static void *
lives_a_moment(void *arg)
{
	usleep(20000);
	return arg;
}

static void
two_threads_in_new_child(const char *waits_at, unsigned int pool)
{
	pthread_t t, some[3];
	pid_t pid;
	int i, status, tries = 0;

	first_waits_at = waits_at;
	second_pool = pool;
	free(malloc(10));
	/*
	 * Three stacks to use again without an allocation: the next thread
	 * here takes one, and the child's two threads the others.
	 */
	for (i = 0; i < 3; i++)
		CHECK(pthread_create(&some[i], NULL, lives_a_moment, NULL) == 0);
	for (i = 0; i < 3; i++)
		CHECK(pthread_join(some[i], NULL) == 0);
	if (!obm_test_reservoir_wiped())
		skip("this kernel cannot clear memory in fork children, which "
		    "is how the library notices");
	CHECK(pthread_create(&t, NULL, takes_pool_1, NULL) == 0);
	while (!atomic_load(&pool_taken))
		usleep(1000);
	obm_test_set_thread_pool(2);
	atfork_child_does = early_child_threads;
again:
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (early_lost != 0)
			_exit(77);	/* the library's handler was first */
		/* pool 1 alone, and before the second went to work */
		if (obm_test_lost() != (uint32_t)1 << 1 ||
		    second_lost != (uint32_t)1 << 1)
			fprintf(stderr, "pools set aside: %#x, then %#x\n",
			    (unsigned)second_lost, (unsigned)obm_test_lost());
		CHECK(second_lost == (uint32_t)1 << 1);
		CHECK(obm_test_lost() == (uint32_t)1 << 1);
		if (sleep_refused)	/* then it must yield all the time */
			CHECK(waiting_yields > 100);
		else
			CHECK(waiting_yields <= 100);
		_exit(failures != 0);
	}
	alarm(20);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == ALLOCATED_STATUS) {
		if (++tries < ALLOCATED_TRIES)
			goto again;
		fprintf(stderr, ALLOCATED "\n");
		leave_pool_taken(SKIP_STATUS);
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
		fprintf(stderr, "the library's fork handler runs first here\n");
		leave_pool_taken(SKIP_STATUS);
	}
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	leave_pool_taken(failures != 0);
}

static void
t_static_fork_early_threads(void)
{
	two_threads_in_new_child("pthread_mutex_init(&obm_mutexes[i].s.m)", 3);
}

/*
 * ... also in a sandbox that refuses nanosleep(): the second thread went round
 * without a pause then, and one of lower real-time priority never went on.
 */
static void
t_static_fork_wait_no_sleep(void)
{
	sleep_refused = 1;
	obm_test_no_sleep();
	two_threads_in_new_child("pthread_mutex_init(&obm_mutexes[i].s.m)", 3);
}

/*
 * ... and the second wants the very pool that is just being set up anew.  It
 * read the pool's number there, before it looked whether it had to wait: "bad
 * pool index 0".
 */
static void
t_static_fork_early_pool(void)
{
	two_threads_in_new_child("obm_reset_pools", 1);
}

/*
 * A thread of the new child that calls fork() while another one puts the
 * child in order: that one had cleared the marks of the pools that were in
 * use at the first fork(), and not yet set these up anew.  So the grandchild
 * took them for good.  The hook runs after the pools' locks are made.
 */
static atomic_int reset_goes_on, grandchild_done;
static int grandchild_status;

static void
wait_for_grandchild(void)
{
	atomic_store(&reset_goes_on, 1);
	wait_for(&grandchild_done, 2000);
	atomic_store(&reset_goes_on, 2);
}

static void *
forks_meanwhile(void *arg)
{
	pid_t pid;

	wait_for(&reset_goes_on, 2000);
	pid = fork();
	if (pid == 0) {
		alarm(10);
		obm_test_on_pthread_call(NULL, NULL, 0);
		free(malloc(100));
		_exit(atomic_load(&reset_goes_on) != 1 ? NOT_BETWEEN :
		    obm_test_lost() == (uint32_t)1 << 1 ? 0 : 79);
	}
	if (pid < 0 || waitpid(pid, &grandchild_status, 0) != pid)
		grandchild_status = -1;
	atomic_store(&grandchild_done, 1);
	return arg;
}

static pthread_t forking_thread;

/*
 * Start a thread in the new child, and have f called at that pthread call when
 * the library's handler puts the child in order.  Not if pthread_create() or
 * the new thread has allocated and so done that already: allocated_early.
 */
static pthread_t handler_thread;
static int creating;
static atomic_int allocated_early;
static const char *then_at;
static void (*then_do)(void);

static void
first_reset(void)
{
	if (!creating && pthread_equal(pthread_self(), handler_thread))
		obm_test_on_pthread_call(then_at, then_do, 0);
	else
		atomic_store(&allocated_early, 1);
}

static void
thread_then_reset(void *(*thread)(void *), const char *at, void (*f)(void))
{
	atfork_child_does = NULL;	/* not in a grandchild too */
	handler_thread = pthread_self();
	then_at = at;
	then_do = f;
	obm_test_on_pthread_call("pthread_sigmask", first_reset, 0);
	creating = 1;
	if (pthread_create(&forking_thread, NULL, thread, NULL) != 0)
		_exit(3);
	creating = 0;
	if (atomic_load(&allocated_early))
		_exit(ALLOCATED_STATUS);
}

static void
early_child_forks(void)
{
	early_lost = obm_test_lost();
	if (early_lost != 0)
		return;
	alarm(15);
	thread_then_reset(forks_meanwhile,
	    "pthread_mutex_init(&arc4random_mtx)", wait_for_grandchild);
}

static void
t_static_fork_during_reset(void)
{
	pthread_t t, again;
	uintptr_t a[9];
	pid_t pid;
	int status, tries = 0;

	needs_fork_with_busy_pool();
	free(malloc(10));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	/*
	 * Two stacks to use again without an allocation: the next thread here
	 * takes one, and the child's thread the other.
	 */
	CHECK(pthread_create(&again, NULL, lives_a_moment, NULL) == 0);
	CHECK(pthread_create(&t, NULL, lives_a_moment, NULL) == 0);
	CHECK(pthread_join(again, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(pthread_create(&t, NULL, takes_pool_1, NULL) == 0);
	while (!atomic_load(&pool_taken))
		usleep(1000);
	obm_test_set_thread_pool(2);
	atfork_child_does = early_child_forks;
again:
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (early_lost != 0)
			_exit(77);	/* the library's handler was first */
		if (atomic_load(&allocated_early))
			_exit(ALLOCATED_STATUS);
		pthread_join(forking_thread, NULL);
		if (WIFEXITED(grandchild_status) &&
		    WEXITSTATUS(grandchild_status) == NOT_BETWEEN)
			_exit(NOT_BETWEEN);
		if (grandchild_status != 0)
			fprintf(stderr, "grandchild's status %#x: a pool in "
			    "use at the first fork() counts as good\n",
			    (unsigned)grandchild_status);
		CHECK(grandchild_status == 0);
		CHECK(obm_test_lost() == (uint32_t)1 << 1);
		_exit(failures != 0);
	}
	alarm(50);	/* the child 15 s, fork_itself_hangs() 10 */
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
		fprintf(stderr, "the library's fork handler runs first here\n");
		leave_pool_taken(SKIP_STATUS);
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == ALLOCATED_STATUS) {
		if (++tries < ALLOCATED_TRIES)
			goto again;
		fprintf(stderr, ALLOCATED "\n");
		leave_pool_taken(SKIP_STATUS);
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == NOT_BETWEEN) {
		fprintf(stderr, "no fork() gets in between here: it waits "
		    "until the first one has ended\n");
		leave_pool_taken(SKIP_STATUS);
	}
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM &&
	    fork_itself_hangs()) {
		fprintf(stderr, "fork() while a handler of another fork() runs "
		    "hangs here with the system's malloc too\n");
		leave_pool_taken(SKIP_STATUS);
	}
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	leave_pool_taken(failures != 0);
}

/*
 * A signal that reaches the new child while it is put in order: a handler that
 * allocates, or forks, was stopped with "recursive call", though the program
 * had interrupted no malloc.  0 and 1: in a child whose memory the kernel has
 * cleared where it can, 2 and 3: where it promised to and did not; 1 and 3 are
 * for a handler that forks.
 */
static volatile sig_atomic_t usr1_forks, usr1_seen, usr1_too_early;

static void
allocates_or_forks(int sig)
{
	int saved = errno, status;
	pid_t pid;

	(void)sig;
	free(malloc(100));
	if (usr1_forks) {
		pid = fork();
		if (pid == 0) {
			free(malloc(100));
			_exit(0);
		}
		if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0)
			return;
	}
	usr1_seen++;
	errno = saved;
}

/*
 * Does the C library itself hold signals back while the handlers run (Solaris,
 * illumos)?  Then nothing here depends on what obsdmalloc blocks.
 */
static volatile sig_atomic_t libc_defers;
#define LIBC_DEFERS	"the C library itself holds signals back while fork() " \
			"runs its handlers here"

/* sig was raised, and its handler has not run although the mask allows it */
static int
held_back(int sig, int seen)
{
	sigset_t now;

	return !seen && sigprocmask(SIG_SETMASK, NULL, &now) == 0 &&
	    !sigismember(&now, sig);
}

static void
raise_usr1_first(void)
{
	raise(SIGUSR1);
	libc_defers = held_back(SIGUSR1, usr1_seen);
}

static void
raise_usr1(void)
{
	alarm(10);	/* the handler's fork() may hang: fork_itself_hangs() */
	raise(SIGUSR1);
	usr1_too_early = usr1_seen;	/* handled within the reset */
}

static void
check_reset_signal(int forks)
{
	struct sigaction sa;
	int how, status;
	pid_t pid;

	free(malloc(100));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = allocates_or_forks;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	atfork_child_does = raise_usr1_first;
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(libc_defers ? 77 : 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
		skip(LIBC_DEFERS);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	atfork_child_does = NULL;
	usr1_forks = forks;
	for (how = forks; how < 4; how += 2) {
		if (how >= 2)
			obm_test_not_wiped();
		obm_test_on_pthread_call(
		    "pthread_mutex_init(&obm_mutexes[i].s.m)", raise_usr1, 0);
		pid = fork();
		CHECK(pid >= 0);
		if (pid == 0) {
			sigset_t now;

			alarm(10);
			free(malloc(100));
			CHECK(usr1_seen == 1);
			CHECK(!usr1_too_early);
			CHECK(sigprocmask(SIG_SETMASK, NULL, &now) == 0);
			CHECK(sigismember(&now, SIGUSR1) == 0);
			CHECK(sigismember(&now, SIGTERM) == 0);
			_exit(failures != 0);
		}
		obm_test_on_pthread_call(NULL, NULL, 0);
		CHECK(waitpid(pid, &status, 0) == pid);
		if (usr1_forks && WIFSIGNALED(status) &&
		    WTERMSIG(status) == SIGALRM && fork_itself_hangs())
			skip("fork() while a handler of another fork() runs "
			    "hangs here with the system's malloc too");
		if (usr1_forks && WIFSIGNALED(status) &&
		    WTERMSIG(status) == SIGTRAP && fork_itself_traps(SIGTRAP))
			skip("fork() while a handler of another fork() runs "
			    "ends the program here with the system's malloc "
			    "too");
		if (status != 0)
			fprintf(stderr, "case %d: child's status %#x\n", how,
			    (unsigned)status);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}
}

static void
t_static_fork_reset_signal(void)
{
	check_reset_signal(0);
}

/* A test of its own: where fork() itself hangs, the other one still counts. */
static void
t_static_fork_reset_signal_forks(void)
{
	check_reset_signal(1);
}

/*
 * Signals that a fault or a refused system call raises must not wait: the
 * kernel ends the process at once if they are blocked.  A sandbox may do
 * system calls for its program in a SIGSYS handler.
 */
static volatile sig_atomic_t fault_seen, fault_waited;
static int fault_sig;

static void
fault_handler(int sig)
{
	(void)sig;
	fault_seen = 1;
}

static void
raise_fault(void)
{
	fault_seen = 0;
	raise(fault_sig);
	fault_waited = !fault_seen;
}

/* the same in this program's own fork handler: the C library's doing */
static void
raise_fault_first(void)
{
	int waited = fault_waited;	/* the library's handler may be first */

	raise_fault();
	libc_defers = held_back(fault_sig, fault_seen);
	fault_waited = waited;
}

static void
t_static_fork_reset_fault(void)
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE,
#ifdef SIGSYS
	    SIGSYS,
#endif
#ifdef SIGTRAP
	    SIGTRAP,
#endif
	};
	struct sigaction sa;
	int how, status;
	size_t i;
	pid_t pid;

	free(malloc(100));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fault_handler;
	atfork_child_does = raise_fault_first;
	for (how = 0; how < 2; how++) {
		if (how == 1)
			obm_test_not_wiped();
		for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
			fault_sig = sigs[i];
			CHECK(sigaction(fault_sig, &sa, NULL) == 0);
			obm_test_on_pthread_call(
			    "pthread_mutex_init(&obm_mutexes[i].s.m)",
			    raise_fault, 0);
			pid = fork();
			CHECK(pid >= 0);
			if (pid == 0) {
				alarm(10);
				free(malloc(100));
				_exit(!fault_seen ? 2 : libc_defers ? 77 :
				    fault_waited);
			}
			obm_test_on_pthread_call(NULL, NULL, 0);
			CHECK(waitpid(pid, &status, 0) == pid);
			if (WIFEXITED(status) && WEXITSTATUS(status) == 77)
				skip(LIBC_DEFERS);
			if (status != 0)
				fprintf(stderr, "signal %d, case %d: child's "
				    "status %#x\n", fault_sig, how,
				    (unsigned)status);
			CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		}
	}
}

/* Signals that cannot be blocked in the child: the mask stays as it was. */
static void
t_static_fork_mask_fails(void)
{
	sigset_t before, after;
	int status;
	pid_t pid;

	free(malloc(100));
	CHECK(sigemptyset(&before) == 0 && sigaddset(&before, SIGUSR2) == 0);
	CHECK(sigprocmask(SIG_SETMASK, &before, NULL) == 0);
	obm_test_on_pthread_call("pthread_sigmask", NULL, 1);
	pid = fork();
	CHECK(pid >= 0);
	free(malloc(100));
	CHECK(sigprocmask(SIG_SETMASK, NULL, &after) == 0);
	CHECK(sigismember(&after, SIGUSR2) == 1);
	CHECK(sigismember(&after, SIGUSR1) == 0);
	if (pid == 0)
		_exit(failures != 0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * A child made before the threads library is ready (OBM FIX #10, #21): no
 * pthread call may be made there either.
 */
static void
t_static_fork_threads_late(void)
{
	int status;
	pid_t pid;

	free(malloc(100));
	obm_test_threads_late(1);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		free(malloc(100));
		_exit(0);
	}
	obm_test_threads_late(0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * Where nothing was cleared, the library's handler clears the random state
 * itself.  The word that tells a new child was part of that: a thread that
 * allocated meanwhile took the child for a new one, and put it in order as
 * well, under the first one's hands.  The hook runs just after the clearing,
 * when the first pool is set up anew.
 */
static atomic_int other_got_in, second_resets;

static void *
allocates_meanwhile(void *arg)
{
	wait_for(&reset_goes_on, 2000);
	obm_test_set_thread_pool(3);
	free(malloc(100));
	atomic_store(&other_got_in, 1);
	return arg;
}

static void
second_reset(void)
{
	atomic_fetch_add(&second_resets, 1);
}

static void
gives_others_time(void)
{
	obm_test_on_pthread_call("pthread_mutex_init(&arc4random_mtx)",
	    second_reset, 0);
	atomic_store(&reset_goes_on, 1);
	wait_for(&other_got_in, 2000);
}

static void
early_child_not_wiped(void)
{
	early_lost = obm_test_lost();
	if (early_lost != 0)
		return;
	thread_then_reset(allocates_meanwhile,
	    "obm_reset_pools", gives_others_time);
}

static void
t_static_fork_not_wiped_threads(void)
{
	uintptr_t a[9];
	pthread_t t, again;
	pid_t pid;
	int status, tries = 0;

	free(malloc(10));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	if (!obm_test_reservoir_wiped())
		skip("this kernel cannot clear memory in fork children, and "
		    "does not say that it can");
	/* as in static_fork_during_reset */
	CHECK(pthread_create(&again, NULL, lives_a_moment, NULL) == 0);
	CHECK(pthread_create(&t, NULL, lives_a_moment, NULL) == 0);
	CHECK(pthread_join(again, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(pthread_create(&t, NULL, takes_pool_1, NULL) == 0);
	while (!atomic_load(&pool_taken))
		usleep(1000);
	obm_test_set_thread_pool(2);
	obm_test_not_wiped();
	atfork_child_does = early_child_not_wiped;
again:
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(20);
		if (early_lost != 0)
			_exit(77);	/* the library's handler was first */
		if (atomic_load(&allocated_early))
			_exit(ALLOCATED_STATUS);
		CHECK(atomic_load(&reset_goes_on));
		pthread_join(forking_thread, NULL);
		CHECK(atomic_load(&other_got_in));
		CHECK(atomic_load(&second_resets) == 0);
		CHECK(obm_test_lost() == (uint32_t)1 << 1);
		_exit(failures != 0);
	}
	alarm(30);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFEXITED(status) && WEXITSTATUS(status) == ALLOCATED_STATUS) {
		if (++tries < ALLOCATED_TRIES)
			goto again;
		fprintf(stderr, ALLOCATED "\n");
		leave_pool_taken(SKIP_STATUS);
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
		fprintf(stderr, "the library's fork handler runs first here\n");
		leave_pool_taken(SKIP_STATUS);
	}
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	leave_pool_taken(failures != 0);
}

#ifdef HAVE_RAW_FORK
/*
 * ... and so did any allocation in a child made past libc's fork(), and any
 * fork() there: the thread that held the locks is not in the child.
 */
static void
raw_fork_locked(int fork_first)
{
	pthread_t t;
	pid_t pid, inner;
	int status;

	free(malloc(10));
	if (!obm_test_reservoir_wiped())
		skip("this kernel cannot clear memory in fork children, which "
		    "is how the library notices");
	pid = fork();			/* an ordinary one leaves no trace */
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(0);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(pthread_create(&t, NULL, takes_pool_1, &pool_taken) == 0);
	while (!atomic_load(&pool_taken))
		usleep(1000);
	pid = raw_fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(10);
		obm_test_set_thread_pool(1);
		if (!fork_first) {
			free(malloc(100));
			CHECK(obm_test_lost() == (uint32_t)1 << 1);
		}
		inner = fork();
		if (inner == 0) {
			free(malloc(100));
			_exit(0);
		}
		free(malloc(100));
		CHECK(inner > 0 && waitpid(inner, &status, 0) == inner);
		_exit(failures != 0);
	}
	alarm(20);
	CHECK(waitpid(pid, &status, 0) == pid);
	if (status != 0 && raw_fork_breaks(0)) {
		fprintf(stderr, RAW_FORK_BREAKS "\n");
		leave_pool_taken(SKIP_STATUS);
	}
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	leave_pool_taken(failures != 0);
}
#endif

#ifdef HAVE_RAW_FORK
static void
t_static_raw_fork_locked(void)
{
	raw_fork_locked(0);
}

static void
t_static_raw_fork_forks(void)
{
	raw_fork_locked(1);
}
#endif

#ifdef HAVE_RAW_FORK
/*
 * A signal that waited until such a child was put in order, and whose handler
 * makes one more child past libc's fork() and returns in both: that one, new
 * again, waited for ever for somebody else to put it in order.
 */
static volatile pid_t raw_forks_child;

static void
raw_forks(int sig)
{
	(void)sig;
	raw_forks_child = raw_fork();
	if (raw_forks_child == 0)
		alarm(10);
}

/* not raise(): musl's sends to the thread that made this child, its parent */
static void
signal_usr2(void)
{
	kill(getpid(), SIGUSR2);
}

static void
t_static_raw_fork_again(void)
{
	struct sigaction sa;
	int status;
	pid_t pid;

	free(malloc(10));
	if (!obm_test_reservoir_wiped())
		skip("this kernel cannot clear memory in fork children, which "
		    "is how the library notices");
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = raw_forks;
	CHECK(sigaction(SIGUSR2, &sa, NULL) == 0);
	raw_forks_child = -1;
	pid = raw_fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(20);
		obm_test_on_pthread_call(
		    "pthread_mutex_init(&obm_mutexes[i].s.m)", signal_usr2, 0);
		free(malloc(100));
		if (raw_forks_child == 0) {
			free(malloc(100));
			_exit(0);
		}
		CHECK(raw_forks_child > 0);
		CHECK(waitpid(raw_forks_child, &status, 0) == raw_forks_child);
		if (status != 0)
			fprintf(stderr, "the child's child: status %#x\n",
			    (unsigned)status);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		_exit(failures != 0);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	if (status != 0 && raw_fork_breaks(1))
		skip(RAW_FORK_BREAKS);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * A signal handler that makes such a child while malloc() seeds its pool's
 * random generator, and returns in both: the child went on to put the parent's
 * seed into the state that the kernel had cleared, and drew the same random
 * bytes from then on.
 */
static void
raw_forks_now(void)
{
	raw_forks_child = raw_fork();
}

static void
t_static_raw_fork_random(void)
{
	uint32_t key[10], childs[10];
	uintptr_t a[9];
	void *p, *q;
	int fd[2], status;

	p = malloc(100);
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	CHECK(pipe(fd) == 0);
	raw_forks_child = -1;
	obm_test_spoil_random(2);
	obm_test_on_pthread_call("pthread_mutex_unlock(&arc4random_mtx)",
	    raw_forks_now, 0);
	q = malloc(100);
	if (raw_forks_child == 0)
		alarm(10);
	free(p);
	free(q);
	obm_test_pool_key(key);
	if (raw_forks_child == 0)
		_exit(write(fd[1], key, sizeof(key)) != (ssize_t)sizeof(key));
	CHECK(raw_forks_child > 0);
	close(fd[1]);
	CHECK(read(fd[0], childs, sizeof(childs)) == (ssize_t)sizeof(childs));
	CHECK(waitpid(raw_forks_child, &status, 0) == raw_forks_child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	if (memcmp(childs, key, sizeof(key)) == 0)
		fprintf(stderr, "the child draws with its parent's key\n");
	CHECK(memcmp(childs, key, sizeof(key)) != 0);
}
#endif

/* End as a child did, whose message is on stderr already. */
static void
end_as(pid_t pid)
{
	int status;

	CHECK(waitpid(pid, &status, 0) == pid);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT)
		abort();
	if (WIFSIGNALED(status))
		fprintf(stderr, "the child died of signal %d\n",
		    WTERMSIG(status));
	_exit(3);
}

#ifdef MADV_DONTDUMP
/*
 * Where children must keep malloc_conceal()'s memory out of their core files
 * again, they go through that pool's records in fork(): not if something has
 * written over them.
 */
static volatile uint32_t *conceal_pool;

static void
spoil_conceal_pool(void)
{
	*conceal_pool ^= 1;
}

static void
t_static_fork_corrupt_pool(void)
{
	pid_t pid;

	CHECK(malloc_conceal(40) != NULL);
	conceal_pool = obm_test_record(14, NULL);
	obm_test_on_pthread_call("pthread_mutex_init(&obm_mutexes[i].s.m)",
	    spoil_conceal_pool, 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(0);
	end_as(pid);
}
#endif

/*
 * OBM FIX (#70): a lock that could not be taken was taken for one that was:
 * two threads then worked in one pool.  FreeBSD's pthread_mutex_lock()
 * allocates at a lock's first use, and fails without memory.
 */
static void
t_static_lock_fails(void)
{
	free(malloc(100));
	obm_test_on_pthread_call("pthread_mutex_lock(m)", NULL, 1);
	free(malloc(100));
}

static void
t_static_random_lock_fails(void)
{
	uintptr_t a[9];
	pid_t pid;

	free(malloc(100));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {			/* no pool has random bytes here */
		obm_test_on_pthread_call("pthread_mutex_lock(&arc4random_mtx)",
		    NULL, 1);
		free(malloc(100));
		_exit(0);
	}
	end_as(pid);
}

static void
lock_init_fails(const char *call)
{
	pid_t pid;

	free(malloc(100));
	obm_test_on_pthread_call(call, NULL, 1);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0)
		_exit(0);
	obm_test_on_pthread_call(NULL, NULL, 0);
	end_as(pid);
}

static void
t_static_fork_lock_init_fails(void)
{
	lock_init_fails("pthread_mutex_init(&obm_mutexes[i].s.m)");
}

#ifdef HAVE_RAW_FORK
/*
 * A child made so in a signal handler that interrupted malloc: its pool is
 * half-way through a change, and must not be set up anew under it.
 */
static void
t_static_raw_fork_in_malloc(void)
{
	pid_t pid;

	free(malloc(100));
	if (!obm_test_reservoir_wiped()) {
		fprintf(stderr, "fork() called while malloc was active: cannot "
		    "be noticed here\n");
		abort();
	}
	obm_test_set_thread_pool(1);
	obm_test_lock_pool();
	pid = raw_fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(10);
		obm_test_set_thread_pool(2);
		free(malloc(100));
		_exit(0);
	}
	end_as(pid);
}
#endif

/*
 * An allocation of the thread that is putting a new child in order (a signal
 * handler's, if signals could not be blocked) is stopped: it would wait for
 * its own thread, for ever.
 */
static void
allocates(void)
{
	free(malloc(100));
}

static void
allocates_at_reset(void)
{
	obm_test_on_pthread_call("pthread_mutex_init(&obm_mutexes[i].s.m)",
	    allocates, 0);
}

static void
t_static_fork_settle_reentry(void)
{
	pid_t pid;

	free(malloc(100));
	if (!obm_test_reservoir_wiped()) {
		fprintf(stderr, "recursive call: cannot happen here\n");
		abort();	/* only the fork handler does it, as expected */
	}
	obm_test_on_pthread_call("pthread_sigmask", allocates_at_reset, 1);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(10);
		free(malloc(100));
		_exit(0);
	}
	obm_test_on_pthread_call(NULL, NULL, 0);
	end_as(pid);
}

/*
 * An error in the random generator must end the program too, not a thread
 * with a cancellation request pending (cancel_during_error).
 */
static void *
cancelled_bad_random(void *arg)
{
	int i;

	free(malloc(1));
	pthread_cancel(pthread_self());	/* pending: deferred */
	obm_test_spoil_random(1);
	for (i = 0; i < 100; i++)
		spoil_sink = malloc(16);
	return arg;
}

static void
t_static_cancel_in_random(void)
{
	pthread_t t;

	free(malloc(1));
	CHECK(pthread_create(&t, NULL, cancelled_bad_random, NULL) == 0);
	pthread_join(t, NULL);
	fprintf(stderr, "the program goes on\n");
}

static void
t_static_fork_random_init_fails(void)
{
	uintptr_t a[9];

	free(malloc(100));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	lock_init_fails("pthread_mutex_init(&arc4random_mtx)");
}

/*
 * OBM FIX (#71): a signal handler that allocates while this thread is in the
 * process-wide generator, which takes a lock too, waited for that lock for
 * ever, instead of the "recursive call" of the pools' locks.
 */
static unsigned other_pool[2];

static void
allocates_elsewhere(void)
{
	obm_test_set_thread_pool(other_pool[1]);
	free(malloc(100));		/* needs a seed as well */
}

static void
t_static_random_reentry(void)
{
	uintptr_t a[9];
	int i, n, mine;
	pid_t pid;

	free(malloc(100));
	obm_test_sealed_areas(a);
	if (a[7] == 0)
		skip("the C library's arc4random is used");
	alarm(20);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(5);
		/* not this thread's: GNU/Hurd's alarm() allocates */
		mine = obm_test_thread_pool();
		for (n = 0, i = 1; n < 2; i++)
			if (i != mine)
				other_pool[n++] = i;
		obm_test_set_thread_pool(other_pool[0]);
		obm_test_on_pthread_call(
		    "pthread_mutex_unlock(&arc4random_mtx)",
		    allocates_elsewhere, 0);
		free(malloc(100));
		_exit(0);
	}
	end_as(pid);
}

/*
 * Diagnostics are "prog(pid) in function(): message", written without
 * allocating (the error path runs with a pool lock held).  %PROG% and
 * %PID% in the table's message are replaced by the runner.
 */
static void
t_message_format(void)
{
	void *p = malloc(32);

	free(p);
	free(p);
}

/* An unknown option letter is reported, not fatal. */
static void
t_unknown_option(void)
{
	free(malloc(10));
}

static void
t_reallocarray(void)
{
	unsigned char *p = reallocarray(NULL, 10, 10), *q;

	CHECK(p != NULL);
	fill(p, 100, 3);
	p = reallocarray(p, 1000, 10);
	CHECK(p != NULL && check_fill(p, 100, 3));
	errno = 0;
	q = reallocarray(p, SIZE_MAX / 2, 3);
	CHECK(q == NULL && errno == ENOMEM);
	/* (2^62 + 1) * 4 wraps around to 4 on 64-bit: must not "succeed" */
	errno = 0;
	q = reallocarray(p, ((size_t)1 << (sizeof(size_t) * 8 - 2)) + 1, 4);
	CHECK(q == NULL && errno == ENOMEM);
	CHECK(check_fill(p, 100, 3));		/* left untouched */
	free(p);
}

/* memalign accepts any alignment, as glibc's does: rounded up to 2^n. */
static void
t_legacy_aligned(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	char *p;

	p = memalign(64, 100);
	CHECK(p != NULL && ((uintptr_t)p & 63) == 0);
	memset(p, 1, 100);
	free(p);
	p = memalign(48, 10);
	CHECK(p != NULL && ((uintptr_t)p & 63) == 0);
	free(p);
	p = memalign(1, 10);
	CHECK(p != NULL && ((uintptr_t)p & (sizeof(void *) - 1)) == 0);
	free(p);
	p = valloc(10);
	CHECK(p != NULL && ((uintptr_t)p & (pg - 1)) == 0);
	memset(p, 1, 10);
	free(p);
	p = pvalloc(10);
	CHECK(p != NULL && ((uintptr_t)p & (pg - 1)) == 0);
	CHECK(malloc_usable_size(p) >= pg);
	memset(p, 1, pg);
	free(p);
	/* rounded up to whole pages (visible with canaries, 'C') */
	p = pvalloc(pg + 1);
	CHECK(p != NULL && ((uintptr_t)p & (pg - 1)) == 0);
	CHECK(malloc_usable_size(p) >= 2 * pg);
	memset(p, 1, 2 * pg);
	free(p);
	errno = 0;
	CHECK(memalign((size_t)1 << (sizeof(size_t) * 8 - 1), 10) == NULL);
	CHECK(errno == EINVAL || errno == ENOMEM);
}

/* C23 free_sized() and free_aligned_sized(). */
static void
t_free_sized(void)
{
	free_sized(NULL, 10);
	free_sized(malloc(100), 100);
	free_sized(malloc(100000), 100000);
	free_sized(calloc(10, 10), 100);
	free_aligned_sized(aligned_alloc(64, 128), 64, 128);
	free_aligned_sized(aligned_alloc(8192, 100), 8192, 100);
	free_aligned_sized(NULL, 64, 10);
}

/* A size bigger than the block is a bug in the caller: abort. */
static void
t_free_sized_too_big(void)
{
	free_sized(malloc(100), 5000);
}

static void
t_free_sized_too_big_large(void)
{
	free_sized(malloc(100000), 300000);
}

static void
t_free_aligned_sized_misaligned(void)
{
	char *p = aligned_alloc(16, 32);

	/* a 32-byte chunk at a 16-byte boundary that is not 4096-aligned */
	if (((uintptr_t)p & 4095) == 0)
		p = aligned_alloc(16, 32);
	free_aligned_sized(p, 4096, 32);
}

/* ------------------------- cases found by looking at what no test reached */

/*
 * What the tests below do had no test until 2026-12-31, when it was measured
 * which lines of the library the tests run.  The library did all of it right.
 */
static volatile size_t too_big = SIZE_MAX - 10;	/* rounded up, it is small */

/* Runs f in a child; what it wrote to stderr goes to out.  Its status. */
static int
in_child(void (*f)(void), char *out, size_t outsz)
{
	size_t len = 0;
	ssize_t n;
	int fds[2], status;
	pid_t pid;

	CHECK(pipe(fds) == 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		alarm(20);
		dup2(fds[1], STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		f();
		_exit(0);
	}
	close(fds[1]);
	while (len < outsz - 1 &&
	    (n = read(fds[0], out + len, outsz - 1 - len)) != 0) {
		if (n < 0 && errno != EINTR)
			break;
		if (n > 0)
			len += (size_t)n;
	}
	out[len] = '\0';
	close(fds[0]);
	CHECK(waitpid(pid, &status, 0) == pid);
	return status;
}

/* Afterwards the pool must be usable: not locked, nor taken for in use. */
static void
t_calloc_conceal_overflow(void)
{
	unsigned char *p;

	errno = 0;
	CHECK(calloc_conceal(times_16_is_96, 16) == NULL && errno == ENOMEM);
	errno = 0;
	CHECK(calloc_conceal(16, times_16_is_96) == NULL && errno == ENOMEM);
	p = calloc_conceal(10, 10);
	CHECK(p != NULL && p[0] == 0 && p[99] == 0);
	free(p);
}

/* An old size that no block can have: EINVAL, as OpenBSD's man page says. */
static void
t_recallocarray_old_overflow(void)
{
	unsigned char *p = malloc(100);

	CHECK(p != NULL);
	fill(p, 100, 4);
	errno = 0;
	CHECK(recallocarray(p, times_16_is_96, 10, 16) == NULL &&
	    errno == EINVAL);
	CHECK(check_fill(p, 100, 4));
	p = recallocarray(p, 100, 200, 1);
	CHECK(p != NULL && check_fill(p, 100, 4) && p[100] == 0);
	free(p);
}

/* As recallocarray_too_big and _too_small, for a small block. */
static void
t_recallocarray_small_too_big(void)
{
	stale_sink = recallocarray(malloc(100), 1000, 10, 1);
}

static void
t_recallocarray_small_too_small(void)
{
	stale_sink = recallocarray(malloc(100), 50, 200, 1);
}

/*
 * free_large_interior is about another page than the block's first one, which
 * is no block's at all.  Here the block is found, and must not be freed.
 */
static void
t_free_large_first_page(void)
{
	char *p = malloc(scaled(100000));

	free(p + 16);
}

static void
t_usable_size_large_first_page(void)
{
	char *p = malloc(scaled(100000));

	(void)malloc_usable_size(p + 16);
}

/* ... and in a block that was moved towards the end of its page */
static void
t_usable_size_moved_interior(void)
{
	char *p = malloc((size_t)sysconf(_SC_PAGESIZE) * 3 / 4);

	(void)malloc_usable_size(p - 16);
}

/* realloc() to a size that cannot be had leaves the old block as it was. */
static void
t_realloc_huge(void)
{
	size_t sizes[] = { 100, scaled(3000), scaled(100000) };
	size_t huge[] = { SIZE_MAX, too_big,
	    SIZE_MAX - (size_t)sysconf(_SC_PAGESIZE), SIZE_MAX / 2 };
	size_t i, j;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
		for (j = 0; j < sizeof(huge) / sizeof(huge[0]); j++) {
			unsigned char *p = malloc(sizes[i]);

			CHECK(p != NULL);
			fill(p, sizes[i], 3);
			errno = 0;
			CHECK(realloc(p, huge[j]) == NULL && errno == ENOMEM);
			CHECK(check_fill(p, sizes[i], 3));
			free(p);
		}
}

static void
t_aligned_huge(void)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE), al;
	void *p = &p;

	for (al = 64; al <= 4 * pg; al *= 4) {
		errno = 0;
		CHECK(aligned_alloc(al, too_big) == NULL && errno == ENOMEM);
		errno = 0;	/* which posix_memalign() does not set */
		CHECK(posix_memalign(&p, al, too_big) == ENOMEM);
		CHECK(errno == 0 && p == &p);
	}
}

/* An alignment above every power of two: a loop looks for one. */
static void
t_legacy_aligned_huge(void)
{
	alarm(10);
	errno = 0;
	CHECK(memalign(too_big, 10) == NULL && errno == EINVAL);
	errno = 0;
	CHECK(memalign(64, too_big) == NULL && errno == ENOMEM);
	errno = 0;
	CHECK(valloc(too_big) == NULL && errno == ENOMEM);
	errno = 0;
	CHECK(pvalloc(too_big) == NULL && errno == ENOMEM);
}

/* The option X, for every function that can run out of memory. */
static void x_malloc(void) { stale_sink = malloc(too_big); }
static void x_conceal(void) { stale_sink = malloc_conceal(too_big); }
static void x_calloc(void) { stale_sink = calloc(too_big, 3); }
static void x_calloc_conceal(void) { stale_sink = calloc_conceal(too_big, 3); }
static void x_realloc(void) { stale_sink = realloc(malloc(10), too_big); }
static void x_reallocarray(void)
{ stale_sink = reallocarray(malloc(10), too_big, 3); }
static void x_recallocarray(void)
{ stale_sink = recallocarray(malloc(10), 1, too_big, 10); }
static void x_aligned_alloc(void) { stale_sink = aligned_alloc(64, too_big); }
static void x_posix_memalign(void)
{ void *p; (void)!posix_memalign(&p, 64, too_big); }
static void x_memalign(void) { stale_sink = memalign(64, too_big); }
static void x_valloc(void) { stale_sink = valloc(too_big); }
static void x_pvalloc(void) { stale_sink = pvalloc(too_big); }

/*
 * asks_first: Darwin's libmalloc, through which a program's calls come unless
 * the library is linked in, refuses a size within two pages of SIZE_MAX itself.
 * The library never hears of it, so these ask for a little less there.
 */
static void
t_xmalloc_every_way(void)
{
	static const struct {
		const char *name;
		void (*f)(void);
		int asks_first;
	} ways[] = {
		{ "malloc", x_malloc, 1 }, { "malloc_conceal", x_conceal, 0 },
		{ "calloc", x_calloc, 0 },
		{ "calloc_conceal", x_calloc_conceal, 0 },
		{ "realloc", x_realloc, 1 },
		{ "reallocarray", x_reallocarray, 0 },
		{ "recallocarray", x_recallocarray, 0 },
		{ "aligned_alloc", x_aligned_alloc, 0 },
		{ "posix_memalign", x_posix_memalign, 1 },
		{ "memalign", x_memalign, 0 }, { "valloc", x_valloc, 1 },
		{ "pvalloc", x_pvalloc, 0 },
	};
	const size_t biggest = too_big;
	char out[512];
	size_t i;
	int st, failures = 0;

	for (i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
		too_big = biggest;
#ifdef __APPLE__
		if (ways[i].asks_first && getenv("OBM_TEST_STATIC") == NULL)
			too_big = SIZE_MAX - 2 * (size_t)sysconf(_SC_PAGESIZE);
#endif
		st = in_child(ways[i].f, out, sizeof(out));
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGABRT ||
		    strstr(out, "out of memory") == NULL) {
			fprintf(stderr, "%s: status %#x, \"%s\"\n",
			    ways[i].name, (unsigned)st, out);
			failures++;
		}
	}
	too_big = biggest;
	CHECK(failures == 0);
}

/*
 * fork() in a signal handler that interrupted malloc: the child would go on
 * in the middle of the change, so it is refused.  The hook makes sure that
 * the signal comes at such a moment.
 */
static volatile sig_atomic_t prepared;

static void
notes_prepare(void)
{
	prepared = 1;
}

static void
forks(int sig)
{
	(void)sig;
	if (fork() == 0)
		_exit(0);
}

static void
fork_in_malloc(void)
{
	/* run before the library's own handler, which was there first */
	CHECK(pthread_atfork(notes_prepare, NULL, NULL) == 0);
	CHECK(signal(SIGUSR1, forks) != SIG_ERR);
	free(malloc(100));
	obm_test_lock_pool();
	raise(SIGUSR1);
	_exit(prepared ? 3 : SKIP_STATUS);
}

static void
t_static_fork_in_malloc(void)
{
	char out[512];
	int st = in_child(fork_in_malloc, out, sizeof(out));

	if (WIFEXITED(st) && WEXITSTATUS(st) == SKIP_STATUS)
		skip("the C library runs no fork handlers for a fork() in a "
		    "signal handler");
	if (!WIFSIGNALED(st))
		fprintf(stderr, "status %#x, \"%s\"\n", (unsigned)st, out);
	CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
	CHECK(strstr(out, "fork() called while malloc was active") != NULL);
}

/*
 * realloc(p, 0) behaves as on OpenBSD: p is freed and a fresh zero-size
 * object (inaccessible, unique) is returned.
 */
static void
t_realloc_zero(void)
{
	char *p = malloc(100), *q;

	q = realloc(p, 0);
	CHECK(q != NULL);
	CHECK(malloc_usable_size(q) == 0);
	free(q);
}

/* libc's own allocations go through the replacement too. */
static void
t_libc_uses_us(void)
{
	char *s = strdup("hello, world"), *line = NULL;
	size_t cap = 0;
	FILE *f;

	CHECK(s != NULL && malloc_usable_size(s) >= 13);
	free(s);
	f = fopen("/dev/null", "r");
	CHECK(f != NULL);
	CHECK(getline(&line, &cap, f) == -1);
	CHECK(line == NULL || malloc_usable_size(line) >= 1);
	free(line);
	fclose(f);
}

#ifdef MALLOC_PTR_IN_USE_RANGE_TYPE
/*
 * Where the C library's malloc is a set of zones (Darwin's libmalloc),
 * the library is the default zone, the first in the list: that is what
 * makes libc's own allocations (strdup, getline, stdio) its.
 */
static void
t_zone_default(void)
{
	vm_address_t *zones = NULL;
	unsigned int n = 0;
	char *s = strdup("zone");
	malloc_zone_t *z;

	CHECK(s != NULL);
	z = malloc_zone_from_ptr(s);
	CHECK(z != NULL && z->zone_name != NULL &&
	    strcmp(z->zone_name, "obsdmalloc") == 0);
	CHECK(malloc_get_all_zones(mach_task_self(), NULL, &zones, &n) ==
	    KERN_SUCCESS && n > 0);
	CHECK((malloc_zone_t *)zones[0] == z);
	free(s);
}

/*
 * A block of another zone (one made before the library's, or by the
 * program) must still go back to that zone: the library's size() answers
 * 0 for every pointer that is not in its pools, never aborts.  And a
 * program linked with the library calls its free() and realloc()
 * directly, not through libmalloc: those must send such a block back too.
 */
static void
t_zone_foreign(void)
{
	malloc_zone_t *other = malloc_create_zone(0, 0);
	char *p, *q, *page;
	int x = 0;

	CHECK(other != NULL);
	p = malloc_zone_malloc(other, 100);
	CHECK(p != NULL && malloc_zone_from_ptr(p) == other);
	CHECK(malloc_size(p) >= 100);
	/* the library's own functions, called directly, must not abort */
	CHECK(malloc_usable_size(p) == malloc_size(p));
	memset(p, 'a', 100);
	q = realloc(p, 5000);
	CHECK(q != NULL && malloc_zone_from_ptr(q) == other && q[99] == 'a');
	free(q);
	/* not allocated at all: no zone claims them */
	CHECK(malloc_size(&x) == 0);
	page = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	CHECK(page != MAP_FAILED);
	CHECK(malloc_size(page) == 0 && malloc_size(page + 4096) == 0);
	munmap(page, 1 << 16);
	malloc_destroy_zone(other);
}

/*
 * malloc_size() is what malloc_usable_size() reports, but never 0 for a
 * block of the library's own: libmalloc takes 0 to mean "not this zone's",
 * and free(malloc(0)) would then go astray.
 */
static void
t_zone_malloc_size(void)
{
	static const size_t sizes[] = { 0, 1, 15, 16, 17, 100, 1000, 2048,
	    5000, 8192, 20000, 100000, 1000000 };
	size_t i, u;
	void *p;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		p = malloc(sizes[i]);
		CHECK(p != NULL);
		u = malloc_usable_size(p);
		CHECK(u >= sizes[i]);
		CHECK(malloc_size(p) == (u ? u : 1));
		CHECK(malloc_good_size(sizes[i]) >= sizes[i]);
		free(p);
	}
}
#endif /* MALLOC_PTR_IN_USE_RANGE_TYPE */

/* ... so a double free of libc-allocated memory is caught as well. */
static void
t_libc_double_free(void)
{
	char *s = strdup("hello");

	free(s);
	free(s);
}

/* Thousands of short-lived threads, each allocating. */
static void *
short_lived(void *arg)
{
	void *p = malloc(1 + (size_t)(uintptr_t)arg % 5000);

	CHECK(p != NULL);
	memset(p, 1, 1 + (size_t)(uintptr_t)arg % 5000);
	free(p);
	return malloc(10);
}

static void
t_short_lived_threads(void)
{
	int i, j;

	for (i = 0; i < 100; i++) {
		pthread_t t[20];

		for (j = 0; j < 20; j++)
			CHECK(pthread_create(&t[j], NULL, short_lived,
			    (void *)(uintptr_t)(i * 20 + j)) == 0);
		for (j = 0; j < 20; j++) {
			void *r;

			pthread_join(t[j], &r);
			free(r);	/* freed by another thread */
		}
	}
}

/* Thread-specific data destructors free at thread exit. */
static pthread_key_t tsd_key;

static void
tsd_free(void *p)
{
	free(p);
}

static void *
tsd_thread(void *arg)
{
	(void)arg;
	pthread_setspecific(tsd_key, malloc(1000));
	return NULL;
}

static void
t_tsd_destructors(void)
{
	int i;

	CHECK(pthread_key_create(&tsd_key, tsd_free) == 0);
	for (i = 0; i < 200; i++) {
		pthread_t t;

		CHECK(pthread_create(&t, NULL, tsd_thread, NULL) == 0);
		pthread_join(t, NULL);
	}
}

/* The usual pool count unless '+'/'-' change it. */
static void
t_options_many_pools(void)
{
	t_threads_stress();
}

/* -------------------------------------------------------------- table */

enum expect { E_OK, E_ABORT, E_SEGV };

struct test {
	const char	*name;
	void		(*fn)(void);
	const char	*env;		/* "NAME=value" or NULL */
	enum expect	 expect;
	const char	*msg;		/* required in stderr for E_ABORT */
	/*
	 * Option letters the test's expectation cannot hold under (it
	 * checks a default): with any of them in OBM_TEST_OPTIONS, it is
	 * skipped.  NULL: it holds under any options.
	 */
	const char	*assumes_off;
};

#define OPT(o)	"OBSDMALLOC_OPTIONS=" o

/*
 * free() of memory that is in no malloc zone (Darwin's libmalloc) does not
 * reach the library: libmalloc finds no zone for the pointer and aborts
 * by itself, with its report in the system log, not on stderr.  So there
 * only the abort is checked.
 */
#ifdef MALLOC_PTR_IN_USE_RANGE_TYPE
#define NOT_HEAP(msg)	NULL
#else
#define NOT_HEAP(msg)	msg
#endif

/* OBM_TEST_OPTIONS, read by main() */
static char base_opts[64];

static const struct test tests[] = {
	{ "small_sizes",	t_small_sizes,		NULL,	E_OK, NULL },
	{ "small_sizes_S",	t_small_sizes,		OPT("S"), E_OK, NULL },
	{ "large_sizes",	t_large_sizes,		NULL,	E_OK, NULL },
	{ "bigcache_1_slot",	t_bigcache_tiny,	OPT("<<<<<<"), E_OK, NULL },
	{ "bigcache_2_slots",	t_bigcache_tiny,	OPT("<<<<<"), E_OK, NULL },
	{ "bigcache_4_slots",	t_bigcache_tiny,	OPT("<<<<"), E_OK, NULL },
	{ "bigcache_off",	t_bigcache_tiny,	OPT("<<<<<<<"), E_OK, NULL },
	{ "large_sizes_GJ",	t_large_sizes,		OPT("GJ"), E_OK, NULL },
	{ "many_live",		t_many_live,		NULL,	E_OK, NULL },
	{ "many_live_C",	t_many_live,		OPT("C"), E_OK, NULL },
	{ "chunk_choice_random", t_chunk_choice_random,	NULL,	E_OK, NULL },
	{ "malloc0_unique",	t_malloc0_unique,	NULL,	E_OK, NULL },
	{ "malloc0_faults",	t_malloc0_faults,	NULL,	E_SEGV, NULL },
	{ "malloc_huge_enomem",	t_malloc_huge_enomem,	NULL,	E_OK, NULL },
	{ "free_null",		t_free_null,		NULL,	E_OK, NULL },
	{ "errno_preserved",	t_errno_preserved,	NULL,	E_OK, NULL },
	{ "errno_in_thread",	t_errno_in_thread,	NULL,	E_OK, NULL },
	{ "calloc_zeroed",	t_calloc_zeroed,	NULL,	E_OK, NULL },
	{ "calloc_zeroed_J",	t_calloc_zeroed,	OPT("JJ"), E_OK, NULL },
	{ "calloc_overflow",	t_calloc_overflow,	NULL,	E_OK, NULL },
	{ "calloc_conceal_overflow", t_calloc_conceal_overflow, NULL, E_OK,
	    NULL },
	{ "realloc_preserves",	t_realloc_preserves,	NULL,	E_OK, NULL },
	{ "realloc_preserves_C", t_realloc_preserves,	OPT("C"), E_OK, NULL },
	{ "realloc_preserves_G", t_realloc_preserves,	OPT("G"), E_OK, NULL },
	{ "realloc_preserves_R", t_realloc_preserves,	OPT("R"), E_OK, NULL },
	{ "realloc_null",	t_realloc_null,		NULL,	E_OK, NULL },
	{ "realloc_huge",	t_realloc_huge,		NULL,	E_OK, NULL },
	{ "realloc_huge_G",	t_realloc_huge,		OPT("G"), E_OK, NULL },
	/* G: the guard page is where these need free space or their own page */
	{ "realloc_no_clobber",	t_realloc_no_clobber,	NULL,	E_OK, NULL, "G" },
	{ "realloc_in_place",	t_realloc_grows_in_place, NULL,	E_OK, NULL, "G" },
	{ "memalign",		t_memalign,		NULL,	E_OK, NULL },
	{ "memalign_invalid",	t_memalign_invalid,	NULL,	E_OK, NULL },
	{ "aligned_alloc",	t_aligned_alloc,	NULL,	E_OK, NULL },
	{ "aligned_alloc_C",	t_aligned_alloc,	OPT("C"), E_OK, NULL },
	{ "aligned_huge",	t_aligned_huge,		NULL,	E_OK, NULL },
	{ "aligned_huge_G",	t_aligned_huge,		OPT("G"), E_OK, NULL },
	{ "signal_reentry",	t_signal_reentry,	NULL,	E_ABORT,
	    "recursive call" },
	{ "recallocarray",	t_recallocarray,	NULL,	E_OK, NULL },
	{ "recallocarray_memalign", t_recallocarray_memalign, NULL, E_OK, NULL },
	{ "recallocarray_memalign_C", t_recallocarray_memalign, OPT("C"),
	    E_OK, NULL },
	{ "recallocarray_memalign_G", t_recallocarray_memalign, OPT("G"),
	    E_OK, NULL },
	{ "recallocarray_aligned_zero", t_recallocarray_aligned_zero, NULL,
	    E_OK, NULL },
	{ "recallocarray_aligned_zero_C", t_recallocarray_aligned_zero,
	    OPT("C"), E_OK, NULL },
	{ "recallocarray_after_shrink", t_recallocarray_after_shrink, NULL,
	    E_OK, NULL },
	{ "recallocarray_after_shrink_F", t_recallocarray_after_shrink,
	    OPT("F"), E_OK, NULL },
	{ "recallocarray_after_shrink_G", t_recallocarray_after_shrink,
	    OPT("G"), E_OK, NULL },
	{ "memalign_canary_exact", t_memalign_canary_exact, OPT("C"),
	    E_OK, NULL },
	{ "memalign_canary_overflow", t_memalign_canary_overflow, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "recallocarray_too_big", t_recallocarray_oldsize_too_big, NULL,
	    E_ABORT, "recorded size" },
	{ "recallocarray_too_small", t_recallocarray_oldsize_too_small, NULL,
	    E_ABORT, "inconsistent" },
	{ "recallocarray_too_small_G", t_recallocarray_oldsize_too_small_guard,
	    OPT("G"), E_ABORT, "inconsistent" },
	{ "recallocarray_old_overflow", t_recallocarray_old_overflow, NULL,
	    E_OK, NULL },
	/* C: then the message is "recorded size", and too small is noticed */
	{ "recallocarray_small_too_big", t_recallocarray_small_too_big, NULL,
	    E_ABORT, "chunk size", "C" },
	{ "recallocarray_small_too_big_C", t_recallocarray_small_too_big,
	    OPT("C"), E_ABORT, "recorded size 100 != 1000" },
	{ "recallocarray_small_too_small_C", t_recallocarray_small_too_small,
	    OPT("C"), E_ABORT, "recorded size 100 != 50" },
	{ "freezero",		t_freezero,		NULL,	E_OK, NULL },
	{ "freezero_C",		t_freezero,		OPT("C"), E_OK, NULL },
	{ "conceal",		t_conceal,		NULL,	E_OK, NULL },
	{ "usable_size",	t_usable_size,		NULL,	E_OK, NULL },
	{ "usable_realloc",	t_usable_survives_realloc, NULL, E_OK, NULL },
	{ "usable_realloc_R",	t_usable_survives_realloc, OPT("R"), E_OK, NULL },
	{ "usable_realloc_G",	t_usable_survives_realloc, OPT("G"), E_OK, NULL },
	{ "usable_realloc_C",	t_usable_survives_realloc, OPT("C"), E_OK, NULL },
	{ "usable_size_G",	t_usable_size,		OPT("G"), E_OK, NULL },
	{ "usable_size_C",	t_usable_size_canaries,	OPT("C"), E_OK, NULL },
	{ "usable_size_aligned", t_usable_size_aligned,	NULL,	E_OK, NULL },
	{ "usable_size_bogus",	t_usable_size_bogus,	NULL,	E_ABORT,
	    "modified chunk-pointer" },
	{ "usable_size_large_first_page", t_usable_size_large_first_page, NULL,
	    E_ABORT, "malloc_usable_size(): bogus pointer" },
	{ "usable_size_moved_interior", t_usable_size_moved_interior, NULL,
	    E_ABORT, "malloc_usable_size(): bogus moved pointer" },
	{ "double_free_F",	t_double_free_F,	OPT("F"), E_ABORT,
	    "double free" },
	{ "double_free_default", t_double_free_default,	NULL,	E_ABORT,
	    "double free" },
	{ "double_free_C",	t_double_free_canary,	OPT("C"), E_ABORT,
	    "in free(): double free 0x" },
	{ "double_free_immediate", t_double_free_immediate, NULL, E_OK, NULL },
	{ "realloc_after_free",	t_realloc_after_free,	NULL,	E_ABORT,
	    "realloc of freed pointer" },
	{ "realloc_after_free_F", t_realloc_after_free,	OPT("F"), E_ABORT,
	    "realloc of freed pointer" },
	{ "freezero_after_free", t_freezero_after_free,	NULL,	E_ABORT,
	    "double free" },
	{ "recallocarray_after_free", t_recallocarray_after_free, NULL,
	    E_ABORT, "double free" },
#if defined(HAVE_NOT_DUMPED) || defined(HAVE_CORE_FILE)
	{ "conceal_nodump",	t_conceal_nodump,	NULL,	E_OK, NULL },
#endif
	{ "free_interior_chunk", t_free_interior_chunk,	NULL,	E_ABORT,
	    "modified chunk-pointer" },
	{ "free_misaligned_chunk", t_free_misaligned_chunk, NULL, E_ABORT,
	    "modified chunk-pointer" },
	{ "free_stack",		t_free_stack,		NULL,	E_ABORT,
	    NOT_HEAP("bogus pointer") },
	{ "free_page0",		t_free_page0,		NULL,	E_ABORT,
	    NOT_HEAP("bogus pointer") },
	{ "free_large_interior", t_free_large_interior,	NULL,	E_ABORT,
	    "bogus pointer" },
	{ "free_large_first_page", t_free_large_first_page, NULL, E_ABORT,
	    "bogus pointer" },
	{ "free_moved_interior", t_free_moved_interior,	NULL,	E_ABORT,
	    "bogus" },
	{ "free_mmap_pointer",	t_free_mmap_pointer,	NULL,	E_ABORT,
	    NOT_HEAP("bogus pointer") },
	{ "alloc_after_destructor", t_alloc_after_destructor, NULL, E_OK, NULL },
	{ "exit_while_busy",	t_exit_while_busy,	NULL,	E_OK, NULL },
	{ "usable_size_freed",	t_usable_size_freed,	NULL,	E_ABORT,
	    "already freed" },
	{ "overflow_canary",	t_overflow_canary,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "canary_copy_small",	t_canary_copy_small,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "canary_copy_large",	t_canary_copy_large,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "canary_uniform_overwrite", t_canary_uniform_overwrite, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "overflow_canary_large", t_overflow_canary_large, OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "freezero_short",	t_freezero_short,	OPT("C"), E_ABORT,
	    "recorded size" },
	{ "uaf_write",		t_uaf_write,		OPT("F"), E_ABORT,
	    "write to free mem" },
	{ "uaf_large_read_U",	t_uaf_large_read_U,	OPT("U"), E_SEGV, NULL },
	/* about M: asked for, whatever the default (off on GNU/Hurd, NetBSD) */
	{ "mmap_scattered",	t_mmap_scattered,	OPT("M"), E_OK, NULL },
	{ "uaf_big_read_U",	t_uaf_big_read_U,	OPT("U"), E_SEGV, NULL },
	{ "guard_page",		t_guard_page,		OPT("G"), E_SEGV, NULL },
	{ "guard_closed_in_cache", t_guard_closed_in_cache, OPT("G"), E_OK,
	    NULL },
	{ "guard_after_reuse",	t_guard_after_reuse,	OPT("G"), E_OK, NULL },
	{ "guard_after_reuse_GU", t_guard_after_reuse,	OPT("GU"), E_OK, NULL },
	{ "guard_after_reuse_GUJ", t_guard_after_reuse,	OPT("GUJ"), E_OK,
	    NULL },
	{ "guard_shrink_cleared", t_guard_shrink_cleared, OPT("G"), E_OK,
	    NULL },
	{ "reuse_all_junk_UJ",	t_reuse_all_junk,	OPT("UJ"), E_OK, NULL,
	    "C" },
	{ "reuse_all_junk_GUJ",	t_reuse_all_junk,	OPT("GUJ"), E_OK, NULL,
	    "C" },
	/* SU: freed pages are closed or gone, so the write itself faults */
	{ "uaf_write_JJ",	t_uaf_write_JJ,		OPT("JJ"), E_ABORT,
	    "write to free mem", "SUF" },
	{ "xmalloc_env",	t_xmalloc,		OPT("X"), E_ABORT,
	    "out of memory" },
	{ "xmalloc_every_way",	t_xmalloc_every_way,	OPT("X"), E_OK, NULL },
	{ "legacy_env_ignored",	t_legacy_env_ignored,	"MALLOC_OPTIONS=X",
	    E_OK, NULL },
	{ "threads_stress",	t_threads_stress,	NULL,	E_OK, NULL },
	{ "threads_stress_CJG",	t_threads_stress,	OPT("CJG"), E_OK, NULL },
	{ "threads_stress_F",	t_threads_stress,	OPT("F"), E_OK, NULL },
	{ "threads_cross_free",	t_threads_cross_free,	NULL,	E_OK, NULL },
	{ "fork_threads",	t_fork_threads,		NULL,	E_OK, NULL },
	{ "fork_libc_random",	t_fork_libc_random,	NULL,	E_OK, NULL },
	{ "fork_libc_random_nofile", t_fork_libc_random_nofile, NULL, E_OK,
	    NULL },
	{ "message_format",	t_message_format,	NULL,	E_ABORT,
	    "%PROG%(%PID%) in free(): double free 0x" },
	{ "unknown_option",	t_unknown_option,	OPT("Z"), E_OK,
	    "unknown option 'Z'" },
	{ "reallocarray",	t_reallocarray,		NULL,	E_OK, NULL },
	{ "legacy_aligned",	t_legacy_aligned,	NULL,	E_OK, NULL },
	/* with canaries, usable size is the request: pvalloc must round */
	{ "legacy_aligned_C",	t_legacy_aligned,	OPT("C"), E_OK, NULL },
	{ "legacy_aligned_huge", t_legacy_aligned_huge,	NULL,	E_OK, NULL },
	{ "free_sized",		t_free_sized,		NULL,	E_OK, NULL },
	{ "free_sized_C",	t_free_sized,		OPT("C"), E_OK, NULL },
	/* C: then the message is "recorded size" (free_sized_too_big_C) */
	{ "free_sized_too_big",	t_free_sized_too_big,	NULL,	E_ABORT,
	    "chunk size", "C" },
	{ "free_sized_too_big_C", t_free_sized_too_big,	OPT("C"), E_ABORT,
	    "recorded size" },
	{ "free_sized_too_big_large", t_free_sized_too_big_large, NULL,
	    E_ABORT, "recorded size" },
	{ "free_aligned_misaligned", t_free_aligned_sized_misaligned, NULL,
	    E_ABORT, "not aligned" },
	{ "realloc_zero",	t_realloc_zero,		NULL,	E_OK, NULL },
	{ "libc_uses_us",	t_libc_uses_us,		NULL,	E_OK, NULL },
#ifdef MALLOC_PTR_IN_USE_RANGE_TYPE
	{ "zone_default",	t_zone_default,		NULL,	E_OK, NULL },
	{ "zone_foreign",	t_zone_foreign,		NULL,	E_OK, NULL },
	{ "zone_malloc_size",	t_zone_malloc_size,	NULL,	E_OK, NULL },
#endif
	{ "libc_double_free",	t_libc_double_free,	NULL,	E_ABORT,
	    "double free" },
	{ "short_lived_threads", t_short_lived_threads,	NULL,	E_OK, NULL },
	{ "tsd_destructors",	t_tsd_destructors,	NULL,	E_OK, NULL },
	{ "realloc_hint_no_leak", t_realloc_hint_no_leak, OPT("<<<<<<<"),
	    E_OK, NULL },
	{ "fork_handlers_allocate", t_fork_handlers_allocate, NULL, E_OK, NULL },
	{ "fork_handler_forks",	t_fork_handler_forks,	NULL,	E_OK, NULL },
	{ "fork_in_fork_handler", t_fork_in_fork_handler, NULL,	E_OK, NULL },
	{ "fork_handlers_signals", t_fork_handlers_signals, NULL, E_OK, NULL },
	{ "static_fork_early_threads", t_static_fork_early_threads, NULL, E_OK,
	    NULL },
	{ "static_fork_wait_no_sleep", t_static_fork_wait_no_sleep, NULL, E_OK,
	    NULL },
	{ "static_fork_early_pool", t_static_fork_early_pool, NULL, E_OK,
	    NULL },
	{ "static_fork_during_reset", t_static_fork_during_reset, NULL, E_OK,
	    NULL },
	{ "static_fork_reset_signal", t_static_fork_reset_signal, NULL, E_OK,
	    NULL },
	{ "static_fork_reset_signal_forks", t_static_fork_reset_signal_forks,
	    NULL, E_OK, NULL },
	{ "static_fork_reset_fault", t_static_fork_reset_fault, NULL, E_OK,
	    NULL },
	{ "static_fork_mask_fails", t_static_fork_mask_fails, NULL, E_OK, NULL },
	{ "static_fork_threads_late", t_static_fork_threads_late, NULL, E_OK,
	    NULL },
	{ "static_fork_not_wiped_threads", t_static_fork_not_wiped_threads,
	    NULL, E_OK, NULL },
	{ "static_fork_early_child", t_static_fork_early_child, NULL, E_OK,
	    NULL },
	{ "static_fork_not_wiped", t_static_fork_not_wiped, NULL, E_OK, NULL },
#ifdef HAVE_RAW_FORK
	{ "static_raw_fork_locked", t_static_raw_fork_locked, NULL, E_OK,
	    NULL },
	{ "static_raw_fork_forks", t_static_raw_fork_forks, NULL, E_OK, NULL },
	{ "static_raw_fork_again", t_static_raw_fork_again, NULL, E_OK, NULL },
	{ "static_raw_fork_random", t_static_raw_fork_random, NULL, E_OK,
	    NULL },
#endif
	{ "static_lock_fails",	t_static_lock_fails,	NULL,	E_ABORT,
	    "cannot take a lock" },
	{ "static_random_lock_fails", t_static_random_lock_fails, NULL,
	    E_ABORT, "cannot take the random generator's lock" },
	{ "static_fork_lock_init_fails", t_static_fork_lock_init_fails, NULL,
	    E_ABORT, "cannot make a lock" },
#ifdef HAVE_RAW_FORK
	{ "static_raw_fork_in_malloc", t_static_raw_fork_in_malloc, NULL,
	    E_ABORT, "fork() called while malloc was active" },
#endif
	{ "static_fork_settle_reentry", t_static_fork_settle_reentry, NULL,
	    E_ABORT, "recursive call" },
	{ "static_cancel_in_random", t_static_cancel_in_random, NULL, E_ABORT,
	    "random generator's state modified" },
	{ "static_fork_random_init_fails", t_static_fork_random_init_fails,
	    NULL, E_ABORT, "cannot make the random generator's lock" },
	{ "static_random_reentry", t_static_random_reentry, NULL, E_ABORT,
	    "recursive call" },
	{ "random_refills",	t_random_refills,	NULL,	E_OK, NULL },
	{ "no_false_sharing",	t_no_false_sharing,	NULL,	E_OK, NULL },
	{ "no_false_sharing_32", t_no_false_sharing,	OPT("++++"), E_OK, NULL },
	{ "aligned_canary_64_3000", t_aligned_canary_64_3000, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_4096_100", t_aligned_canary_4096_100, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_4096_2100", t_aligned_canary_4096_2100, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_8192_100", t_aligned_canary_8192_100, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "aligned_canary_sizes", t_aligned_canary_sizes, OPT("C"), E_OK, NULL },
	{ "aligned_canary_sizes_G", t_aligned_canary_sizes, OPT("CG"), E_OK,
	    NULL },
	{ "aligned_sizes_nocanary", t_aligned_canary_sizes, NULL, E_OK, NULL },
	{ "aligned_canary_free_sized_big", t_aligned_canary_free_sized_big,
	    OPT("C"), E_ABORT, "recorded size" },
	{ "aligned_canary_recalloc_big", t_aligned_canary_recalloc_big,
	    OPT("C"), E_ABORT, "recorded size" },
	{ "aligned_canary_realloc_no_leak", t_aligned_canary_realloc_no_leak,
	    OPT("CJ"), E_OK, NULL },
	{ "realloc_large_interior_shrink", t_realloc_large_interior_shrink,
	    NULL, E_ABORT, "bogus" },
	{ "realloc_large_interior_moved", t_realloc_large_interior_moved, NULL,
	    E_ABORT, "bogus" },
	{ "realloc_no_canary_leak_large", t_realloc_no_canary_leak_large,
	    OPT("C"), E_OK, NULL },
	{ "realloc_no_canary_leak_grow", t_realloc_no_canary_leak_grow,
	    OPT("C"), E_OK, NULL, "G" },
	{ "realloc_no_canary_leak", t_realloc_no_canary_leak, OPT("C"), E_OK,
	    NULL },
	{ "recallocarray_same_size", t_recallocarray_same_size, NULL, E_OK,
	    NULL },
	{ "recallocarray_same_size_C", t_recallocarray_same_size, OPT("C"),
	    E_OK, NULL },
	{ "recallocarray_same_freed_small", t_recallocarray_same_freed_small,
	    NULL, E_ABORT, "double free" },
	{ "recallocarray_same_freed_large", t_recallocarray_same_freed_large,
	    NULL, E_ABORT, "bogus pointer" },
	{ "recallocarray_same_stack", t_recallocarray_same_stack, NULL,
	    E_ABORT, "bogus pointer" },
	{ "recallocarray_same_page_start", t_recallocarray_same_page_start,
	    NULL, E_ABORT, "bogus pointer" },
	{ "fork_first_choices",	t_fork_first_choices,	NULL,	E_OK, NULL },
#ifdef HAVE_RAW_FORK
	{ "raw_clone_first_choices", t_raw_clone_first_choices, NULL, E_OK, NULL },
#endif
	{ "fork_stdio",		t_fork_stdio,		NULL,	E_OK, NULL },
	{ "conf_notdir_silent",	t_conf_notdir_silent,	NULL,	E_OK, NULL },
	{ "fork_nss",		t_fork_nss,		NULL,	E_OK, NULL },
	{ "static_fork_busy_pool_free", t_static_fork_busy_pool_free, NULL,
	    E_OK, NULL },
	{ "static_fork_busy_pool_realloc", t_static_fork_busy_pool_realloc,
	    NULL, E_ABORT, "busy at fork" },
	{ "static_lock_reentry", t_static_lock_reentry, NULL, E_ABORT,
	    "recursive call" },
	{ "static_fork_in_malloc", t_static_fork_in_malloc, NULL, E_OK, NULL },
	{ "static_fork_wait_bounded", t_static_fork_wait_bounded, NULL, E_OK,
	    NULL },
	{ "static_threads_ready_once", t_static_threads_ready_once, NULL, E_OK,
	    NULL },
	{ "static_self_allocs",	t_static_self_allocs, "OBM_TEST_SELF_ALLOCS=1",
	    E_OK, NULL },
	{ "static_randmap_fallback", t_static_randmap_fallback, OPT("M"), E_OK,
	    NULL },
	{ "static_randmap_range", t_static_randmap_range, OPT("M"), E_OK,
	    NULL },
	{ "static_malloc0_nomem", t_static_malloc0_nomem, NULL, E_OK, NULL },
	{ "static_malloc0_reopen_fails", t_static_malloc0_reopen_fails, NULL,
	    E_OK, NULL },
	{ "static_close_fails",	t_static_close_fails,	OPT("U"), E_SEGV, NULL },
	{ "static_close_fails_fresh", t_static_close_fails_fresh, OPT("U"),
	    E_OK, NULL },
	{ "static_close_fails_evicts", t_static_close_fails_evicts, OPT("jjU"),
	    E_OK, NULL },
	{ "static_open_fails",	t_static_open_fails,	OPT("U"), E_OK, NULL },
	{ "static_guard_fails",	t_static_guard_fails,	OPT("G"), E_OK, NULL },
	{ "static_guard_fails_all", t_static_guard_fails, OPT("CFGJJU"), E_OK,
	    NULL },
	{ "static_release_ways", t_static_release_ways, OPT("jj"), E_OK, NULL },
	{ "static_release_ways_C", t_static_release_ways, OPT("jjC"),
	    E_OK, NULL },
	{ "static_release_ways_CU", t_static_release_ways, OPT("jjCU"),
	    E_OK, NULL },
	{ "static_release_ways_CG", t_static_release_ways, OPT("jjCG"),
	    E_OK, NULL },
	{ "static_release_ways_CS", t_static_release_ways, OPT("CS"),
	    E_OK, NULL },
	{ "static_shrink_guard_fails", t_static_shrink_guard_fails, OPT("CG"),
	    E_OK, NULL },
	{ "static_shrink_guard_fails_G", t_static_shrink_guard_fails,
	    OPT("G"), E_OK, NULL },
	{ "static_shrink_regrow_canary", t_static_shrink_regrow_canary,
	    OPT("CG"), E_OK, NULL },
	{ "static_nomem_errno",	t_static_nomem_errno,	NULL,	E_OK, NULL },
	{ "static_shrink_canary", t_static_shrink_canary, OPT("CG"), E_ABORT,
	    "canary corrupted" },
	{ "static_munmap_fails", t_static_munmap_fails, NULL, E_OK, NULL },
	{ "static_munmap_fails_CGU", t_static_munmap_fails, OPT("CGU"), E_OK,
	    NULL },
	{ "static_munmap_fails_memory", t_static_munmap_fails_memory, NULL,
	    E_OK, NULL },
	{ "static_fork_freezero", t_static_fork_freezero, NULL, E_OK, NULL },
	/* without a page cache the second freezero() finds no memory */
	{ "static_fork_freezero_bogus", t_static_fork_freezero_bogus, NULL,
	    E_OK, NULL, "S<" },
	{ "free_hides_canary",	t_free_hides_canary,	OPT("C"), E_OK, NULL },
	{ "free_hides_canary_large", t_free_hides_canary_large, OPT("C"),
	    E_OK, NULL },
	{ "realloc_page_no_canary", t_realloc_page_no_canary, OPT("C"),
	    E_OK, NULL },
	{ "static_findpool_last", t_static_findpool_last, NULL, E_OK, NULL },
	{ "static_table_half_full", t_static_table_half_full, NULL, E_OK,
	    NULL },
	{ "static_random_state_size", t_static_random_state_size, NULL, E_OK,
	    NULL },
	{ "static_random_state_size_32", t_static_random_state_size,
	    OPT("++"), E_OK, NULL },
	{ "static_thread_pool_range", t_static_thread_pool_range, NULL,
	    E_ABORT, "bad pool index" },
	{ "static_wipe_on_fork", t_static_wipe_on_fork, NULL, E_OK, NULL },
	{ "static_fork_random_order", t_static_fork_random_order, NULL, E_OK,
	    NULL },
	{ "static_fork_random_cleared", t_static_fork_random_cleared, NULL,
	    E_OK, NULL },
	{ "static_sealed",	t_static_sealed,	NULL,	E_OK, NULL },
	{ "static_generator_guarded", t_static_generator_guarded, NULL, E_OK,
	    NULL },
	{ "static_no_key_on_stack", t_static_no_key_on_stack, NULL, E_OK,
	    NULL },
	{ "static_data_limit",	t_static_data_limit,	NULL,	E_OK, NULL },
	{ "static_stack_cut",	t_static_stack_cut,	NULL,	E_OK, NULL },
	{ "static_table_nomem",	t_static_table_nomem,	NULL,	E_OK, NULL },
	{ "static_chunk_info_nomem", t_static_chunk_info_nomem, NULL, E_OK,
	    NULL, "GS" },
	{ "static_fork_reset_nomem", t_static_fork_reset_nomem, NULL, E_OK,
	    NULL },
	{ "static_malloc0_lost_memory", t_static_malloc0_lost_memory, NULL,
	    E_OK, NULL },
	{ "realloc_freed_long_ago", t_realloc_freed_long_ago, NULL, E_ABORT,
	    "realloc(): " },
	{ "realloc_chunk_interior", t_realloc_chunk_interior, NULL, E_ABORT,
	    "modified chunk-pointer" },
	{ "realloc_zero_interior", t_realloc_zero_interior, NULL, E_ABORT,
	    "modified chunk-pointer" },
	{ "realloc_canary_chunk", t_realloc_canary_chunk, OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "realloc_canary_same_pages", t_realloc_canary_same_pages, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "realloc_canary_shrink", t_realloc_canary_shrink, OPT("CG"), E_ABORT,
	    "canary corrupted" },
	{ "calloc_usable_zero",	t_calloc_usable_zero,	NULL,	E_OK, NULL,
	    "C" },
	{ "realloc_shrink_recorded", t_realloc_shrink_recorded, NULL, E_OK,
	    NULL },
	{ "realloc_shrink_overflow", t_realloc_shrink_overflow, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "recallocarray_interior_copy", t_recallocarray_interior_copy,
	    OPT("G"), E_ABORT, "bogus pointer" },
	{ "realloc_shrink_recorded_C", t_realloc_shrink_recorded_C, OPT("C"),
	    E_OK, NULL },
	{ "recallocarray_same_canary", t_recalloc_same_canary, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "recallocarray_same_canary_large", t_recalloc_same_canary_large,
	    OPT("C"), E_ABORT, "canary corrupted" },
	{ "shifted_C",		t_shifted_C,		OPT("C"), E_OK, NULL },
	{ "shifted_CGJ",	t_shifted_C,		OPT("CGJ"), E_OK,
	    NULL },
	{ "shifted_overflow",	t_shifted_overflow,	OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "shifted_overflow_realloc", t_shifted_overflow_realloc, OPT("C"),
	    E_ABORT, "canary corrupted" },
	{ "shifted_overflow_last", t_shifted_overflow_last, OPT("C"), E_ABORT,
	    "canary corrupted" },
	{ "static_random_spoiled", t_static_random_spoiled, NULL, E_ABORT,
	    "random state modified" },
	{ "static_generator_spoiled", t_static_generator_spoiled, NULL,
	    E_ABORT, "random generator's state modified" },
#if defined(HAVE_NOT_DUMPED) || defined(HAVE_CORE_FILE)
	{ "static_secrets_nodump", t_static_secrets_nodump, NULL, E_OK, NULL },
#endif
#ifdef HAVE_FORK_NODUMP
	{ "static_fork_nodump",	t_static_fork_nodump,	NULL,	E_OK, NULL },
#endif
#ifdef HAVE_RAW_FORK_NODUMP
	{ "static_raw_fork_nodump", t_static_raw_fork_nodump, NULL, E_OK,
	    NULL },
#endif
#ifdef MADV_DONTDUMP
	{ "static_fork_corrupt_pool", t_static_fork_corrupt_pool, NULL,
	    E_ABORT, "internal struct corrupt" },
#endif
	{ "static_setid_env",	t_static_setid_env,	NULL,	E_OK, NULL },
	{ "static_setid_env_empty", t_static_setid_env_empty, NULL, E_OK, NULL },
#if !OBM_HAVE_ISSETUGID && OBM_HAVE_GETAUXVAL
	{ "static_no_at_secure", t_static_no_at_secure, NULL,	E_OK, NULL },
#endif
	{ "static_xmalloc_first_call", t_static_xmalloc_first_call, NULL, E_OK,
	    NULL },
	{ "static_setid_errno",	t_static_setid_errno,	NULL,	E_OK, NULL },
	{ "library_sealed",	t_library_sealed,	NULL,	E_OK, NULL },
	{ "static_seal_refused", t_static_seal_refused, NULL,	E_OK, NULL },
	{ "static_fork_no_seal", t_static_fork_no_seal, NULL,	E_OK, NULL },
	{ "static_fork_new_window", t_static_fork_new_window, OPT("M"), E_OK,
	    NULL },
	{ "static_thread_pools", t_static_thread_pools, NULL, E_OK, NULL },
	{ "static_thread_pools_differ", t_static_thread_pools_differ, NULL,
	    E_OK, NULL },
	{ "static_fork_thread_pools", t_static_fork_thread_pools, NULL, E_OK,
	    NULL },
	{ "static_fork_sealed",	t_static_fork_sealed,	NULL,	E_OK, NULL },
	{ "static_fork_chain",	t_static_fork_chain,	NULL,	E_OK, NULL },
	/* it sets options itself: no base options */
	{ "static_option_letters", t_static_option_letters, NULL, E_OK, NULL,
	    "CFGJMRSUX<>+-" },
	{ "static_pool_index_high", t_static_pool_index_high, NULL, E_ABORT,
	    "bad pool index" },
	{ "static_pool_index_negative", t_static_pool_index_negative, NULL,
	    E_ABORT, "bad pool index" },
	{ "static_pool_index_huge", t_static_pool_index_huge, NULL, E_ABORT,
	    "bad pool index" },
	{ "static_pool_index_swapped", t_static_pool_index_swapped, NULL,
	    E_ABORT, "bad pool index" },
	{ "error_ends_program",	t_error_ends_program,	NULL,	E_OK, NULL },
	{ "error_long_name",	t_error_long_name,	NULL,	E_OK, NULL },
	{ "error_message_arrives", t_error_message_arrives, NULL, E_OK, NULL },
	{ "static_error_without_abort", t_static_error_without_abort, NULL,
	    E_OK, NULL },
	{ "static_error_no_sigtimedwait", t_static_error_no_sigtimedwait, NULL,
	    E_OK, NULL },
	{ "static_error_asks_little", t_static_error_asks_little, NULL, E_OK,
	    NULL },
	{ "static_error_waited_asks", t_static_error_waited_asks, NULL, E_OK,
	    NULL },
	{ "static_error_slow_write", t_static_error_slow_write, NULL, E_OK,
	    NULL },
	{ "static_error_coarse_clock", t_static_error_coarse_clock, NULL, E_OK,
	    NULL },
	{ "static_random_error_ends", t_static_random_error_ends, NULL, E_OK,
	    NULL },
	{ "static_no_entropy", t_static_no_entropy, NULL, E_OK, NULL },
#ifdef HAVE_RAW_FORK
	{ "raw_fork_error_spares_parent", t_raw_fork_error_spares_parent, NULL,
	    E_OK, NULL },
#endif
#ifdef CLONE_NEWPID
	{ "error_ends_pid1",	t_error_ends_pid1,	NULL,	E_OK, NULL },
	{ "static_old_abort_ends_pid1", t_static_old_abort_ends_pid1, NULL,
	    E_OK, NULL },
	{ "static_abort_refused_pid1", t_static_abort_refused_pid1, NULL, E_OK,
	    NULL },
#endif
	{ "static_abort_at_once", t_static_abort_at_once, NULL, E_OK, NULL },
	{ "static_abort_refused", t_static_abort_refused, NULL, E_OK, NULL },
	{ "static_abort_refused_thread", t_static_abort_refused_thread, NULL,
	    E_OK, NULL },
	{ "cancel_during_error", t_cancel_during_error, NULL, E_ABORT,
	    "double free" },
	{ "cancel_during_error_handler", t_cancel_during_error_handler, NULL,
	    E_OK, NULL },
	{ "free_aligned_sized_zero", t_free_aligned_sized_zero, NULL, E_ABORT,
	    "alignment" },
	{ "fork_random_diverges", t_fork_random_diverges, NULL, E_OK, NULL },
#ifdef HAVE_RAW_FORK
	{ "raw_clone_random_diverges", t_raw_clone_random_diverges, NULL,
	    E_OK, NULL },
#endif
	{ "many_pools",		t_options_many_pools,	OPT("++"), E_OK, NULL },
	{ "few_pools",		t_options_many_pools,	OPT("--"), E_OK, NULL },
};
#define NTESTS	(sizeof(tests) / sizeof(tests[0]))

/* ------------------------------------------------------------- runner */

static const char *progname;

/* Does out contain want, with %PROG% and %PID% expanded? */
static int
has_msg(const char *out, const char *want, pid_t pid)
{
	char buf[512], *b = buf;
	const char *w;

	for (w = want; *w != '\0' && b < buf + sizeof(buf) - 64; ) {
		if (strncmp(w, "%PROG%", 6) == 0) {
			b += snprintf(b, 64, "%.40s", progname);
			w += 6;
		} else if (strncmp(w, "%PID%", 5) == 0) {
			b += snprintf(b, 64, "%ld", (long)pid);
			w += 5;
		} else
			*b++ = *w++;
	}
	*b = '\0';
	return strstr(out, buf) != NULL;
}

static int
run_one(const char *self, const struct test *t)
{
	int out_of_time = 0;
	int pfd[2], status, ok;
	char out[8192];
	size_t len = 0;
	ssize_t n;
	pid_t pid;

	/*
	 * OBM_TEST_OPTIONS: options every test runs under, before its own
	 * (the options run of make test).  S stands for CFGJ.
	 */
	if (base_opts[0] != '\0' && t->assumes_off != NULL) {
		const char *c;

		for (c = t->assumes_off; *c != '\0'; c++)
			if (strchr(base_opts, *c) != NULL ||
			    (strchr("CFGJ", *c) != NULL &&
			    strchr(base_opts, 'S') != NULL)) {
				printf("%-24s skipped (assumes no %c)\n",
				    t->name, *c);
				return 1;
			}
	}

	/* static_*: needs the hidden test hooks of the static suite */
	if (strncmp(t->name, "static_", 7) == 0 &&
	    getenv("OBM_TEST_STATIC") == NULL) {
		printf("%-24s skipped (static suite only)\n", t->name);
		return 1;
	}

	/*
	 * make test's libc variant, where the C library's own arc4random()
	 * hangs in the child of a fork made while other threads call it
	 * (tests/arc4_fork_control.c; GNU/Hurd's glibc, FreeBSD's libc).
	 * obsdmalloc draws random bytes in the child, so only the tests that
	 * fork while other threads run are left out.
	 */
	if ((strcmp(t->name, "fork_threads") == 0 ||
	    strncmp(t->name, "fork_libc_random", 16) == 0) &&
	    getenv("OBM_TEST_LIBC_FORK_HANGS") != NULL &&
	    getenv("OBM_TEST_LIBC_FORK_HANGS")[0] != '\0') {
		printf("%-24s skipped (the C library's arc4random hangs "
		    "after fork)\n", t->name);
		return 1;
	}

	if (pipe(pfd) != 0)
		return 0;
	pid = fork();
	if (pid < 0)
		return 0;
	if (pid == 0) {
		(void)setpgid(0, 0);	/* its own group: see below */
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		if (t->env != NULL)
			putenv((char *)t->env);
		if (base_opts[0] != '\0') {
			static char env[128];
			const char *own = getenv("OBSDMALLOC_OPTIONS");

			snprintf(env, sizeof(env), "OBSDMALLOC_OPTIONS=%s%s",
			    base_opts, own != NULL ? own : "");
			putenv(env);
		}
		execl(self, self, t->name, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	(void)setpgid(pid, pid);
	/*
	 * Read until EOF, reaping the test as it goes.  A process the test
	 * left behind keeps the pipe open (NetBSD: a fork child stuck on the
	 * dynamic linker's lock, with every signal blocked, so its alarm()
	 * never fired, hung make test for 71 minutes).  So once the test has
	 * ended, or the deadline has passed (its own alarm() did not end it),
	 * the whole group is killed.  Not even that ends a process whose
	 * system call crashed in the kernel: half a minute later the next test
	 * goes on without it.
	 */
	{
		struct pollfd pf;
		time_t start = time(NULL), killed_at = 0;
		long limit = 30 + (base_opts[0] != '\0' ?
		    TIMEOUT_SECS_OPTS : TIMEOUT_SECS);
		int reaped = 0, killed = 0, eof = 0;
		char junk[512];

		pf.fd = pfd[0];
		pf.events = POLLIN;
		while (!eof || !reaped) {
			if (eof)
				usleep(10000);
			else if (poll(&pf, 1, 1000) > 0) {
				if (len < sizeof(out) - 1)
					n = read(pfd[0], out + len,
					    sizeof(out) - 1 - len);
				else
					n = read(pfd[0], junk, sizeof(junk));
				if (n <= 0)
					eof = 1;
				else if (len < sizeof(out) - 1)
					len += (size_t)n;
			}
			if (!reaped && waitpid(pid, &status, WNOHANG) == pid)
				reaped = 1;
			if (!killed && (reaped || time(NULL) - start > limit)) {
				killed = 1;
				killed_at = time(NULL);
				out_of_time = !reaped;
				if (kill(-pid, SIGKILL) == 0 && reaped)
					printf("%-24s note: killed processes "
					    "it left behind\n", t->name);
			}
			if (killed && time(NULL) - killed_at > 30) {
				printf("%-24s note: SIGKILL did not end all of it: "
				    "see the kernel's messages\n", t->name);
				if (!reaped)
					status = SIGKILL;
				break;
			}
		}
	}
	out[len] = '\0';
	close(pfd[0]);

	if (t->expect == E_OK && WIFEXITED(status) &&
	    WEXITSTATUS(status) == SKIP_STATUS) {
		out[strcspn(out, "\n")] = '\0';
		printf("%-24s skipped (%s)\n", t->name, out);
		return 1;
	}
	switch (t->expect) {
	case E_OK:
		ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
		    (t->msg == NULL || has_msg(out, t->msg, pid));
		break;
	case E_ABORT:
		ok = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT &&
		    (t->msg == NULL || has_msg(out, t->msg, pid));
		break;
	default:
		ok = WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV ||
		    WTERMSIG(status) == SIGBUS);
	}
	printf("%-24s %s\n", t->name, ok ? "ok" : "FAIL");
	if (!ok) {
		if (WIFSIGNALED(status))
			printf("    killed by signal %d%s\n", WTERMSIG(status),
			    WTERMSIG(status) == SIGALRM || out_of_time ?
			    " (out of time: on a slow or busy machine, run "
			    "this test alone)" : "");
		else
			printf("    exit status %d\n", WEXITSTATUS(status));
		if (len > 0)
			printf("    stderr: %.*s\n", (int)(len > 600 ? 600 : len),
			    out);
	}
	return ok;
}

/*
 * For static_setid_env: start this program again with OBSDMALLOC_OPTIONS in
 * its environment twice, which then prints them.
 */
static int
print_env_twice(char *argv[])
{
	extern char **environ;
	static char *env[4096];
	int i, n = 0, twice = 0;

	free(malloc(1));
	for (i = 0; environ[i] != NULL; i++) {
		if (n == sizeof(env) / sizeof(env[0]) - 2)
			return 3;	/* no room: never start this for ever */
		env[n] = environ[i];
		if (strncmp(environ[i], "OBSDMALLOC_OPTIONS=", 19) == 0 &&
		    twice++ == 0)	/* it may be empty by now */
			env[n] = (char *)"OBSDMALLOC_OPTIONS=cfgujm";
		n++;
	}
	if (twice == 1) {
		env[n++] = (char *)"OBSDMALLOC_OPTIONS=second";
		env[n] = NULL;
		execve(argv[0], argv, env);
		return 3;
	}
	for (i = 0; environ[i] != NULL; i++)
		if (strncmp(environ[i], "OBSDMALLOC_OPTIONS=", 19) == 0)
			puts(environ[i]);
	return 0;
}

int
main(int argc, char *argv[])
{
	size_t i;

	if (argc == 2 && strcmp(argv[1], "-l") == 0) {
		for (i = 0; i < NTESTS; i++)
			printf("%s\n", tests[i].name);
		return 0;
	}
	progpath = argv[0];
	/* the options in effect (static suite: the hook) */
	if (argc == 2 && strcmp(argv[1], "--options") == 0) {
		long o[10];

		if (getenv("OBM_TEST_PRINT_ENV") != NULL)
			return print_env_twice(argv);
		if (getenv("OBM_TEST_PRINT_OWN") != NULL) {
			puts(own_data_sealed() ? "sealed" : "open");
			return 0;
		}
		free(malloc(1));	/* set up, if no constructor did */
		if (obm_test_options == NULL || !obm_test_options(o))
			return 2;
		if (getenv("OBM_TEST_PRINT_POOL") != NULL) {
			printf("pool %d\n", obm_test_thread_pool());
			return 0;
		}
		printf("%ld %ld %ld %ld %ld %ld %ld %ld %ld %ld\n", o[0],
		    o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9]);
		return 0;
	}
	if (argc == 2) {
		for (i = 0; i < NTESTS; i++)
			if (strcmp(argv[1], tests[i].name) == 0) {
				/*
				 * Core dumps from expected aborts are noise,
				 * but these tests may need one.
				 */
				if (strcmp(argv[1], "conceal_nodump") != 0 &&
				    strcmp(argv[1], "static_secrets_nodump") !=
				    0 && strcmp(argv[1],
				    "static_raw_fork_nodump") != 0)
					no_core();
				alarm(getenv("OBM_TEST_OPTIONS") != NULL ?
				    TIMEOUT_SECS_OPTS : TIMEOUT_SECS);
				tests[i].fn();
				return 0;
			}
		fprintf(stderr, "unknown test %s\n", argv[1]);
		return 2;
	}

	/* each result at once, in a log too: a hang shows its test */
	(void)setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("OBM_TEST_OPTIONS") != NULL)
		snprintf(base_opts, sizeof(base_opts), "%s",
		    getenv("OBM_TEST_OPTIONS"));
	unsetenv("OBSDMALLOC_OPTIONS");
	unsetenv("MALLOC_OPTIONS");
	progname = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
	/*
	 * Is malloc really obsdmalloc's?  Its malloc(0) is a zero-size
	 * object; other allocators round it up to a minimum chunk.
	 */
	{
		void *z = malloc(0);

		if (z == NULL || malloc_usable_size(z) != 0) {
			printf("malloc is not obsdmalloc's: run with "
			    "LD_PRELOAD=libobsdmalloc.so\n");
			return 2;
		}
		free(z);
	}
	if (ext_freezero == NULL || ext_recallocarray == NULL ||
	    ext_malloc_conceal == NULL || ext_calloc_conceal == NULL ||
	    ext_free_sized == NULL || ext_free_aligned_sized == NULL) {
		printf("the OpenBSD extensions are missing:%s%s%s%s%s%s\n",
		    ext_freezero ? "" : " freezero",
		    ext_recallocarray ? "" : " recallocarray",
		    ext_malloc_conceal ? "" : " malloc_conceal",
		    ext_calloc_conceal ? "" : " calloc_conceal",
		    ext_free_sized ? "" : " free_sized",
		    ext_free_aligned_sized ? "" : " free_aligned_sized");
		return 2;
	}
	for (i = 0; i < NTESTS; i++) {
		/* -t name ...: only these, still checked against the table */
		if (argc > 2 && strcmp(argv[1], "-t") == 0) {
			int j, want = 0;

			for (j = 2; j < argc; j++)
				want |= strcmp(argv[j], tests[i].name) == 0;
			if (!want)
				continue;
		}
		if (!run_one(argv[0], &tests[i]))
			failures++;
	}
	printf("\n%zu tests, %d failed%s%s\n", NTESTS, failures,
	    base_opts[0] != '\0' ? ", options " : "", base_opts);
	return failures != 0;
}
