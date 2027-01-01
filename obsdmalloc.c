/*
 * Copyright (c) 2008, 2010, 2011, 2016, 2023 Otto Moerbeek <otto@drijf.net>
 * Copyright (c) 2012 Matthew Dempsky <matthew@openbsd.org>
 * Copyright (c) 2008 Damien Miller <djm@openbsd.org>
 * Copyright (c) 2000 Poul-Henning Kamp <phk@FreeBSD.org>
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
 * If we meet some day, and you think this stuff is worth it, you
 * can buy me a beer in return. Poul-Henning Kamp
 */

/*
 * obsdmalloc: OpenBSD's malloc(3), as a replacement for the system
 * allocator on other systems.  Load it with LD_PRELOAD, or link the
 * library into a program.
 *
 * This file is OpenBSD's lib/libc/stdlib/malloc.c, rev 1.303
 * (2026-11-13), with:
 *   - the MALLOC_STATS code removed (it needs OpenBSD's utrace, ktrace
 *     and red-black trees);
 *   - the OpenBSD-only interfaces replaced by the porting layer in this
 *     file and obm_port.h: locks, thread ids, diagnostics that never
 *     allocate, the options file, mmap flags;
 *   - bug fixes, each marked in the code.  "OTTO FIX (#n)" fixes were
 *     found while porting the same malloc.c as ottomalloc, "OBM FIX (#n)"
 *     ones here; SECURITY.md lists them all;
 *   - the standard functions OpenBSD has elsewhere or not at all, after
 *     the allocator: reallocarray, memalign, valloc, pvalloc,
 *     malloc_usable_size, free_sized and free_aligned_sized.
 * The allocator's own logic is otherwise unchanged.
 */

#include "obm_port.h"

/* ------------------------------------------------------------------ */
/* Porting layer, part 1: what the allocator calls                    */
/* ------------------------------------------------------------------ */

/* Set once the pools exist; see obm_init() at the end of the file. */
static atomic_int obm_ready;

static inline int
obm_is_ready(void)
{
	return atomic_load_explicit(&obm_ready, memory_order_acquire);
}

static void	obm_init(void);
static void	obm_register_atfork_late(void);
#if OBM_MALLOC_ZONE
static void	obm_zone_register(void);
static malloc_zone_t *obm_zone_other(const void *);
#endif

/* The fork handlers still have to be registered: see obm_init(). */
static atomic_int obm_atfork_pending;

/* The program's name, for diagnostics: whatever the C library offers. */
#if !OBM_HAVE_GETPROGNAME && !OBM_HAVE_INVOCATION_NAME && OBM_HAVE_PROGNAME
extern const char *__progname;
#endif

static const char *
obm_progname(void)
{
	const char *name = NULL;

#if OBM_HAVE_GETPROGNAME
	name = getprogname();
#elif OBM_HAVE_INVOCATION_NAME
	name = program_invocation_short_name;
#elif OBM_HAVE_PROGNAME
	name = __progname;
#endif
	return name != NULL && *name != '\0' ? name : "obsdmalloc";
}

/*
 * Is this a set-user-ID or set-group-ID program?  Then OBSDMALLOC_OPTIONS
 * is ignored.  1 or 0 from issetugid(2) where it exists, else from the
 * kernel's AT_SECURE (Linux: set-ID and file capabilities).  Both also
 * cover a program that has since dropped its privileges.  -1 where there
 * is neither: comparing the current IDs would miss exactly that program,
 * so the caller treats "cannot tell" as set-ID (security over
 * portability).
 */
#if defined(OBM_TEST_HOOKS) && !defined(OBM_TEST_SETID)
#define OBM_TEST_SETID
#endif

static int
obm_issetugid(void)
{
#ifdef OBM_TEST_SETID
	/* test builds: "1", "-1" or "missing" (see below) */
	const char *t = getenv("OBM_TEST_SETID");

	if (t != NULL && *t != 'm')
		return atoi(t);
#endif
#if OBM_HAVE_ISSETUGID
	return issetugid() != 0;
#elif OBM_HAVE_GETAUXVAL
	unsigned long at = AT_SECURE;
	int secure, missing, saved_errno = errno;

#ifdef OBM_TEST_SETID
	if (t != NULL && *t == 'm')
		at = 0x7fffffff;		/* there is no such entry */
#endif
	/*
	 * OBM FIX (#57): 0 is also the answer for an entry that the kernel
	 * did not give; only errno tells the two apart.
	 */
	errno = 0;
	secure = getauxval(at) != 0;
	missing = !secure && errno == ENOENT;
	errno = saved_errno;
	return missing ? -1 : secure;
#else
	return -1;
#endif
}

/*
 * open(2), read(2), write(2) and close(2) for the allocator.  OBM FIX
 * (#21): before the threads library is ready (obm_threads_ready()), as
 * system calls: these are cancellation points, and the threads library's
 * wrappers for them need the current thread.  MidnightBSD 4.0's libthr
 * calls calloc() while it sets itself up, and the setup that follows
 * crashed in open() of the options file.  Leaving the options out there
 * instead would weaken every program without a word.
 */
static int
obm_open(const char *path, int flags)
{
#if OBM_THREADS_LATE && defined(SYS_openat)
	if (OBM_RAW_IO)
		return (int)syscall(SYS_openat, AT_FDCWD, path, flags, 0);
#endif
	return open(path, flags);
}

static ssize_t
obm_read(int fd, void *buf, size_t len)
{
#if OBM_THREADS_LATE && defined(SYS_read)
	if (OBM_RAW_IO)
		return (ssize_t)syscall(SYS_read, fd, buf, len);
#endif
	return read(fd, buf, len);
}

static void
obm_close(int fd)
{
#if OBM_THREADS_LATE && defined(SYS_close)
	if (OBM_RAW_IO) {
		(void)syscall(SYS_close, fd);
		return;
	}
#endif
	(void)close(fd);
}

/*
 * Diagnostics.  printf-style formatting into a stack buffer, then
 * write(2): no stdio and no allocation, because errors are reported with
 * a pool lock held (and stdio might call malloc).  Supports what the
 * allocator's messages use: %s %c %d %u %x %p %%, with h, l, ll, z, t.
 * Long messages are truncated.
 */
static void
obm_put(char *buf, size_t *len, size_t cap, char c)
{
	if (*len < cap)
		buf[(*len)++] = c;
}

static void
obm_putnum(char *buf, size_t *len, size_t cap, uintmax_t v, int base,
    int neg)
{
	char tmp[24];
	int n = 0;

	do {
		tmp[n++] = "0123456789abcdef"[v % (unsigned)base];
		v /= (unsigned)base;
	} while (v != 0);
	if (neg)
		obm_put(buf, len, cap, '-');
	while (n > 0)
		obm_put(buf, len, cap, tmp[--n]);
}

/* returns the length; no 0 at the end */
static size_t
obm_vfmt(char *buf, size_t cap, const char *fmt, va_list ap)
{
	size_t len = 0;
	const char *s;

	for (; *fmt != '\0'; fmt++) {
		int lng = 0, sz = 0, sh = 0;
		uintmax_t u;
		intmax_t v;

		if (*fmt != '%') {
			obm_put(buf, &len, cap, *fmt);
			continue;
		}
		for (;;) {
			fmt++;
			if (*fmt == 'l')
				lng++;
			else if (*fmt == 'z' || *fmt == 't')
				sz = 1;
			else if (*fmt == 'h')
				sh = 1;
			else
				break;
		}
		switch (*fmt) {
		case 's':
			s = va_arg(ap, const char *);
			if (s == NULL)
				s = "(null)";
			while (*s != '\0')
				obm_put(buf, &len, cap, *s++);
			break;
		case 'c':
			obm_put(buf, &len, cap, (char)va_arg(ap, int));
			break;
		case 'd':
			if (sz)
				v = va_arg(ap, ptrdiff_t);
			else if (lng > 1)
				v = va_arg(ap, long long);
			else if (lng)
				v = va_arg(ap, long);
			else
				v = va_arg(ap, int);
			obm_putnum(buf, &len, cap,
			    v < 0 ? -(uintmax_t)v : (uintmax_t)v, 10, v < 0);
			break;
		case 'u':
		case 'x':
			if (sz)
				u = va_arg(ap, size_t);
			else if (lng > 1)
				u = va_arg(ap, unsigned long long);
			else if (lng)
				u = va_arg(ap, unsigned long);
			else
				u = va_arg(ap, unsigned int);
			if (sh)
				u = (unsigned short)u;
			obm_putnum(buf, &len, cap, u,
			    *fmt == 'x' ? 16 : 10, 0);
			break;
		case 'p':
			obm_put(buf, &len, cap, '0');
			obm_put(buf, &len, cap, 'x');
			obm_putnum(buf, &len, cap,
			    (uintptr_t)va_arg(ap, void *), 16, 0);
			break;
		case '%':
			obm_put(buf, &len, cap, '%');
			break;
		default:	/* not used by the allocator */
			obm_put(buf, &len, cap, '?');
			if (*fmt == '\0')
				fmt--;
			break;
		}
	}
	return len;
}

static size_t
obm_fmt(char *buf, size_t cap, const char *fmt, ...)
{
	size_t len;
	va_list ap;

	va_start(ap, fmt);
	len = obm_vfmt(buf, cap, fmt, ap);
	va_end(ap);
	return len;
}

static void
obm_errf(const char *fmt, ...)
{
	int saved_errno = errno;
	char buf[512];
	size_t len, off;
	va_list ap;

	va_start(ap, fmt);
	len = obm_vfmt(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	for (off = 0; off < len; ) {
		ssize_t n = obm_write(STDERR_FILENO, buf + off, len - off);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		off += (size_t)n;
	}
	errno = saved_errno;
}

/*
 * System-wide options, OpenBSD's vm.malloc_conf sysctl: the first line of
 * OBM_MALLOC_CONF, truncated to fit.  Returns 0 on success, -1 if there is
 * no such file.  Every program reads this at startup, so a FIFO or device
 * here must not hang them all (OTTO FIX #4): it is opened without blocking
 * and read only if it is a regular file.
 *
 * A file that is there but cannot be opened or read (a confined SELinux
 * domain without read access to it, a mode that leaves the user out) is
 * left out with a warning on stderr: its options, often security options,
 * must not vanish without a word.  A missing file (ENOENT, or ENOTDIR from
 * a path component) is the normal case and says nothing.
 */
#ifndef OBM_MALLOC_CONF
#define OBM_MALLOC_CONF		"/etc/obsdmalloc.conf"
#endif
#define OBM_CONF_LETTERS	64	/* the most options it can hold */
#define OBM_CONF_UNREADABLE	(-2)	/* there, but not to be read */

static void
obm_conf_unreadable(int err)
{
	obm_errf("%s: cannot read %s (error %d); its options are not in "
	    "effect%s\n", obm_progname(), OBM_MALLOC_CONF, err,
	    obm_issetugid() == 0 ? "" : obm_issetugid() == 1 ?
	    ": using S in this set-ID program" :
	    ": using S, as this may be a set-ID program");
}

/*
 * The first line of the options file, into buf (OBM_CONF_LETTERS + 2
 * bytes: one more letter than may be used shows that the line is longer).
 * OBM FIX (#41): a file that is not trusted, and what is left of a line
 * that is too long, were dropped without a word.
 *
 * OBM FIX (#54): whoever starts a set-ID program can keep it from reading
 * the file, with a limit on open files that leaves none for it.  Such a
 * program then uses S, all the security options (OBM_CONF_UNREADABLE), so
 * that nobody gains from that.
 */
static int
obm_read_conf(char *buf, size_t *lenp)
{
	struct stat st;
	ssize_t n;
	int fd;

	if (*lenp == 0)
		return -1;
	fd = obm_open(OBM_MALLOC_CONF, O_RDONLY | O_CLOEXEC | O_NONBLOCK |
	    O_NOCTTY);
	if (fd < 0) {
		if (errno == ENOENT || errno == ENOTDIR)
			return -1;
		obm_conf_unreadable(errno);
		return OBM_CONF_UNREADABLE;
	}
	/*
	 * Only a regular file (OTTO FIX #4), owned by root or by this
	 * program's effective user, and not writable by group or others:
	 * otherwise any local user could weaken every program, setuid ones
	 * included.  In a user namespace that does not map root, root's files
	 * belong to the "nobody" ID, like those of every other unmapped user:
	 * not to be trusted either.
	 */
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    (st.st_uid != 0 && st.st_uid != geteuid()) ||
	    (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
		obm_errf("%s: %s is not a regular file that belongs to root "
		    "or this user and that only its owner can write to; its "
		    "options are not in effect\n", obm_progname(),
		    OBM_MALLOC_CONF);
		obm_close(fd);
		return -1;
	}
	do
		n = obm_read(fd, buf, *lenp - 1);
	while (n < 0 && errno == EINTR);
	if (n < 0)
		obm_conf_unreadable(errno);
	obm_close(fd);
	if (n < 0)
		return OBM_CONF_UNREADABLE;
	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	if (strlen(buf) > OBM_CONF_LETTERS) {
		buf[OBM_CONF_LETTERS] = '\0';
		obm_errf("%s: %s: the line is too long; only its first %d "
		    "options are in effect\n", obm_progname(),
		    OBM_MALLOC_CONF, OBM_CONF_LETTERS);
	}
	*lenp = strlen(buf) + 1;
	return 0;
}

/*
 * mmap(2).  Where OBM_MAP_CONCEAL is a private bit (obm_port.h), strip it,
 * and keep such a mapping out of core dumps with madvise(MADV_DONTDUMP)
 * where that exists (OTTO FIX #3).
 *
 * OBM FIX (#12): where a mapping's maximum protection is fixed when it is
 * made (NetBSD's PaX MPROTECT, on for every program by default), memory
 * mapped PROT_NONE could never be made read/write again, and the library
 * aborted at startup ("reservoir mprotect failed").  PROT_MPROTECT()
 * allows read/write -- never execute -- later.
 */
static void *obm_randmap(size_t, int, int, int, off_t);

#ifdef OBM_TEST_HOOKS
/*
 * Test hook (hidden): the next n mappings succeed and the ones after them
 * fail (n < 0: none does), and every mprotect() (noprot & 1) and every
 * munmap() (noprot & 2) fails or not, with ENOMEM, as when memory or the
 * number of mappings runs out.  With noprot & 4 the mappings that fail do so
 * with EAGAIN, as Linux says when no more memory may be locked.
 */
OBM_HIDDEN void	obm_test_nomem(long, int);

static long obm_mmaps_left = -1, obm_mmaps_made;
static int obm_noprot;

/* Test hook (hidden): how many mappings the library has made so far. */
OBM_HIDDEN long	obm_test_mmaps(void);

long
obm_test_mmaps(void)
{
	return obm_mmaps_made;
}

void
obm_test_nomem(long n, int noprot)
{
	obm_mmaps_left = n;
	obm_noprot = noprot;
}

static int
obm_test_mprotect(void *p, size_t len, int prot)
{
	if (obm_noprot & 1) {
		errno = ENOMEM;
		return -1;
	}
	return mprotect(p, len, prot);
}
#define mprotect(p, len, prot)	obm_test_mprotect((p), (len), (prot))

static int
obm_test_munmap(void *p, size_t len)
{
	if (obm_noprot & 2) {
		errno = ENOMEM;
		return -1;
	}
	return munmap(p, len);
}
#define munmap(p, len)	obm_test_munmap((p), (len))
#endif /* OBM_TEST_HOOKS */

static void *
obm_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	void *p = MAP_FAILED;
	int f = flags;

#ifdef OBM_TEST_HOOKS
	if (obm_mmaps_left == 0) {
		errno = (obm_noprot & 4) ? EAGAIN : ENOMEM;
		return MAP_FAILED;
	}
	if (obm_mmaps_left > 0)
		obm_mmaps_left--;
	obm_mmaps_made++;
#endif
#if defined(PROT_MPROTECT)
	prot |= PROT_MPROTECT(PROT_READ | PROT_WRITE);
#endif
#if defined(OBM_CONCEAL_PRIVATE)
	f &= ~OBM_MAP_CONCEAL;
#endif
	/* option M: a random address, else where the kernel puts it */
	if (addr == NULL)
		p = obm_randmap(len, prot, f, fd, off);
	if (p == MAP_FAILED)
		p = mmap(addr, len, prot, f, fd, off);
#if defined(OBM_CONCEAL_PRIVATE)
#if defined(MADV_DONTDUMP)
	if (p != MAP_FAILED && (flags & OBM_MAP_CONCEAL) &&
	    madvise(p, len, MADV_DONTDUMP) != 0) {
		munmap(p, len);
		return MAP_FAILED;
	}
#endif
#endif
	return p;
}

/*
 * realloc() grows a large block in place with mmap(hint, flags), which
 * must fail rather than replace whatever is already mapped at hint.
 * Candidates, whichever the headers define:
 *   MAP_FIXED | MAP_EXCL               FreeBSD, DragonFly
 *   MAP_FIXED | MAP_FIXED_NOREPLACE    Linux 4.17+
 * A kernel that does not know the second flag would honour plain
 * MAP_FIXED and replace the mapping (Linux before 4.17), so each is used
 * only after a probe has seen this kernel refuse to replace a mapping
 * and leave its contents alone.  With none, 0 makes the address only a
 * hint.  -DOBM_NO_NOREPLACE forces that case (for testing).
 */
#if !defined(OBM_NO_NOREPLACE) && \
    (defined(MAP_EXCL) || defined(MAP_FIXED_NOREPLACE))
static int
obm_noreplace_works(int flags)
{
	size_t pg = (size_t)1 << OBM_PAGE_SHIFT;
	int ok, saved_errno = errno;
	char *p, *q;

	p = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED)
		return 0;
	p[pg] = 1;
	q = mmap(p + pg, pg, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE | flags, -1, 0);
	ok = q == MAP_FAILED && p[pg] == 1;
	if (q != MAP_FAILED && q != p + pg)
		munmap(q, pg);
	munmap(p, 2 * pg);
	errno = saved_errno;
	return ok;
}
#endif

static int
obm_probe_noreplace(void)
{
#if !defined(OBM_NO_NOREPLACE)
#if defined(MAP_EXCL)
	if (obm_noreplace_works(MAP_FIXED | MAP_EXCL))
		return MAP_FIXED | MAP_EXCL;
#endif
#if defined(MAP_FIXED_NOREPLACE)
	if (obm_noreplace_works(MAP_FIXED | MAP_FIXED_NOREPLACE))
		return MAP_FIXED | MAP_FIXED_NOREPLACE;
#endif
#endif
	return 0;
}


#define MALLOC_PAGESHIFT	OBM_PAGE_SHIFT

#define MALLOC_MINSHIFT		4
#define MALLOC_MAXSHIFT		(MALLOC_PAGESHIFT - 1)
#define MALLOC_PAGESIZE		(1UL << MALLOC_PAGESHIFT)
#define MALLOC_MINSIZE		(1UL << MALLOC_MINSHIFT)
#define MALLOC_PAGEMASK		(MALLOC_PAGESIZE - 1)
#define MASK_POINTER(p)		((void *)(((uintptr_t)(p)) & ~MALLOC_PAGEMASK))

#define MALLOC_MAXCHUNK		(1 << MALLOC_MAXSHIFT)
#define MALLOC_MAXCACHE		256
#define MALLOC_DELAYED_CHUNK_MASK	15
/*
 * A power of two (the region table is a hash table that needs one): with
 * the req field a region_info is 24 bytes, so a page / sizeof would not
 * be.  Entries are at most 32 bytes (checked below).
 */
#define MALLOC_INITIAL_REGIONS	(MALLOC_PAGESIZE / 32)
#define MALLOC_DEFAULT_CACHE	64
#define MALLOC_CHUNK_LISTS	4
#define CHUNK_INFO_PAGES	64	/* mapped at once for chunk_info */
#define CHUNK_CHECK_LENGTH	32

#define B2SIZE(b)		((b) * MALLOC_MINSIZE)
#define B2ALLOC(b)		((b) == 0 ? MALLOC_MINSIZE : \
				    (b) * MALLOC_MINSIZE)
#define BUCKETS 		(MALLOC_MAXCHUNK / MALLOC_MINSIZE)

/*
 * We move allocations between half a page and a whole page towards the end,
 * subject to alignment constraints. This is the extra headroom we allow.
 * Set to zero to be the most strict.
 */
#define MALLOC_LEEWAY		0
#define MALLOC_MOVE_COND(sz)	((sz) - mopts.malloc_guard < 		\
				    MALLOC_PAGESIZE - MALLOC_LEEWAY)
#define MALLOC_MOVE(p, sz)  	(((char *)(p)) +			\
				    ((MALLOC_PAGESIZE - MALLOC_LEEWAY -	\
			    	    ((sz) - mopts.malloc_guard)) & 	\
				    ~(MALLOC_MINSIZE - 1)))

#define PAGEROUND(x)  (((x) + (MALLOC_PAGEMASK)) & ~MALLOC_PAGEMASK)

/*
 * What to use for Junk.  This is the byte value we use to fill with
 * when the 'J' option is enabled. Use SOME_JUNK right after alloc,
 * and SOME_FREEJUNK right before free.
 */
#define SOME_JUNK		0xdb	/* deadbeef */
#define SOME_FREEJUNK		0xdf	/* dead, free */
#define SOME_FREEJUNK_ULL	0xdfdfdfdfdfdfdfdfULL

#define MMAP(sz,f)	obm_mmap(NULL, (sz), PROT_READ | PROT_WRITE, \
    MAP_ANON | MAP_PRIVATE | (f), -1, 0)

#define MMAPNONE(sz,f)	obm_mmap(NULL, (sz), PROT_NONE, \
    MAP_ANON | MAP_PRIVATE | (f), -1, 0)

#define MMAPA(a,sz,f)	obm_mmap((a), (sz), PROT_READ | PROT_WRITE, \
    MAP_ANON | MAP_PRIVATE | (f), -1, 0)

struct region_info {
	void *p;		/* page; low bits used to mark chunks */
	uintptr_t size;		/* size for pages, or chunk_info pointer */
	/*
	 * OBM FIX (#7): an aligned block laid out as a whole page but asked
	 * for less records its requested size here, plus 1, with canaries
	 * on: the canary goes right after it.  0 otherwise.
	 */
	size_t req;
};

_Static_assert(sizeof(struct region_info) <= 32,
    "MALLOC_INITIAL_REGIONS assumes region_info is at most 32 bytes");

/* The size a large block was asked for (without the guard). */
#define REQSIZE(r, sz)	((r)->req ? (r)->req - 1 : (sz) - mopts.malloc_guard)

OBM_LIST_HEAD(chunk_head, chunk_info);

/*
 * Two caches, one for "small" regions, one for "big".
 * Small cache is an array per size, big cache is one array with different
 * sized regions
 */
#define MAX_SMALLCACHEABLE_SIZE	32
#define MAX_BIGCACHEABLE_SIZE	512
/* If the total # of pages is larger than this, evict before inserting */
#define BIGCACHE_FILL(sz)	(MAX_BIGCACHEABLE_SIZE * (sz) / 4)

struct smallcache {
	void **pages;
	u_short length;
	u_short max;
};

struct bigcache {
	void *page;
	size_t psize;
};


struct dir_info {
	uint32_t canary1;
	int active;			/* status of malloc */
	struct region_info *r;		/* region slots */
	size_t regions_total;		/* number of region slots */
	size_t regions_free;		/* number of free slots */
	const char *func;		/* current function */
	int malloc_junk;		/* junk fill? */
	int mmap_flag;			/* extra flag for mmap */
	int mutex;
					/* lists of free chunk info structs */
	struct chunk_head chunk_info_list[BUCKETS + 1];
					/* lists of chunks with free slots */
	struct chunk_head chunk_dir[BUCKETS + 1][MALLOC_CHUNK_LISTS];
					/* delayed free chunk slots */
	void *delayed_chunks[MALLOC_DELAYED_CHUNK_MASK + 1];
					/* free pages cache */
	struct smallcache smallcache[MAX_SMALLCACHEABLE_SIZE];
	size_t bigcache_used;
	size_t bigcache_size;
	struct bigcache *bigcache;
	void *chunk_pages;
	size_t chunk_pages_used;
	uint32_t canary2;
	/*
	 * The pools' descriptors are laid out back to back, and the first
	 * fields of each (active, func: written on every call) used to
	 * share a cache line with the last of the one before (canary2:
	 * read on every allocation): false sharing between threads in
	 * different pools.  Keep a cache line between them.  (The block's
	 * placement stays randomised in steps of MALLOC_MINSIZE.)
	 */
	char obm_pad[OBM_CACHELINE];
};

static void unmap(struct dir_info *d, void *p, size_t sz, size_t clear);

/*
 * This structure describes a page worth of chunks.
 *
 * How many bits per u_short in the bitmap
 */
#define MALLOC_BITS		(NBBY * sizeof(u_short))
struct chunk_info {
	OBM_LIST_ENTRY(chunk_info) entries;
	void *page;			/* pointer to the page */
	/* number of shorts should add up to 8, check alloc_chunk_info() */
	u_short canary;
	u_short bucket;
	u_short free;			/* how many free chunks */
	u_short total;			/* how many chunks */
	u_short offset;			/* requested size table offset */
#define CHUNK_INFO_TAIL			3
	u_short bits[CHUNK_INFO_TAIL];	/* which chunks are free */
};

#define CHUNK_FREE(i, n) ((i)->bits[(n) / MALLOC_BITS] & \
    (1U << ((n) % MALLOC_BITS)))

struct malloc_readonly {
					/* Main bookkeeping information */
	struct dir_info *malloc_pool[OBM_MAX_POOLS];
	u_int	malloc_mutexes;		/* how much in actual use? */
	int	malloc_freecheck;	/* Extensive double free check */
	int	malloc_freeunmap;	/* mprotect free pages PROT_NONE? */
	int	def_malloc_junk;	/* junk fill? */
	int	malloc_realloc;		/* always realloc? */
	int	malloc_xmalloc;		/* xmalloc behaviour? */
	u_int	chunk_canaries;		/* use canaries after chunks? */
	uint64_t canary_key;		/* secret for canary bytes, OBM FIX (#2) */
	struct obm_reservoir *reservoir; /* per-pool random bytes */
	int	reservoir_wiped;	/* kernel zeroes them in fork children */
	atomic_int *settled;		/* OBM_NEW_CHILD and so on, OBM FIX (#69) */
	int	map_noreplace;		/* mmap flags: map here, never replace */
	int	randmap;		/* M: random placement of mappings */
	uintptr_t randmap_lo, randmap_hi; /* where (hi 0: nowhere) */
	u_int	def_maxcache;		/* free pages we cache */
	u_int	junk_loc;		/* variation in location of junk */
	size_t	malloc_guard;		/* use guard pages after allocations? */
	uint32_t malloc_canary;	/* Matched against ones in pool */
};


/* This object is mapped PROT_READ after initialisation to prevent tampering */
static union {
	struct malloc_readonly mopts;
	u_char _pad[MALLOC_PAGESIZE];
} malloc_readonly __attribute__((aligned(MALLOC_PAGESIZE)));
#define mopts	malloc_readonly.mopts

/* compile-time options: a program's own definition takes precedence */
OBM_EXPORT const char *const OBM_NAME(malloc_options) __attribute__((weak));

static OBM_NORETURN void wrterror(struct dir_info *d, const char *msg, ...)
    __attribute__((__format__ (printf, 2, 3)));

/*
 * OBM FIX (#16): what OpenBSD makes immutable with mimmutable(2) -- the
 * options page (option values, the table of pools), the block of pool
 * descriptors with its guard pages, each pool's cache arrays -- is
 * sealed where the kernel can: Linux 6.10+ mseal(2) (no mprotect,
 * munmap or mmap over it any more), FreeBSD's PROT_MAX (its protection
 * can never be raised: the options page stays read-only, and the guard
 * pages can at most be made readable, since PROT_MAX cannot say "none").
 * Elsewhere (NetBSD, whose PROT_MPROTECT works only in mmap; Solaris,
 * DragonFly) read-only remains plain PROT_READ, which any code that can
 * call mprotect() can undo.
 *
 * Refused is not an error: a kernel without mseal (ENOSYS), or a sandbox
 * that filters system calls (seccomp in containers and systemd services
 * fails one it does not know with EPERM or EACCES) leaves the process as
 * unsealed as one on such a kernel; aborting there killed every program.
 * Any other failure (EINVAL, ENOMEM: a bug) aborts.  After one refusal
 * nothing more is tried, and a fork child never seals (obm_seal_off): a
 * sandbox set up after startup may kill a process on an unknown system
 * call (SIGSYS), and only a child that resets a busy pool would seal.
 */
static int obm_seal_off;

static int
obm_seal_refused(int e)
{
	return e == ENOSYS || e == EPERM || e == EACCES;
}

static void
obm_seal(void *p, size_t len, int prot)
{
	int saved_errno = errno, r = 0;

	if (obm_seal_off)
		return;
#if defined(SYS_mseal)
	(void)prot;
	r = syscall(SYS_mseal, p, len, 0);
#elif defined(PROT_MAX)
	/*
	 * PROT_MAX(PROT_NONE) is 0, which means "no maximum": guard pages
	 * get read-only as theirs, so they can never be made writable.
	 */
	r = mprotect(p, len, prot | PROT_MAX(prot != PROT_NONE ? prot :
	    PROT_READ));
#else
	(void)p;
	(void)len;
	(void)prot;
#endif
#ifdef OBM_TEST_HOOKS
	if (getenv("OBM_TEST_SEAL_ERRNO") != NULL) {
		r = -1;
		errno = atoi(getenv("OBM_TEST_SEAL_ERRNO"));
	}
#endif
	if (r != 0 && obm_seal_refused(errno))
		obm_seal_off = 1;
	else if (r != 0)
		wrterror(NULL, "seal %p failed (errno %d)", p, errno);
	errno = saved_errno;
}

/* A block with a guard page on each side, read/write in between. */
static void
obm_seal_guarded(char *p, size_t len)
{
	obm_seal(p, MALLOC_PAGESIZE, PROT_NONE);
	obm_seal(p + MALLOC_PAGESIZE, len - 2 * MALLOC_PAGESIZE,
	    PROT_READ | PROT_WRITE);
	obm_seal(p + len - MALLOC_PAGESIZE, MALLOC_PAGESIZE, PROT_NONE);
}

/*
 * OBM FIX (#15), option M (on by default): every mapping made at no
 * particular address goes to a random one, as all mmap()s do on OpenBSD.
 * Linux and FreeBSD randomise only where the mapping area starts and
 * then pack mappings together: an overflow off the end of one large block
 * ran into the next, and one leaked address gave away the others.
 *
 * Mappings go to random pages inside a 64 MiB window, itself at a random
 * aligned place on the larger free side of where the kernel puts mappings
 * (obm_randmap_setup()), and the window moves every 256 mappings or when
 * two spots in it were taken.  Fully random addresses would cost a page
 * table page for nearly every mapping (as much again as the memory, for
 * one-page mappings) and leave the kernel unable to merge any of them.
 * Larger mappings get an address anywhere in the range.
 *
 * mmap() is asked for exactly that address and never to replace what is
 * there (mopts.map_noreplace); with no such flags it is only a hint.  A
 * few tries, then the kernel's choice: a crowded address space never fails
 * an allocation.  Linux's limit on the number of mappings can (it is then
 * reached sooner than without M, whose mappings the kernel can merge).
 */
#define OBM_RWIN_SHIFT		26		/* 64 MiB windows */
#define OBM_RWIN_USES		256		/* mappings per window */
#define OBM_RANDMAP_TRIES	4

static _Atomic(uintptr_t) obm_rwin;		/* current window, 0: none */
static atomic_uint obm_rwin_uses;
#ifdef OBM_TEST_HOOKS
static int obm_randmap_fail;
#endif

/* a uniformly random page in [lo, lo + n pages) */
static uintptr_t
obm_random_page(uintptr_t lo, uintptr_t n)
{
	uint64_t r = (uint64_t)obm_arc4random() << 32 | obm_arc4random();

	return lo + (uintptr_t)(r % n) * MALLOC_PAGESIZE;
}

/*
 * Where to place mappings.  A few probe mappings show where the kernel
 * maps (with ASLR they vary).  Linux maps from the top down: its mappings
 * start high, and the space from 4 GiB up to them is free.  FreeBSD maps
 * from the bottom up, starting just above the space it keeps for the data
 * segment (brk, up to 32 GB): the free space is above its mappings, and a
 * range below them put every mapping in the data segment's space.  So the
 * space below is used only when the kernel maps in the upper half of the
 * address space, and the space above otherwise.  The top of the address
 * space comes from the kernel too (obm_va_top()): FreeBSD 15 randomises
 * the main stack low, so the stack cannot mark it.  The range never holds
 * this thread's stack and its growth space.
 */
#define OBM_RANDMAP_PROBES	4
#ifndef OBM_VA_MAX_SHIFT		/* a test build lowers it */
#define OBM_VA_MAX_SHIFT	47
#endif

/* Whether the kernel maps a page at exactly a (and nothing was there). */
static int
obm_va_ok(uintptr_t a)
{
	void *p = mmap((void *)a, MALLOC_PAGESIZE, PROT_NONE,
	    MAP_ANON | MAP_PRIVATE | mopts.map_noreplace, -1, 0);

	if (p == MAP_FAILED)
		return 0;
	munmap(p, MALLOC_PAGESIZE);
	return (uintptr_t)p == a;
}

/*
 * The top of the address space, as the highest 64 MiB-aligned address
 * the kernel maps at, at most 2^47 (OBM_VA_MAX_SHIFT; some programs keep
 * tags in the upper bits of pointers): the highest power of two from
 * there down to 2^36,
 * then narrowed down between it and the next (NetBSD's top is just under
 * 2^47).  0 if none (the address only a hint, and ignored).
 */
static uintptr_t
obm_va_top(void)
{
	uintptr_t wsz = (uintptr_t)1 << OBM_RWIN_SHIFT, good = 0, bad, mid;
	int s, saved_errno = errno;

	for (s = OBM_VA_MAX_SHIFT; s >= 36; s--)
		if (obm_va_ok(((uintptr_t)1 << s) - wsz)) {
			good = ((uintptr_t)1 << s) - wsz;
			break;
		}
	if (good != 0 && s < OBM_VA_MAX_SHIFT) {
		bad = ((uintptr_t)1 << (s + 1)) - wsz;
		while (bad - good > wsz) {
			mid = good + (((bad - good) / 2) & ~(wsz - 1));
			if (obm_va_ok(mid))
				good = mid;
			else
				bad = mid;
		}
	}
	errno = saved_errno;
	return good;
}

/*
 * OBM FIX (#19): the space the data segment may still grow into: from
 * the break up by the data size limit (the hard one where finite, since
 * a program may raise its soft limit; else the soft one; else 4 GiB).
 * Where programs sit above 4 GiB (NetBSD aarch64: 8 GiB, a 64 GiB hard
 * limit; Linux PIE), that space was inside the range and mappings there
 * would stop sbrk() early.  [0, 0) where there is no sbrk().
 */
static void
obm_data_space(uintptr_t *a, uintptr_t *b)
{
	*a = *b = 0;
#if OBM_HAVE_SBRK
	{
		uintptr_t lim = (uintptr_t)4 << 30, cap = (uintptr_t)1 << 40;
		struct rlimit rl;
		void *brk0 = sbrk(0);

		if (brk0 == (void *)-1)
			return;
		if (getrlimit(RLIMIT_DATA, &rl) == 0) {
			if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < cap)
				lim = (uintptr_t)rl.rlim_max;
			else if (rl.rlim_cur != RLIM_INFINITY &&
			    rl.rlim_cur < cap)
				lim = (uintptr_t)rl.rlim_cur;
		}
		*a = (uintptr_t)brk0;
		*b = *a + lim;
	}
#endif
}

/* Keep the larger part of [*lo, *hi) outside [a, b), window-aligned. */
static void
obm_range_avoid(uintptr_t *lo, uintptr_t *hi, uintptr_t a, uintptr_t b,
    uintptr_t wsz)
{
	uintptr_t below, above;

	if (a >= b || b <= *lo || a >= *hi)
		return;
	a &= ~(wsz - 1);
	b = (b + wsz - 1) & ~(wsz - 1);
	below = a > *lo ? a - *lo : 0;
	above = *hi > b ? *hi - b : 0;
	if (below >= above)
		*hi = a > *lo ? a : *lo;
	else
		*lo = b;
}

/*
 * The same for the space from a to b that the data segment may grow into, but
 * at most half of the range.  OBM FIX (#55): where addresses have 39 bits, a
 * limit on the data segment of 256 GiB and more, which allows no more than no
 * limit does, took all of it, and option M was off without a word.
 */
static void
obm_range_avoid_data(uintptr_t *lo, uintptr_t *hi, uintptr_t a, uintptr_t b,
    uintptr_t wsz)
{
	uintptr_t from = a > *lo ? a : *lo;

	if (*hi > *lo && b > from && b - from > (*hi - *lo) / 2)
		b = from + (*hi - *lo) / 2;
	obm_range_avoid(lo, hi, a, b, wsz);
}

/*
 * The same for the stack that holds the address here, and may grow by gap; with
 * 4 GiB to spare below that.  OBM FIX (#60): also where the stack itself lies
 * just above the range (obm_va_top() leaves out the last 64 MiB): the space
 * it grows into was then in the range.  At most half of the range, as above:
 * the limit on the stack may be as large as the address space.
 */
static void
obm_range_avoid_stack(uintptr_t *lo, uintptr_t *hi, uintptr_t here,
    uintptr_t gap, uintptr_t wsz)
{
	uintptr_t a, to = here < *hi ? here : *hi;

	gap += (uintptr_t)4 << 30;
	a = here > gap ? here - gap : 0;
	if (*hi > *lo && to > a && to - a > (*hi - *lo) / 2)
		a = to - (*hi - *lo) / 2;
	obm_range_avoid(lo, hi, a, here + 2 * wsz, wsz);
}

static void
obm_randmap_setup(void)
{
	uintptr_t wsz = (uintptr_t)1 << OBM_RWIN_SHIFT, kmin = UINTPTR_MAX;
	uintptr_t kmax = 0, lo4 = (uintptr_t)1 << 32;
	uintptr_t here = (uintptr_t)&kmin, gap, top, lo, hi, da, db;
	void *k[OBM_RANDMAP_PROBES];
	struct rlimit rl;
	int i, n = 0;

	mopts.randmap_lo = mopts.randmap_hi = 0;
	for (i = 0; i < OBM_RANDMAP_PROBES; i++) {
		k[i] = mmap(NULL, MALLOC_PAGESIZE, PROT_NONE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (k[i] == MAP_FAILED)
			break;
		n++;
		if ((uintptr_t)k[i] < kmin)
			kmin = (uintptr_t)k[i];
		if ((uintptr_t)k[i] > kmax)
			kmax = (uintptr_t)k[i];
	}
	for (i = 0; i < n; i++)
		munmap(k[i], MALLOC_PAGESIZE);
	top = obm_va_top();
	if (n == 0 || top == 0)
		return;
	/* the kernel maps above the 2^47 cap (aarch64, 48-bit): all below it */
	if (kmin > top)
		kmin = top;
	kmin &= ~(wsz - 1);
	kmax = (kmax + 2 * wsz) & ~(wsz - 1);
	if (kmin - lo4 > top - kmin && kmin > lo4) {
		lo = lo4;		/* the kernel maps high: below it */
		hi = kmin;
	} else {
		lo = kmax;		/* the kernel maps low: above it */
		hi = top;
	}
	/* not the space the data segment (brk) may grow into */
	obm_data_space(&da, &db);
	obm_range_avoid_data(&lo, &hi, da, db, wsz);
	/* not this thread's stack, nor its growth (at least 512 MiB) */
	gap = (uintptr_t)512 << 20;
	if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_max != RLIM_INFINITY &&
	    rl.rlim_max > gap && rl.rlim_max < ((uintptr_t)1 << 40))
		gap = (uintptr_t)rl.rlim_max;
	obm_range_avoid_stack(&lo, &hi, here, gap, wsz);
	if (hi > lo && hi - lo >= 4 * wsz) {
		mopts.randmap_lo = lo;
		mopts.randmap_hi = hi;
	}
}

/*
 * OBM FIX (#17): with only a hint (no never-replace flag: NetBSD,
 * DragonFly), only the exact address counts; anything else is unmapped
 * and the next spot tried.  DragonFly ignores a plain hint below where it
 * puts its own mappings and packs the mapping after the last one, so
 * option M silently did nothing there; MAP_TRYFIXED (DragonFly, NetBSD)
 * asks it to follow the hint wherever it is free.
 */
#if defined(MAP_TRYFIXED)
#define OBM_MAP_TRYFIXED	MAP_TRYFIXED
#else
#define OBM_MAP_TRYFIXED	0
#endif

static void *
obm_randmap(size_t len, int prot, int flags, int fd, off_t off)
{
	uintptr_t lo = mopts.randmap_lo, hi = mopts.randmap_hi;
	uintptr_t win, a, wsz = (uintptr_t)1 << OBM_RWIN_SHIFT;
	void *p;
	int t;

	if (!mopts.randmap || hi == 0 || len == 0 || len > (hi - lo) / 2)
		return MAP_FAILED;
#ifdef OBM_TEST_HOOKS
	if (obm_randmap_fail)
		return MAP_FAILED;
#endif
	for (t = 0; t < OBM_RANDMAP_TRIES; t++) {
		if (len > wsz / 2)
			a = obm_random_page(lo, (hi - lo - len) /
			    MALLOC_PAGESIZE);
		else {
			win = atomic_load_explicit(&obm_rwin,
			    memory_order_relaxed);
			/*
			 * A new window: none yet, used up, or crowded (two
			 * spots in it taken; one taken spot is no reason).
			 * Windows are aligned, so that each needs at most
			 * 32 page table pages.
			 */
			if (win == 0 || t > 1 ||
			    (t == 0 && atomic_fetch_add_explicit(
			    &obm_rwin_uses, 1, memory_order_relaxed) %
			    OBM_RWIN_USES == 0)) {
				win = obm_random_page(lo, (hi - lo - wsz) /
				    MALLOC_PAGESIZE) & ~(wsz - 1);
				atomic_store_explicit(&obm_rwin, win,
				    memory_order_relaxed);
			}
			a = obm_random_page(win, (wsz - len) /
			    MALLOC_PAGESIZE + 1);
		}
		p = mmap((void *)a, len, prot, flags | mopts.map_noreplace |
		    OBM_MAP_TRYFIXED, fd, off);
		if (p == (void *)a)
			return p;
		/* a hint the kernel did not follow: not random (OBM FIX #17) */
		if (p != MAP_FAILED)
			munmap(p, len);
	}
	return MAP_FAILED;
}

/*
 * Pool locks: OpenBSD's _MALLOC_LOCK(n), here plain pthread mutexes.
 * Locking a mutex does not allocate in any supported C library.
 *
 * obm_held has bit n set while this thread holds (or waits for) pool
 * lock n.  Taking a lock this thread already holds -- malloc re-entered
 * from a signal handler, say -- aborts with "recursive call" instead of
 * deadlocking (OTTO FIX #8).  Upstream's own check (d->active) only runs
 * after the lock is taken.
 *
 * fork() takes none of these locks (OBM FIX #4).  The C library takes
 * its own internal locks inside fork(), after the fork handlers have
 * run, and it calls malloc while holding them: getline() holds its
 * stream's lock, fflush(NULL) the stream list lock, NSS its database
 * lock.  A fork handler that held the pool locks closed a cycle with
 * those and deadlocked (glibc and musl alike).  Instead, each pool's
 * "busy" flag is set while its lock is held, and a fork child resets
 * every pool that was busy at the moment of the fork (its state may be
 * half-updated), in place: see obm_atfork_child().
 *
 * The flag is set after the lock is taken and before anything in the
 * pool changes, and cleared after the last change and before unlock,
 * with release ordering.  A child (which sees memory page by page as it
 * was when fork copied it, other threads' later writes going to their
 * own copies) therefore sees either busy, or a pool no one is changing.
 */
/* Each mutex and its flag alone on a cache line: see OBM_CACHELINE. */
union obm_mutex {
	struct {
		pthread_mutex_t	m;
		atomic_int	busy;		/* the lock is held */
	} s;
	char		pad[OBM_CACHELINE];
};
_Static_assert(sizeof(((union obm_mutex *)0)->s) <= OBM_CACHELINE,
    "pthread_mutex_t is larger than OBM_CACHELINE");

#define OBM_MI		{ { PTHREAD_MUTEX_INITIALIZER, 0 } }
#define OBM_MUTEX4	OBM_MI, OBM_MI, OBM_MI, OBM_MI
static union obm_mutex obm_mutexes[OBM_MAX_POOLS]
    __attribute__((__aligned__(OBM_CACHELINE))) = {
	OBM_MUTEX4, OBM_MUTEX4, OBM_MUTEX4, OBM_MUTEX4,
	OBM_MUTEX4, OBM_MUTEX4, OBM_MUTEX4, OBM_MUTEX4,
};
#if OBM_MAX_POOLS != 32
#error "obm_mutexes needs OBM_MAX_POOLS initialisers"
#endif

OBM_THREAD_VAR(uint32_t, obm_held);

/*
 * Set on the thread that holds every pool lock across fork()
 * (obm_zone_fork_prepare()): that thread may still allocate, without
 * taking the locks again.  See there.
 */
#if OBM_MALLOC_ZONE
OBM_THREAD_VAR(int, obm_fork_owner);
#define obm_fork_holds()	(obm_tget(obm_fork_owner) != 0)
#else
#define obm_fork_holds()	0
#endif

/*
 * Pools replaced in a fork child because they were busy at the fork (bit
 * n: pool n): memory from the old ones may still be in use, and is only
 * ever leaked.  0 in a process that never had to.
 */
static uint32_t obm_lost;
/* the block of pool descriptors, guard pages included (its address only
 * for a test hook: clang 23 warns of a variable that nothing reads) */
#ifdef OBM_TEST_HOOKS
static void *obm_pool_block;
#endif
static size_t obm_pool_block_len;

/*
 * Mutexes and cancellation, only once the threads library can be used
 * (obm_threads_ready(): FreeBSD's static programs, early on).  Before
 * then this is the only thread, so there is nothing to lock out.  OBM FIX
 * (#10).
 */
static void obm_lock_failed(const char *, int) __attribute__((__noreturn__,
    __noinline__, __cold__));

static inline void
obm_mutex_lock(pthread_mutex_t *m)
{
	int r;

	/*
	 * OBM FIX (#70): it can fail (FreeBSD's allocates at a lock's first
	 * use), and two threads then worked in one pool.
	 */
	if (obm_threads_ready() && (r = pthread_mutex_lock(m)) != 0)
		obm_lock_failed("cannot take a lock", r);
}

static inline void
obm_mutex_unlock(pthread_mutex_t *m)
{
	if (obm_threads_ready())
		pthread_mutex_unlock(m);
}


/*
 * OBM FIX (#3): the index comes from the pool descriptor (d->mutex),
 * writable memory; if corruption changed it, don't index obm_mutexes[]
 * (or the per-pool generators) out of bounds with it.
 */
static inline void
obm_check_index(int n)
{
	if ((u_int)n >= OBM_MAX_POOLS)
		wrterror(NULL, "bad pool index %d", n);
}

/*
 * OBM FIX (#69): a fork child has to be put in order before it allocates
 * (obm_child_reset()).  The library's fork handler does that, but another
 * library's may run before it and allocate, and a child made past libc's
 * fork() runs no handler: it waited for ever for a lock whose holder is not
 * in the child.  The kernel zeroes *mopts.settled in a fork child, so the
 * first lock taken there tells.  Where it cannot, only the handler does it.
 * The odd values are those in which the pools can be used.
 */
#define OBM_NEW_CHILD		0	/* zeroed by the kernel */
#define OBM_SETTLED		1	/* by setup, or not zeroed */
#define OBM_SETTLING		2	/* a thread is putting them in order */
#define OBM_SETTLED_CHILD	3	/* that is done */

static void obm_early_child(void) __attribute__((__noinline__, __cold__));

static void
obm_lock_failed(const char *what, int error)
{
	wrterror(NULL, "%s: error %d", what, error);
}

static inline int
obm_is_new_child(void)
{
	return mopts.settled != NULL && (atomic_load_explicit(mopts.settled,
	    memory_order_acquire) & 1) == 0;
}

/* for obm_lock() and obm_lock_pool(), which look for a new child first */
static inline void
obm_lock_index(int n)
{
	uint32_t bit;

	bit = (uint32_t)1 << n;
	if (obm_tget(obm_held) & bit)
		wrterror(obm_is_ready() ? mopts.malloc_pool[n] : NULL,
		    "recursive call");
	obm_tset(obm_held, obm_tget(obm_held) | bit);
	if (!obm_fork_holds())
		obm_mutex_lock(&obm_mutexes[n].s.m);
	atomic_store_explicit(&obm_mutexes[n].s.busy, 1, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);	/* busy, then changes */
}

static inline void
obm_lock(int n)
{
	obm_check_index(n);
	if (obm_is_new_child())
		obm_early_child();
	obm_lock_index(n);
}

/*
 * OBM FIX (#3): ... and a pool's index must be its own: another valid
 * index would make two pools share a lock and a random generator.  The
 * table of pools is in the read-only options page.
 */
static inline int
obm_pool_index(struct dir_info *d)
{
	int n = d->mutex;

	obm_check_index(n);
	if (mopts.malloc_pool[n] != d)
		wrterror(NULL, "bad pool index %d", n);
	return n;
}

static inline void
obm_unlock(int n)
{
	obm_check_index(n);
	/* the changes, then not busy */
	atomic_store_explicit(&obm_mutexes[n].s.busy, 0, memory_order_release);
	if (!obm_fork_holds())
		obm_mutex_unlock(&obm_mutexes[n].s.m);
	obm_tset(obm_held, obm_tget(obm_held) & ~((uint32_t)1 << n));
}

/*
 * In a new child another thread may be setting this very pool up anew: its
 * index is 0 for a moment.  So wait for that before reading it (OBM FIX #69).
 */
static inline void
obm_lock_pool(struct dir_info *d)
{
	if (obm_is_new_child())
		obm_early_child();
	obm_lock_index(obm_pool_index(d));
}

#define obm_unlock_pool(d)	obm_unlock(obm_pool_index(d))

/*
 * Random bytes for the pools.  Upstream refills each pool's 32-byte
 * d->rbytes straight from arc4random, which has one lock for the whole
 * process: threads allocating in different pools still queued on it.
 * Each pool now runs its own ChaCha20 generator (obm_rng_buf(), the
 * arc4random construction), used only with that pool's lock held.  It
 * visits the shared generator only to seed itself, after 1 to 2 MiB.
 *
 * Fork: a child must not reuse the parent's state, or it would make the
 * same random choices.  The generators live in one mapping that the
 * kernel zeroes in fork children (zeroed: reseed), and the fork handler
 * clears them too.  Where the kernel can't, a child that skipped the
 * handlers (a raw clone) is caught by the owner's pid.
 *
 * The mapping has a guard page on each side, is kept out of core dumps,
 * and its address lives in the read-only options page.  It is sealed like
 * the pool descriptors, where OpenBSD keeps these bytes (OBM FIX #31);
 * sealed memory is still wiped in fork children.
 */
struct obm_reservoir {
	pid_t		pid;		/* owner, if the kernel can't wipe */
	/*
	 * OBM FIX (#5): upstream keeps this batch in the pool descriptor,
	 * which fork copies: every fork child began by making its parent's
	 * next random choices.  Here it is wiped with the rest (left == 0:
	 * empty).
	 */
	u_char		left;		/* unused bytes at the end of rbytes */
	u_char		rbytes[32];	/* the batch getrbyte() hands out */
	_Atomic uint64_t thread_key;	/* pool 1's only: obm_pool_key */
	atomic_int	settled;	/* pool 0's only: mopts.settled */
	struct obm_rng	rng;
} __attribute__((__aligned__(OBM_CACHELINE)));

#define OBM_RESERVOIRS_SIZE \
	PAGEROUND(mopts.malloc_mutexes * sizeof(struct obm_reservoir))

static atomic_ulong obm_random_refills;	/* for the tests */

/* From omalloc_init(), before the options page becomes read-only. */
static void
obm_reservoir_setup(void)
{
	size_t sz = OBM_RESERVOIRS_SIZE;
	char *p;

	p = MMAPNONE(sz + 2 * MALLOC_PAGESIZE, OBM_MAP_CONCEAL);
	if (p == MAP_FAILED)
		wrterror(NULL, "reservoir mmap failed");
	if (mprotect(p + MALLOC_PAGESIZE, sz, PROT_READ | PROT_WRITE))
		wrterror(NULL, "reservoir mprotect failed");
	mopts.reservoir = (struct obm_reservoir *)(p + MALLOC_PAGESIZE);
	mopts.reservoir_wiped = obm_wipe_on_fork(mopts.reservoir, sz) == 0;
#if !OBM_MALLOC_ZONE	/* there the forking thread holds every lock */
	if (mopts.reservoir_wiped) {
		mopts.settled = &mopts.reservoir[0].settled;
		atomic_store_explicit(mopts.settled, OBM_SETTLED,
		    memory_order_relaxed);
	}
#endif
	obm_seal_guarded(p, sz + 2 * MALLOC_PAGESIZE);	/* OBM FIX (#31) */
}

/*
 * Pool i's random state; the caller holds pool i's lock.  Where the
 * kernel can't wipe it in fork children, it is discarded when this is
 * not the process that filled it (a child the fork handler missed).
 */
#if OBM_NODUMP_AGAIN
static void	obm_nodump_again(int);
#endif

static struct obm_reservoir *
obm_pool_reservoir(int i)
{
	struct obm_reservoir *r;

	if ((u_int)i >= mopts.malloc_mutexes)	/* OBM FIX (#3) */
		wrterror(NULL, "bad pool index %d", i);
	r = &mopts.reservoir[i];
	if (!mopts.reservoir_wiped) {
		pid_t pid = getpid();

		if (r->pid != pid) {
			obm_explicit_bzero(r, sizeof(*r));
			r->pid = pid;
#if OBM_NODUMP_AGAIN
			/* a child that ran no fork handlers, perhaps */
			obm_nodump_again(1);
#endif
		}
	}
	return r;
}

/* n random bytes from r's own generator. */
static void
obm_pool_fill(struct obm_reservoir *r, void *buf, size_t n)
{
	if (obm_rng_buf(&r->rng, buf, n))
		atomic_fetch_add_explicit(&obm_random_refills, 1,
		    memory_order_relaxed);
}

/*
 * In a fork child: nothing of the parent's.  Only
 * *mopts.settled stays: zero there tells other threads that nobody has put
 * the child in order yet, and one would start on it as well.
 */
static void
obm_reservoirs_forked(void)
{
	char *p = (char *)mopts.reservoir, *w = (char *)mopts.settled;
	size_t n;

	if (p == NULL)
		return;
	if (w != NULL) {
		n = (size_t)(w - p);
		obm_explicit_bzero(p, n);
		p = w + sizeof(*mopts.settled);
		n = OBM_RESERVOIRS_SIZE - n - sizeof(*mopts.settled);
	} else
		n = OBM_RESERVOIRS_SIZE;
	obm_explicit_bzero(p, n);
}

/*
 * Which pool a thread allocates from.  OpenBSD takes the kernel's thread
 * id modulo the number of pools, and its kernel picks thread ids at
 * random, so nobody can tell which threads will share a pool.  OBM FIX
 * (#32): sequential numbers, as used here before, told: the first and the
 * eighth thread always did.
 *
 * Threads now go to the pools in rounds.  A round is as many threads as
 * there are pools for them, and uses each pool once, in a random order of
 * its own.  So they stay evenly spread, which chance alone (OpenBSD's way)
 * does not do.  The order comes from obm_pool_key, a secret of this
 * process, and not straight from the pool's generator: choosing a pool
 * comes before any lock is taken, so a signal handler that allocates may
 * interrupt it.  Only the first thread here draws random bytes, for the
 * key, with pool 1 locked as malloc() would (a handler that interrupts
 * that gets malloc's "recursive call").  0: no key yet.  The key is kept
 * with pool 1's random state, so a fork child, whose siblings must not
 * share it, finds it wiped and draws its own.
 */
#define obm_pool_key	(mopts.reservoir[1].thread_key)
/* 0: no pool yet; else the number of this thread's pool, 1 and up */
OBM_THREAD_VAR(unsigned int, obm_my_pool);

/* the splitmix64 finaliser */
static inline uint64_t
obm_mix64(uint64_t x)
{
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static __attribute__((__noinline__)) unsigned int
obm_new_thread_pool(void)
{
	static atomic_uint threads;
	unsigned int n = mopts.malloc_mutexes - 1, seq, i, j;
	u_char order[OBM_MAX_POOLS], t;
	uint64_t key, x;

	key = atomic_load_explicit(&obm_pool_key, memory_order_relaxed);
	if (key == 0) {
		obm_lock(1);
		key = atomic_load_explicit(&obm_pool_key,
		    memory_order_relaxed);
		while (key == 0)
			obm_pool_fill(obm_pool_reservoir(1), &key,
			    sizeof(key));
		atomic_store_explicit(&obm_pool_key, key,
		    memory_order_relaxed);
		obm_unlock(1);
	}
	seq = atomic_fetch_add_explicit(&threads, 1, memory_order_relaxed);

	/* this round's order (Fisher and Yates' shuffle) */
	x = obm_mix64(key ^ obm_mix64((uint64_t)(seq / n) + 1));
	for (i = 0; i < n; i++)
		order[i] = i;
	for (i = n - 1; i > 0; i--) {
		x += 0x9e3779b97f4a7c15ULL;
		j = obm_mix64(x) % (i + 1);
		t = order[i];
		order[i] = order[j];
		order[j] = t;
	}
	return 1 + order[seq % n];		/* pool 0: malloc_conceal() */
}

/*
 * The calling thread's pool; 0 until obm_init() has run.  A thread that has
 * one saw obm_ready set when it got it, so it need not look again.
 */
static inline unsigned int
obm_thread_pool(void)
{
	unsigned int n = obm_tget(obm_my_pool);

	if (n == 0) {
		if (!obm_is_ready())
			return 0;
		n = obm_new_thread_pool();
		obm_tset(obm_my_pool, n);
	}
	if (n >= mopts.malloc_mutexes)		/* overwritten */
		wrterror(NULL, "bad pool index %u", n);
	return n;
}

/*
 * Test hooks: only in the test builds (-DOBM_TEST_HOOKS), never in the
 * library as installed.  They read and change internals.
 */
#ifdef OBM_TEST_HOOKS
/*
 * Test hook (hidden): the number of pools, and for pool i (if 0 <= i <
 * that) the address of its mutex and the span of its descriptor in use.
 */
OBM_HIDDEN int	obm_test_pool_layout(int, uintptr_t *);

int
obm_test_pool_layout(int i, uintptr_t *out)
{
	struct dir_info *d;

	if (!obm_is_ready())
		return 0;
	if (i >= 0 && (u_int)i < mopts.malloc_mutexes) {
		d = mopts.malloc_pool[i];
		out[0] = (uintptr_t)&obm_mutexes[d->mutex].s.m;
		out[1] = (uintptr_t)d;
		out[2] = (uintptr_t)&d->canary2 + sizeof(d->canary2);
	}
	return (int)mopts.malloc_mutexes;
}

/* Test hook (hidden): the pool this thread allocates from (1 and up). */
OBM_HIDDEN int	obm_test_thread_pool(void);

int
obm_test_thread_pool(void)
{
	return obm_thread_pool();
}

/* Test hook (hidden): overwrite this thread's pool number, the same. */
OBM_HIDDEN void	obm_test_set_thread_pool(unsigned);

void
obm_test_set_thread_pool(unsigned n)
{
	obm_tset(obm_my_pool, n);
}

/* Test hook (hidden): the pools findpool() has looked into so far. */
OBM_HIDDEN long	obm_test_pools_searched(void);

static atomic_long obm_pools_searched;

long
obm_test_pools_searched(void)
{
	return atomic_load_explicit(&obm_pools_searched, memory_order_relaxed);
}

/* Test hook (hidden): overwrite pool i's lock index, as corruption might. */
OBM_HIDDEN void	obm_test_set_pool_index(int, int);

void
obm_test_set_pool_index(int i, int value)
{
	if (obm_is_ready() && i >= 0 && (u_int)i < mopts.malloc_mutexes)
		mopts.malloc_pool[i]->mutex = value;
}

/*
 * Test hook (hidden): mark the calling thread's pool busy (on = 1), as
 * if another thread were inside it (busy flag set, re-entry count
 * raised), or not (0).
 */
OBM_HIDDEN void	obm_test_mark_busy(int);

void
obm_test_mark_busy(int on)
{
	struct dir_info *d;

	if (!obm_is_ready())
		return;
	d = mopts.malloc_pool[obm_thread_pool()];
	/* as a thread inside: busy, and the pool's re-entry count raised */
	if (on)
		d->active++;
	else if (d->active > 0)
		d->active--;
	atomic_store_explicit(&obm_mutexes[d->mutex].s.busy, on,
	    memory_order_release);
}

/*
 * Test hook (hidden): take the lock of the pool this thread allocates from,
 * as at the start of malloc(), and keep it (static_lock_reentry).
 */
OBM_HIDDEN void	obm_test_lock_pool(void);

void
obm_test_lock_pool(void)
{
	obm_lock_pool(mopts.malloc_pool[obm_thread_pool()]);
}

/*
 * Test hooks (hidden): the allocator's pthread_self() (obm_port.h).  With
 * OBM_TEST_SELF_ALLOCS set, its first call allocates before it returns, as
 * MidnightBSD's libthr does while it sets itself up (and, as there, it
 * counts as set up only once that allocation has returned).
 * obm_test_self_allocs() says how many times it allocated, and
 * obm_test_self_calls() how many times it was called.  While it is
 * setting up, any pthread call the library makes aborts
 * (obm_test_pthread_call(), from the macros in obm_port.h): libthr would
 * start its setup again.
 */
OBM_HIDDEN int	obm_test_self_allocs(void);

static _Atomic int obm_self_allocs = -1;	/* -1: not read yet */
static void *volatile obm_self_kept;	/* written only: it keeps a block */
static volatile int obm_self_setting_up;
static _Atomic long obm_self_calls;

/*
 * Test hook (hidden): when the library next makes the pthread call fn (as
 * obm_port.h's macros name it), do() runs first, if not NULL, and the call
 * then fails if fails is set.  Once only, and for one thread at a time.
 */
OBM_HIDDEN void	obm_test_on_pthread_call(const char *fn, void (*)(void), int);

/*
 * Test hook (hidden): 1: the threads library is not ready yet, and must not be
 * used, as in FreeBSD's static programs early on; 0: it is.
 */
OBM_HIDDEN void	obm_test_threads_late(int);

static int obm_self_late;

void
obm_test_threads_late(int late)
{
	obm_self_late = late;
#if OBM_THREADS_LATE
	atomic_store_explicit(&obm_threads_up, !late, memory_order_relaxed);
#endif
}

static _Atomic(const char *) obm_call_fn;
static void (*volatile obm_call_do)(void);
static volatile int obm_call_fails;

void
obm_test_on_pthread_call(const char *fn, void (*f)(void), int fails)
{
	obm_call_do = f;
	obm_call_fails = fails;
	atomic_store(&obm_call_fn, fn);
}

int
obm_test_pthread_call(const char *fn)
{
	const char *want;
	int fails;

	if (obm_self_setting_up || obm_self_late) {
		obm_errf("%s: %s called while the threads library was being "
		    "set up\n", obm_progname(), fn);
		abort();
	}
	want = atomic_load(&obm_call_fn);	/* other threads clear it */
	if (want == NULL || strcmp(want, fn) != 0)
		return 0;
	fails = obm_call_fails;
	if (!atomic_compare_exchange_strong(&obm_call_fn, &want, NULL))
		return 0;		/* another thread's call was first */
	if (obm_call_do != NULL)
		obm_call_do();		/* may ask for another call */
	return fails;
}

/* Test hook (hidden): nanosleep() fails from now on, as in some sandboxes. */
OBM_HIDDEN void	obm_test_no_abort(int);
int obm_abort_exits;

/*
 * From now on the C library's abort() is not reached.  1: _exit(9) instead; 2:
 * a trap that comes again when a handler returns, as in glibc before 2.41.
 */
void
obm_test_no_abort(int how)
{
	obm_abort_exits = how;
}

void
obm_test_old_abort(void)
{
	__builtin_trap();
}

OBM_HIDDEN void	obm_test_no_sleep(void);
int obm_sleep_refused;

void
obm_test_no_sleep(void)
{
	obm_sleep_refused = 1;
}

/* Test hook (hidden): the library's clock goes on by so many ns at each look. */
OBM_HIDDEN void	obm_test_clock(long);
long obm_clock_step = -1;

void
obm_test_clock(long ns)
{
	obm_clock_step = ns;
}

int
obm_test_time(struct timespec *t)
{
	static long now;

	now += obm_clock_step;
	t->tv_sec = 1000;
	t->tv_nsec = now;
	return 0;
}

/* Test hook (hidden): the pools that a fork child has set aside, as bits. */
OBM_HIDDEN uint32_t	obm_test_lost(void);

uint32_t
obm_test_lost(void)
{
	return obm_lost;
}

/*
 * Test hook (hidden): in the next fork child, as if the kernel had said it
 * would zero the random state and had not.
 */
OBM_HIDDEN void	obm_test_not_wiped(void);
static int obm_unwiped;

void
obm_test_not_wiped(void)
{
	obm_unwiped = 1;
}

/* Test hook (hidden): take the lock that setup takes. */
OBM_HIDDEN void	obm_test_lock_init(void);
static pthread_mutex_t obm_init_lock;

void
obm_test_lock_init(void)
{
	obm_mutex_lock(&obm_init_lock);
}

pthread_t
obm_test_pthread_self(void)
{
	int s = atomic_load_explicit(&obm_self_allocs, memory_order_relaxed);

	atomic_fetch_add_explicit(&obm_self_calls, 1, memory_order_relaxed);
	if (obm_self_late)
		return (pthread_t)0;
	if (s < 0) {
		s = getenv("OBM_TEST_SELF_ALLOCS") != NULL ? 0 : 2;
		atomic_store_explicit(&obm_self_allocs, s,
		    memory_order_relaxed);
	}
	if (s == 0) {
		obm_self_setting_up = 1;
		obm_self_kept = calloc(1, 64);	/* kept, as libthr does */
		obm_self_setting_up = 0;
		atomic_store_explicit(&obm_self_allocs, 1,
		    memory_order_relaxed);
	}
	return pthread_self();
}

OBM_HIDDEN long	obm_test_self_calls(void);

long
obm_test_self_calls(void)
{
	return atomic_load_explicit(&obm_self_calls, memory_order_relaxed);
}

int
obm_test_self_allocs(void)
{
	int s = atomic_load_explicit(&obm_self_allocs, memory_order_relaxed);

	return s == 1 ? 1 : 0;
}

/*
 * Test hook (hidden): each yield in fork()'s wait for busy pools also
 * sleeps ms milliseconds (0: no sleep), as a yield may on a busy system.
 */
OBM_HIDDEN void	obm_test_slow_yield(unsigned);

static unsigned obm_slow_yield_ms;

void
obm_test_slow_yield(unsigned ms)
{
	obm_slow_yield_ms = ms;
}

/*
 * Test hook (hidden): what is sealed, out[0..5]: the options page and its
 * length, the block of pool descriptors (guard pages included) and its
 * length, the pools' random state (the same); out[6], the size of one
 * pool's random state; and out[7..8] the process-wide generator's state (the
 * same; 0: the C library's is used).
 */
OBM_HIDDEN void	obm_test_sealed_areas(uintptr_t *);

void
obm_test_sealed_areas(uintptr_t *out)
{
	out[0] = (uintptr_t)&malloc_readonly;
	out[1] = sizeof(malloc_readonly);
	out[2] = (uintptr_t)obm_pool_block;
	out[3] = obm_pool_block_len;
	out[4] = (uintptr_t)mopts.reservoir - MALLOC_PAGESIZE;
	out[5] = OBM_RESERVOIRS_SIZE + 2 * MALLOC_PAGESIZE;
	out[6] = sizeof(struct obm_reservoir);
	out[7] = (uintptr_t)obm_random_area((size_t *)&out[8]);
}

/*
 * Test hook (hidden): the ten secret words (key and nonce) that this
 * thread's pool draws its random bytes with.
 */
OBM_HIDDEN void	obm_test_pool_key(uint32_t *);

void
obm_test_pool_key(uint32_t *out)
{
	uint32_t *w = mopts.reservoir[obm_thread_pool()].rng.chacha;

	memcpy(out, w + 4, 8 * sizeof(*w));
	memcpy(out + 8, w + 14, 2 * sizeof(*w));
}

/*
 * Test hook (hidden): overwrite how many random bytes this thread's pool has
 * left, as corruption might: those already drawn (0), or those in its
 * generator (1).  2: none, and the generator needs a new seed.
 */
OBM_HIDDEN void	obm_test_spoil_random(int);

void
obm_test_spoil_random(int which)
{
	struct obm_reservoir *r = &mopts.reservoir[obm_thread_pool()];

	if (which == 0) {
		r->left = sizeof(r->rbytes) + 1;
	} else if (which == 2) {
		r->left = 0;
		r->rng.have = 0;
		r->rng.count = 0;
	} else {
		r->left = 0;
		r->rng.have = sizeof(r->rng.buf) + 1;
	}
}

/*
 * Test hook (hidden): the same for a stack that holds the address here and may
 * grow by gap.
 */
OBM_HIDDEN void	obm_test_stack_cut(uintptr_t *, uintptr_t, uintptr_t);

void
obm_test_stack_cut(uintptr_t *out, uintptr_t here, uintptr_t gap)
{
	obm_range_avoid_stack(&out[0], &out[1], here, gap,
	    (uintptr_t)1 << OBM_RWIN_SHIFT);
}

/*
 * Test hook (hidden): what is left of the range from out[0] to out[1] for
 * random placement if the data segment may grow by lim from brk0.
 */
OBM_HIDDEN void	obm_test_data_cut(uintptr_t *, uintptr_t, uintptr_t);

void
obm_test_data_cut(uintptr_t *out, uintptr_t brk0, uintptr_t lim)
{
	obm_range_avoid_data(&out[0], &out[1], brk0, brk0 + lim,
	    (uintptr_t)1 << OBM_RWIN_SHIFT);
}

/* Test hook (hidden): the set-ID test's answer. */
OBM_HIDDEN int	obm_test_issetugid(void);

int
obm_test_issetugid(void)
{
	return obm_issetugid();
}

/* Test hook (hidden): where pool i's cache arrays start, NULL if none. */
OBM_HIDDEN void	*obm_test_cache_arrays(unsigned);

void *
obm_test_cache_arrays(unsigned i)
{
	return mopts.malloc_pool[i]->smallcache[0].pages;
}

/*
 * Test hook (hidden): the slots in this thread's table of pages and large
 * blocks, out[0], and how many of them are free, out[1].
 */
OBM_HIDDEN void	obm_test_table(size_t *);

void
obm_test_table(size_t *out)
{
	struct dir_info *d = mopts.malloc_pool[obm_thread_pool()];

	out[0] = d->regions_total;
	out[1] = d->regions_free;
}

/*
 * Test hook (hidden): page i of this thread's cache of single pages, NULL past
 * the last one.
 */
OBM_HIDDEN void	*obm_test_cached_page(int);

void *
obm_test_cached_page(int i)
{
	struct smallcache *c = &mopts.malloc_pool[obm_thread_pool()]->smallcache[0];

	return i < c->length ? MASK_POINTER(c->pages[i]) : NULL;
}

/*
 * Test hook (hidden): where this thread's pool keeps its own records: 0 the
 * table of regions, 1 the chunk_info of the page of chunks that p is in, 2 a
 * free chunk_info for the same size (NULL: there is none), 3 the arrays of
 * the page caches, 4 its descriptor.
 */
OBM_HIDDEN void	*obm_test_record(int, void *);
static struct region_info *find(struct dir_info *, void *);

void *
obm_test_record(int which, void *p)
{
	struct dir_info *d = mopts.malloc_pool[obm_thread_pool()];
	struct region_info *r;
	struct chunk_info *info;

	if (which >= 10) {		/* the pool of malloc_conceal() */
		d = mopts.malloc_pool[0];
		which -= 10;
	}
	if (which == 0)
		return d->r;
	if (which == 3)
		return d->smallcache[0].pages;
	if (which == 4)
		return d;
	if (which == 5)			/* the next page for records */
		return d->chunk_pages == NULL ? NULL : (char *)d->chunk_pages +
		    d->chunk_pages_used * MALLOC_PAGESIZE;
	r = find(d, p);
	if (r == NULL)
		return NULL;
	info = (struct chunk_info *)r->size;
	return which == 1 ? info :
	    OBM_LIST_FIRST(&d->chunk_info_list[info->bucket]);
}

/* Test hook (hidden): option M's current placement window. */
OBM_HIDDEN uintptr_t	obm_test_randmap_window(void);

uintptr_t
obm_test_randmap_window(void)
{
	return atomic_load_explicit(&obm_rwin, memory_order_relaxed);
}

/* Test hook (hidden): option M's range, out[0..1] (both 0: none). */
OBM_HIDDEN void	obm_test_randmap_range(uintptr_t *);

void
obm_test_randmap_range(uintptr_t *out)
{
	out[0] = mopts.randmap_lo;
	out[1] = mopts.randmap_hi;
}

/*
 * Test hook (hidden): make every attempt at random placement fail (1),
 * as in a crowded address space, or not (0).
 */
OBM_HIDDEN void	obm_test_randmap_fail(int);

void
obm_test_randmap_fail(int on)
{
	obm_randmap_fail = on;
}

/*
 * Test hook (hidden): the options in effect, as out[0..9]: canaries,
 * freecheck, freeunmap, guard (1 if a guard page), junk level, realloc,
 * xmalloc, pages cached, pools, random placement.  0 before setup.
 */
OBM_HIDDEN int	obm_test_options(long *);

int
obm_test_options(long *out)
{
	if (!obm_is_ready())
		return 0;
	out[0] = mopts.chunk_canaries != 0;
	out[1] = mopts.malloc_freecheck;
	out[2] = mopts.malloc_freeunmap;
	out[3] = mopts.malloc_guard != 0;
	out[4] = mopts.def_malloc_junk;
	out[5] = mopts.malloc_realloc;
	out[6] = mopts.malloc_xmalloc;
	out[7] = mopts.def_maxcache;
	out[8] = mopts.malloc_mutexes;
	out[9] = mopts.randmap;
	return 1;
}

/* Test hook (hidden): how often the pools drew from the generator. */
OBM_HIDDEN unsigned long	obm_test_random_refills(void);

unsigned long
obm_test_random_refills(void)
{
	return atomic_load_explicit(&obm_random_refills, memory_order_relaxed);
}

/*
 * Test hooks (hidden): obm_wipe_on_fork() itself, and whether the pools'
 * random reservoir is wiped by the kernel in fork children (-1 before
 * setup).
 */
OBM_HIDDEN int	obm_test_wipe_on_fork(void *, size_t);
OBM_HIDDEN int	obm_test_reservoir_wiped(void);

int
obm_test_wipe_on_fork(void *p, size_t len)
{
	return obm_wipe_on_fork(p, len);
}

int
obm_test_reservoir_wiped(void)
{
	if (!obm_is_ready())
		return -1;
	return mopts.reservoir_wiped;
}
#endif /* OBM_TEST_HOOKS */


/* low bits of r->p determine size: 0 means >= page size and r->size holding
 * real size, otherwise low bits is the bucket + 1
 */
#define REALSIZE(sz, r)						\
	(sz) = (uintptr_t)(r)->p & MALLOC_PAGEMASK,		\
	(sz) = ((sz) == 0 ? (r)->size : B2SIZE((sz) - 1))

static inline size_t
hash(void *p)
{
	size_t sum;
	uintptr_t u;

	u = (uintptr_t)p >> MALLOC_PAGESHIFT;
	sum = u;
	sum = (sum << 7) - sum + (u >> 16);
	sum = (sum << 7) - sum + (u >> 32);
	sum = (sum << 7) - sum + (u >> 48);
	return sum;
}

/*
 * NULL until obm_init() has run.  The library is always in multi-pool
 * mode: OpenBSD switches when the first thread starts, which cannot be
 * observed here.  Pool 0 is reserved for malloc_conceal().
 */
static inline struct dir_info *
getpool(void)
{
	unsigned int n = obm_thread_pool();

	if (n == 0)
		return NULL;
	if (atomic_load_explicit(&obm_atfork_pending, memory_order_relaxed))
		obm_register_atfork_late();	/* OBM FIX (#10) */
	return mopts.malloc_pool[n];
}

static inline struct dir_info *
getconcealpool(void)
{
	return obm_is_ready() ? mopts.malloc_pool[0] : NULL;
}

/*
 * Report and abort.  This runs with a pool lock held, so it must not
 * allocate: no stdio (dprintf may malloc a buffer), only obm_errf(),
 * which formats on the stack and write(2)s.  An error while reporting
 * an error (re-entry on the same thread) skips straight to abort().
 */
OBM_THREAD_VAR(int, obm_in_error);

static OBM_NORETURN void
wrterror(struct dir_info *d, const char *msg, ...)
{
	int		in_error = obm_tget(obm_in_error);
	char		buf[512];
	size_t		len = 0;
	va_list		ap;

	/*
	 * write(2) is a cancellation point: a pending request must not end
	 * the thread here, with a pool lock held and the error ignored.
	 */
	(void)obm_disable_cancel();
	obm_tset(obm_in_error, in_error + 1);
	if (in_error == 0) {	/* in one piece: see obm_error_message() */
		len = obm_fmt(buf, sizeof(buf) / 2, "%s(%d) in %s(): ",
		    obm_progname(), (int)getpid(),
		    (d != NULL && d->func) ? d->func : "unknown");
		va_start(ap, msg);
		len += obm_vfmt(buf + len, sizeof(buf) - 1 - len, msg, ap);
		va_end(ap);
		buf[len++] = '\n';
	}
	obm_abort(buf, len);
}

/* Pool d's next random byte; the caller holds d's lock. */
static inline u_char
getrbyte(struct dir_info *d)
{
	struct obm_reservoir *r = obm_pool_reservoir(obm_pool_index(d));

	if (r->left > sizeof(r->rbytes))	/* OBM FIX (#52) */
		wrterror(d, "random state modified");
	if (r->left == 0) {
		obm_pool_fill(r, r->rbytes, sizeof(r->rbytes));
		/* as upstream: skip a random number of bytes (at least 1) */
		r->left = sizeof(r->rbytes) - (1 + r->rbytes[0] %
		    (sizeof(r->rbytes) / 2));
	}
	return r->rbytes[sizeof(r->rbytes) - r->left--];
}

static void
omalloc_parseopt(char opt)
{
	switch (opt) {
	case '+':
		mopts.malloc_mutexes <<= 1;
		if (mopts.malloc_mutexes > OBM_MAX_POOLS)
			mopts.malloc_mutexes = OBM_MAX_POOLS;
		break;
	case '-':
		mopts.malloc_mutexes >>= 1;
		if (mopts.malloc_mutexes < 2)
			mopts.malloc_mutexes = 2;
		break;
	case '>':
		mopts.def_maxcache <<= 1;
		if (mopts.def_maxcache > MALLOC_MAXCACHE)
			mopts.def_maxcache = MALLOC_MAXCACHE;
		break;
	case '<':
		mopts.def_maxcache >>= 1;
		break;
	case 'c':
		mopts.chunk_canaries = 0;
		break;
	case 'C':
		mopts.chunk_canaries = 1;
		break;
	case 'f':
		mopts.malloc_freecheck = 0;
		mopts.malloc_freeunmap = 0;
		break;
	case 'F':
		mopts.malloc_freecheck = 1;
		mopts.malloc_freeunmap = 1;
		break;
	case 'g':
		mopts.malloc_guard = 0;
		break;
	case 'G':
		mopts.malloc_guard = MALLOC_PAGESIZE;
		break;
	case 'j':
		if (mopts.def_malloc_junk > 0)
			mopts.def_malloc_junk--;
		break;
	case 'J':
		if (mopts.def_malloc_junk < 2)
			mopts.def_malloc_junk++;
		break;
	case 'm':
		mopts.randmap = 0;
		break;
	case 'M':
		mopts.randmap = 1;
		break;
	case 'r':
		mopts.malloc_realloc = 0;
		break;
	case 'R':
		mopts.malloc_realloc = 1;
		break;
	case 'u':
		mopts.malloc_freeunmap = 0;
		break;
	case 'U':
		mopts.malloc_freeunmap = 1;
		break;
	case 'x':
		mopts.malloc_xmalloc = 0;
		break;
	case 'X':
		mopts.malloc_xmalloc = 1;
		break;
	default:
		obm_errf("%s: obsdmalloc warning: unknown option '%c'\n",
		    obm_progname(), opt);
		break;
	}
}

/*
 * The options the program sets by defining malloc_options, or NULL.
 * Elsewhere the linker or loader binds the library's weak definition to
 * the program's.  OBM FIX (#29): Darwin's loader looks a weak definition
 * up only among other weak ones, so the program's ordinary definition was
 * passed over and the library read its own NULL.  Ask for the main
 * program's by name there.  If there is none, dlsym() may allocate for
 * its error message: from the system's zone, since the library's is not
 * registered until omalloc_init() is done.
 */
static const char *
obm_program_options(void)
{
#if OBM_MALLOC_ZONE
	const char *const *o = (const char *const *)dlsym(RTLD_MAIN_ONLY,
	    "malloc_options");

	if (o != NULL)
		return *o;
#endif
	return OBM_NAME(malloc_options);
}

static void
omalloc_init(void)
{
	const char *p, *q;
	char b[OBM_CONF_LETTERS + 2];
	int i, j;
	size_t sb;
	char *area;

	/*
	 * Default options
	 */
	mopts.malloc_mutexes = 8;
	mopts.def_malloc_junk = 1;
	mopts.def_maxcache = MALLOC_DEFAULT_CACHE;
	mopts.randmap = OBM_RANDMAP_DEFAULT;	/* M (OBM FIX #22, #23) */

	for (i = 0; i < 3; i++) {
		switch (i) {
		case 0:
			/* OpenBSD: the vm.malloc_conf sysctl */
			sb = sizeof(b);
			j = obm_read_conf(b, &sb);
			if (j == OBM_CONF_UNREADABLE && obm_issetugid() != 0)
				p = "S";
			else if (j != 0)
				continue;
			else
				p = b;
			break;
		case 1:
			j = obm_issetugid();
			if (j == 0)
				p = getenv("OBSDMALLOC_OPTIONS");
			else {
				if (j < 0 && getenv("OBSDMALLOC_OPTIONS") != NULL)
					obm_errf("%s: obsdmalloc: "
					    "OBSDMALLOC_OPTIONS ignored: this "
					    "system cannot tell set-ID programs "
					    "apart\n", obm_progname());
				continue;
			}
			break;
		case 2:
			p = obm_program_options();
			break;
		default:
			p = NULL;
		}

		for (; p != NULL && *p != '\0'; p++) {
			switch (*p) {
			case 'S':
				for (q = "CFGJ"; *q != '\0'; q++)
					omalloc_parseopt(*q);
				mopts.def_maxcache = 0;
				break;
			case 's':
				for (q = "cfgj"; *q != '\0'; q++)
					omalloc_parseopt(*q);
				mopts.def_maxcache = MALLOC_DEFAULT_CACHE;
				break;
			default:
				omalloc_parseopt(*p);
				break;
			}
		}
	}


	while ((mopts.malloc_canary = obm_arc4random()) == 0)
		;
	mopts.junk_loc = obm_arc4random();
	mopts.map_noreplace = obm_probe_noreplace();
	obm_randmap_setup();
	if (mopts.chunk_canaries)
		do {
			mopts.chunk_canaries = obm_arc4random();
		} while ((u_char)mopts.chunk_canaries == 0 ||
		    (u_char)mopts.chunk_canaries == SOME_JUNK ||
		    (u_char)mopts.chunk_canaries == SOME_FREEJUNK);
	mopts.canary_key = (uint64_t)obm_arc4random() << 32 | obm_arc4random();
	obm_reservoir_setup();
	/* the process-wide generator's state too (OBM FIX #52) */
	area = obm_random_area(&sb);
	if (area != NULL)
		obm_seal_guarded(area, sb);
}

static void
omalloc_poolinit(struct dir_info *d, int mmap_flag)
{
	u_int i, j;

	d->r = NULL;
	d->regions_free = d->regions_total = 0;
	for (i = 0; i <= BUCKETS; i++) {
		OBM_LIST_INIT(&d->chunk_info_list[i]);
		for (j = 0; j < MALLOC_CHUNK_LISTS; j++)
			OBM_LIST_INIT(&d->chunk_dir[i][j]);
	}
	d->mmap_flag = mmap_flag;
	d->malloc_junk = mopts.def_malloc_junk;
	d->canary1 = mopts.malloc_canary ^ (uint32_t)(uintptr_t)d;
	d->canary2 = ~d->canary1;
}

/*
 * OBM FIX (#38): munmap() of a part of a mapping can fail with ENOMEM: it
 * leaves two mappings, and Linux limits their number (vm.max_map_count).
 * That is no corruption, but it aborted the program, in free() too.
 * Returns 1 then, and nothing is unmapped.
 */
static int
unmap_refused(struct dir_info *d, void *p, size_t sz)
{
	if (munmap(p, sz) == 0)
		return 0;
	if (errno != ENOMEM)
		wrterror(d, "munmap %p", p);
	return 1;
}

/*
 * Unmap, or lose the pages: they are never used again.  The first clear
 * bytes, which must be accessible, are cleared if so.  The system takes the
 * memory back, unless it is locked.  On Linux MADV_DONTNEED does that at
 * once.  Elsewhere it is only a hint and the pages keep their contents, so
 * the memory of lost pages stayed in use: there MADV_FREE gives it back
 * (OBM FIX #42), but on NetBSD only that of a whole mapping, not of a part.  MADV_FREE comes first: Solaris starts to write the pages
 * to swap at MADV_DONTNEED, and then keeps their contents (OBM FIX #47).
 */
static void
release(struct dir_info *d, void *p, size_t sz, size_t clear)
{
	if (!unmap_refused(d, p, sz))
		return;
	if (clear > 0)
		obm_explicit_bzero(p, clear);
#ifdef MADV_FREE
	(void)madvise(p, sz, MADV_FREE);
#endif
#ifdef MADV_DONTNEED
	(void)madvise(p, sz, MADV_DONTNEED);
#endif
}

static int
omalloc_grow(struct dir_info *d)
{
	size_t newtotal;
	size_t newsize;
	size_t mask;
	size_t i, oldpsz;
	struct region_info *p;

	if (d->regions_total > SIZE_MAX / sizeof(struct region_info) / 2)
		return 1;

	newtotal = d->regions_total == 0 ? MALLOC_INITIAL_REGIONS :
	    d->regions_total * 2;
	newsize = PAGEROUND(newtotal * sizeof(struct region_info));
	mask = newtotal - 1;

#ifdef OBM_TEST_HOOKS
	if (obm_noprot & 8)
		return 1;
#endif
	/* Don't use cache here, we don't want user uaf touch this */
	p = MMAP(newsize, d->mmap_flag);
	if (p == MAP_FAILED)
		return 1;

	for (i = 0; i < d->regions_total; i++) {
		void *q = d->r[i].p;
		if (q != NULL) {
			size_t index = hash(q) & mask;
			while (p[index].p != NULL) {
				index = (index - 1) & mask;
			}
			p[index] = d->r[i];
		}
	}

	if (d->regions_total > 0) {
		oldpsz = PAGEROUND(d->regions_total *
		    sizeof(struct region_info));
		/* clear to avoid meta info ending up in the cache */
		unmap(d, d->r, oldpsz, oldpsz);
	}
	d->regions_free += newtotal - d->regions_total;
	d->regions_total = newtotal;
	d->r = p;
	return 0;
}

/*
 * The hashtable uses the assumption that p is never NULL. This holds since
 * non-MAP_FIXED mappings with hint 0 start at BRKSIZ.
 */
static int
insert(struct dir_info *d, void *p, size_t sz)
{
	size_t index;
	size_t mask;
	void *q;

	/*
	 * At most half full (OpenBSD: three quarters): the runs that find()
	 * and delete() walk stay short, for about 1% more memory.  Three
	 * quarters where there is no memory for a larger table (OBM FIX #58).
	 */
	if (d->regions_free * 2 < d->regions_total || d->regions_total == 0) {
		if (omalloc_grow(d) && (d->regions_total == 0 ||
		    d->regions_free * 4 < d->regions_total))
			return 1;
	}
	mask = d->regions_total - 1;
	index = hash(p) & mask;
	q = d->r[index].p;
	while (q != NULL) {
		index = (index - 1) & mask;
		q = d->r[index].p;
	}
	d->r[index].p = p;
	d->r[index].size = sz;
	d->r[index].req = 0;
	d->regions_free--;
	return 0;
}

static struct region_info *
find(struct dir_info *d, void *p)
{
	size_t index;
	size_t mask = d->regions_total - 1;
	void *q, *r;

	if (mopts.malloc_canary != (d->canary1 ^ (uint32_t)(uintptr_t)d) ||
	    d->canary1 != ~d->canary2)
		wrterror(d, "internal struct corrupt");
	if (d->r == NULL)
		return NULL;
	p = MASK_POINTER(p);
	index = hash(p) & mask;
	r = d->r[index].p;
	q = MASK_POINTER(r);
	while (q != p && r != NULL) {
		index = (index - 1) & mask;
		r = d->r[index].p;
		q = MASK_POINTER(r);
	}
	return (q == p && r != NULL) ? &d->r[index] : NULL;
}

static void
delete(struct dir_info *d, struct region_info *ri)
{
	/* algorithm R, Knuth Vol III section 6.4 */
	size_t mask = d->regions_total - 1;
	size_t i, j, r;

	if (d->regions_total & (d->regions_total - 1))
		wrterror(d, "regions_total not 2^x");
	d->regions_free++;

	i = ri - d->r;
	for (;;) {
		d->r[i].p = NULL;
		d->r[i].size = 0;
		d->r[i].req = 0;
		j = i;
		for (;;) {
			i = (i - 1) & mask;
			if (d->r[i].p == NULL)
				return;
			r = hash(d->r[i].p) & mask;
			if ((i <= r && r < j) || (r < j && j < i) ||
			    (j < i && i <= r))
				continue;
			d->r[j] = d->r[i];
			break;
		}

	}
}

static inline void
junk_free(int junk, void *p, size_t sz)
{
	size_t i, step;
	uint64_t *lp = p;

	if (junk == 0 || sz == 0)
		return;
	if (junk == 2) {
		memset(p, SOME_FREEJUNK, sz);
		return;
	}
	sz /= sizeof(uint64_t);
	if (sz > MALLOC_PAGESIZE / sizeof(uint64_t))
		sz = MALLOC_PAGESIZE / sizeof(uint64_t);
	step = sz / 4;
	if (step == 0)
		step = 1;
	/* Do not always put the free junk bytes in the same spot.
	   There is modulo bias here, but we ignore that. */
	for (i = mopts.junk_loc % step; i < sz; i += step)
		lp[i] = SOME_FREEJUNK_ULL;
}

static inline void
validate_junk(struct dir_info *pool, void *p, size_t argsz)
{
	size_t i, sz, step = 1;
	uint64_t *lp = p;

	if (pool->malloc_junk == 0 || argsz == 0)
		return;
	sz = argsz / sizeof(uint64_t);
	if (pool->malloc_junk == 1) {
		if (sz > MALLOC_PAGESIZE / sizeof(uint64_t))
			sz = MALLOC_PAGESIZE / sizeof(uint64_t);
		step = sz / 4;
		if (step == 0)
			step = 1;
	}
	/* see junk_free */
	for (i = mopts.junk_loc % step; i < sz; i += step) {
		if (lp[i] != SOME_FREEJUNK_ULL) {
				wrterror(pool,
				    "write to free mem %p[%zu..%zu]@%zu",
				    lp, i * sizeof(uint64_t),
				    (i + 1) * sizeof(uint64_t) - 1, argsz);
		}
	}
}


/*
 * How much of a region of sz bytes is open while it is in the cache.  With
 * guard pages, the last page of two or more is one and stays closed; a
 * single page (of chunks) has none.
 */
static inline size_t
open_size(size_t sz)
{
	return sz > MALLOC_PAGESIZE ? sz - mopts.malloc_guard : sz;
}

/*
 * Cache maintenance.
 * Opposed to the regular region data structure, the sizes in the
 * cache are in MALLOC_PAGESIZE units.
 */
static void
unmap(struct dir_info *d, void *p, size_t sz, size_t clear)
{
	size_t psz = sz >> MALLOC_PAGESHIFT;
	void *r;
	u_short i;
	struct smallcache *cache;

	if (sz != PAGEROUND(sz) || psz == 0)
		wrterror(d, "munmap round");

	if (d->bigcache_size > 0 && psz > MAX_SMALLCACHEABLE_SIZE &&
	    psz <= MAX_BIGCACHEABLE_SIZE) {
		u_short base = getrbyte(d);
		u_short j;

		/*
		 * OTTO FIX (#6): with fewer than 4 slots (options '<<<<<' and
		 * '<<<<<<' leave 2 and 1) the loop below never runs, and i
		 * was used uninitialised to index bigcache[]: an out-of-
		 * bounds read and write.  Start from the random slot.
		 */
		i = base & (d->bigcache_size - 1);
		/* don't look through all slots */
		for (j = 0; j < d->bigcache_size / 4; j++) {
			i = (base + j) & (d->bigcache_size - 1);
			if (d->bigcache_used <
			    BIGCACHE_FILL(d->bigcache_size))  {
				if (d->bigcache[i].psize == 0)
					break;
			} else {
				if (d->bigcache[i].psize != 0)
					break;
			}
		}
		/* if we didn't find a preferred slot, use random one */
		if (d->bigcache[i].psize != 0) {
			size_t tmp;

			r = d->bigcache[i].page;
			d->bigcache_used -= d->bigcache[i].psize;
			tmp = d->bigcache[i].psize << MALLOC_PAGESHIFT;
			if (!mopts.malloc_freeunmap)
				validate_junk(d, r, open_size(tmp));
			release(d, r, tmp, 0);
			d->bigcache[i].page = NULL;
			d->bigcache[i].psize = 0;
		}
		
		if (clear > 0)
			obm_explicit_bzero(p, clear);
		if (mopts.malloc_freeunmap) {
			/* OBM FIX (#38): as for the small cache, below */
			if (mprotect(p, sz, PROT_NONE)) {
				release(d, p, sz, 0);
				return;
			}
		} else
			junk_free(d->malloc_junk, p, open_size(sz));
		d->bigcache[i].page = p;
		d->bigcache[i].psize = psz;
		d->bigcache_used += psz;
		return;
	}
	if (psz > MAX_SMALLCACHEABLE_SIZE || d->smallcache[psz - 1].max == 0) {
		release(d, p, sz, clear);
		return;
	}
	if (clear > 0)
		obm_explicit_bzero(p, clear);
	/* OBM FIX (#36): if it can't be closed, it must not stay in the cache */
	if (mopts.malloc_freeunmap && mprotect(p, sz, PROT_NONE)) {
		release(d, p, sz, 0);
		return;
	}
	cache = &d->smallcache[psz - 1];
	if (cache->length == cache->max) {
		int fresh;
		/* use a random slot */
		i = getrbyte(d) & (cache->max - 1);
		r = cache->pages[i];
		fresh = (uintptr_t)r & 1;
		*(uintptr_t*)&r &= ~1UL;
		if (!fresh && !mopts.malloc_freeunmap)
			validate_junk(d, r, open_size(sz));
		release(d, r, sz, 0);
		cache->length--;
	} else
		i = cache->length;

	/* fill slot */
	if (!mopts.malloc_freeunmap)
		junk_free(d->malloc_junk, p, open_size(sz));
	cache->pages[i] = p;
	cache->length++;
}

/*
 * Give back a page of malloc(0) chunks.  It is inaccessible, and the cache
 * writes junk to a page (unless freed pages are kept inaccessible): open it
 * first.  OBM FIX (#36): if that fails, the page is not for the cache.
 */
static void
unmap_malloc0_page(struct dir_info *d, void *p)
{
	if (mopts.malloc_freeunmap ||
	    mprotect(p, MALLOC_PAGESIZE, PROT_READ | PROT_WRITE) == 0)
		unmap(d, p, MALLOC_PAGESIZE, 0);
	else		/* may fail too: a lost page, its memory given back */
		release(d, p, MALLOC_PAGESIZE, 0);	/* OBM FIX (#61) */
}

/*
 * OBM FIX (#36): with option U, a cached block that can't be opened stays
 * in the cache, and there is no memory (it was returned closed).
 *
 * With option U the junk of a cached block is not checked, but written once
 * the block is open again; not at junk level 2, where every caller fills
 * the whole block itself.
 */
static void *
map(struct dir_info *d, size_t sz, int zero_fill)
{
	size_t psz = sz >> MALLOC_PAGESHIFT, osz = open_size(sz);
	u_short i;
	void *p;
	struct smallcache *cache;

	if (mopts.malloc_canary != (d->canary1 ^ (uint32_t)(uintptr_t)d) ||
	    d->canary1 != ~d->canary2)
		wrterror(d, "internal struct corrupt");
	if (sz != PAGEROUND(sz) || psz == 0)
		wrterror(d, "map round");

	
	if (d->bigcache_size > 0 && psz > MAX_SMALLCACHEABLE_SIZE &&
	    psz <= MAX_BIGCACHEABLE_SIZE) {
		size_t base = getrbyte(d);
		size_t cached = d->bigcache_used;
		u_short j;

		for (j = 0; j < d->bigcache_size && cached >= psz; j++) {
			i = (j + base) & (d->bigcache_size - 1);
			if (d->bigcache[i].psize == psz) {
				p = d->bigcache[i].page;
				if (mopts.malloc_freeunmap &&
				    mprotect(p, osz, PROT_READ | PROT_WRITE))
					return MAP_FAILED;
				d->bigcache_used -= psz;
				d->bigcache[i].page = NULL;
				d->bigcache[i].psize = 0;

				if (!mopts.malloc_freeunmap)
					validate_junk(d, p, osz);
				if (zero_fill)
					memset(p, 0, osz);
				else if (mopts.malloc_freeunmap &&
				    d->malloc_junk < 2)
					junk_free(d->malloc_junk, p, osz);
				return p;
			}
			cached -= d->bigcache[i].psize;
		}
	}
	if (psz <= MAX_SMALLCACHEABLE_SIZE && d->smallcache[psz - 1].max > 0) {
		cache = &d->smallcache[psz - 1];
		if (cache->length > 0) {
			int fresh;
			i = cache->length == 1 ? 0 :
			    getrbyte(d) % cache->length;
			p = cache->pages[i];
			/* check if page was not junked, i.e. "fresh
			   we use the lsb of the pointer for that */	
			fresh = (uintptr_t)p & 1UL;
			*(uintptr_t*)&p &= ~1UL;
			if (mopts.malloc_freeunmap &&
			    mprotect(p, osz, PROT_READ | PROT_WRITE))
				return MAP_FAILED;
			cache->pages[i] = cache->pages[--cache->length];
			if (!fresh && !mopts.malloc_freeunmap)
				validate_junk(d, p, osz);
			if (zero_fill)
				memset(p, 0, osz);
			else if (mopts.malloc_freeunmap && d->malloc_junk < 2)
				junk_free(d->malloc_junk, p, osz);
			return p;
		}
		if (psz <= 1) {
			p = MMAP(cache->max * sz, d->mmap_flag);
			if (p != MAP_FAILED) {
				size_t rest = (cache->max - 1) * sz;

				/* OBM FIX (#36): as in unmap() */
				if (mopts.malloc_freeunmap &&
				    mprotect(p, rest, PROT_NONE)) {
					munmap(p, rest);
					return (char*)p + rest;
				}
				cache->length = cache->max - 1;
				for (i = 0; i < cache->max - 1; i++) {
					void *q = (char*)p + i * sz;
					cache->pages[i] = q;
					/* mark pointer in slot as not junked */
					*(uintptr_t*)&cache->pages[i] |= 1UL;
				}
				/* zero fill not needed, freshly mmapped */
				return (char*)p + rest;
			}
		}

	}
	p = MMAP(sz, d->mmap_flag);
	/* zero fill not needed */
	return p;
}

static void
init_chunk_info(struct dir_info *d, struct chunk_info *p, u_int bucket)
{
	u_int i;

	p->bucket = bucket;
	p->total = p->free = MALLOC_PAGESIZE / B2ALLOC(bucket);
	p->offset = howmany(p->total, MALLOC_BITS);
	p->canary = (u_short)d->canary1;

	/* set all valid bits in the bitmap */
 	i = p->total - 1;	
	memset(p->bits, 0xff, sizeof(p->bits[0]) * (i / MALLOC_BITS));
	p->bits[i / MALLOC_BITS] = (2U << (i % MALLOC_BITS)) - 1;
}

static struct chunk_info *
alloc_chunk_info(struct dir_info *d, u_int bucket)
{
	struct chunk_info *p;

	if (OBM_LIST_EMPTY(&d->chunk_info_list[bucket])) {
		size_t size, count, i;
		char *q;

		count = MALLOC_PAGESIZE / B2ALLOC(bucket);

		size = howmany(count, MALLOC_BITS);
		/* see declaration of struct chunk_info */
		if (size <= CHUNK_INFO_TAIL)
			size = 0;
		else
			size -= CHUNK_INFO_TAIL;
		size = sizeof(struct chunk_info) + size * sizeof(u_short);
		if (mopts.chunk_canaries && bucket > 0)
			size += count * sizeof(u_short);
		size = OBM_ALIGN(size);
		count = MALLOC_PAGESIZE / size;

		/* Don't use cache here, we don't want user uaf touch this */
		if (d->chunk_pages_used == CHUNK_INFO_PAGES ||
		     d->chunk_pages == NULL) {
			q = MMAP(MALLOC_PAGESIZE * CHUNK_INFO_PAGES,
			    d->mmap_flag);
			if (q == MAP_FAILED)
				return NULL;
			d->chunk_pages = q;
			d->chunk_pages_used = 0;
		}
		q = (char *)d->chunk_pages + d->chunk_pages_used *
		    MALLOC_PAGESIZE;
		d->chunk_pages_used++;

		for (i = 0; i < count; i++, q += size) {
			p = (struct chunk_info *)q;
			OBM_LIST_INSERT_HEAD(&d->chunk_info_list[bucket], p,
			    entries);
		}
	}
	p = OBM_LIST_FIRST(&d->chunk_info_list[bucket]);
	OBM_LIST_REMOVE(p, entries);
	if (p->total == 0)
		init_chunk_info(d, p, bucket);
	return p;
}

/*
 * Allocate a page of chunks
 */
static struct chunk_info *
omalloc_make_chunks(struct dir_info *d, u_int bucket, u_int listnum)
{
	struct chunk_info *bp = NULL;
	void *pp;

	/* Allocate a new bucket */
	pp = map(d, MALLOC_PAGESIZE, 0);
	if (pp == MAP_FAILED)
		return NULL;

	/* memory protect the page allocated in the malloc(0) case */
	if (bucket == 0 && mprotect(pp, MALLOC_PAGESIZE, PROT_NONE) == -1)
		goto err;

	bp = alloc_chunk_info(d, bucket);
	if (bp == NULL)
		goto err;
	bp->page = pp;

	if (insert(d, (void *)((uintptr_t)pp | (bucket + 1)), (uintptr_t)bp))
		goto err;
	OBM_LIST_INSERT_HEAD(&d->chunk_dir[bucket][listnum], bp, entries);

	if (bucket > 0 && d->malloc_junk != 0)
		memset(pp, SOME_FREEJUNK, MALLOC_PAGESIZE);

	return bp;

err:
	/* OBM FIX (#58): it was lost, and each further try took one more */
	if (bp != NULL)
		OBM_LIST_INSERT_HEAD(&d->chunk_info_list[bucket], bp, entries);
	/* OBM FIX (#35): the cache wrote junk to the closed page: a crash */
	if (bucket == 0)
		unmap_malloc0_page(d, pp);
	else
		unmap(d, pp, MALLOC_PAGESIZE, 0);
	return NULL;
}

/* using built-in function version */
static inline unsigned int
lb(u_int x)
{
	/* I need an extension just for integer-length (: */
	return (sizeof(int) * CHAR_BIT - 1) - __builtin_clz(x);
}

/* https://pvk.ca/Blog/2015/06/27/linear-log-bucketing-fast-versatile-simple/
   via Tony Finch */
static inline unsigned int
bin_of(unsigned int size)
{
	const unsigned int linear = 6;
	const unsigned int subbin = 2;

	unsigned int mask, rounded, rounded_size;
	unsigned int n_bits, shift;

	n_bits = lb(size | (1U << linear));
	shift = n_bits - subbin;
	mask = (1ULL << shift) - 1;
	rounded = size + mask; /* XXX: overflow. */

	rounded_size = rounded & ~mask;
	return rounded_size;
}

static inline u_short
find_bucket(u_short size)
{
	/* malloc(0) is special */
	if (size == 0)
		return 0;
	if (size < MALLOC_MINSIZE)
		size = MALLOC_MINSIZE;
	if (mopts.def_maxcache != 0)
		size = bin_of(size);
	return howmany(size, MALLOC_MINSIZE);
}

/*
 * OBM FIX (#2): upstream fills every canary byte with one per-process
 * random value.  An overflow that writes that value -- copied from
 * canary bytes it has seen, or a single guess -- then passes the check
 * everywhere.  Each byte now depends on its own address and a secret
 * key: a keyed mix (the splitmix64 finaliser) of the address, never 0
 * or a junk value, so that zeroed or junk-filled memory is never taken
 * for an intact canary.
 */
static inline u_char
canary_byte(const void *at)
{
	uint64_t x = (uint64_t)(uintptr_t)at ^ mopts.canary_key;
	u_char b;

	b = (u_char)(obm_mix64(x) >> 56);
	if (b == 0 || b == SOME_JUNK || b == SOME_FREEJUNK)
		b ^= 0xa5;
	return b;
}

#ifdef OBM_TEST_HOOKS
/*
 * Test hooks (hidden).  All the memory that belongs to block p, which is this
 * thread's or malloc_conceal()'s: a chunk's slot, or the pages of a larger
 * block, guard page included.  0: there is no such block.
 */
OBM_HIDDEN int	obm_test_extent(void *, uintptr_t *);

int
obm_test_extent(void *p, uintptr_t *out)
{
	unsigned int i, mine = obm_thread_pool();
	struct region_info *r = NULL;
	size_t sz;

	for (i = 0; i < 2 && r == NULL; i++)
		r = find(mopts.malloc_pool[i == 0 ? mine : 0], p);
	if (r == NULL)
		return 0;
	REALSIZE(sz, r);
	if (sz > MALLOC_MAXCHUNK) {
		out[0] = (uintptr_t)r->p;
		out[1] = out[0] + PAGEROUND(sz);
	} else {
		out[0] = (uintptr_t)p;
		out[1] = out[0] + B2ALLOC(((struct chunk_info *)r->size)->bucket);
	}
	return 1;
}

/* What a canary would be at this address; -1 without option C. */
OBM_HIDDEN int	obm_test_canary(const void *);

int
obm_test_canary(const void *at)
{
	return mopts.chunk_canaries ? canary_byte(at) : -1;
}
#endif /* OBM_TEST_HOOKS */

static void
fill_canary(char *ptr, size_t sz, size_t allocated)
{
	size_t check_sz = allocated - sz, i;
	u_char *p = (u_char *)ptr + sz;

	if (check_sz > CHUNK_CHECK_LENGTH)
		check_sz = CHUNK_CHECK_LENGTH;
	for (i = 0; i < check_sz; i++)
		p[i] = canary_byte(p + i);
}

/*
 * Allocate a chunk
 */
static void *
malloc_bytes(struct dir_info *d, size_t size)
{
	u_int i, j, k, r, bits, bucket, listnum;
	u_short	*lp;
	struct chunk_info *bp;
	void *p;

	if (mopts.malloc_canary != (d->canary1 ^ (uint32_t)(uintptr_t)d) ||
	    d->canary1 != ~d->canary2)
		wrterror(d, "internal struct corrupt");

	bucket = find_bucket(size);

	r = getrbyte(d);
	listnum = r % MALLOC_CHUNK_LISTS;

	/* If it's empty, make a page more of that size chunks */
	if ((bp = OBM_LIST_FIRST(&d->chunk_dir[bucket][listnum])) == NULL) {
		bp = omalloc_make_chunks(d, bucket, listnum);
		if (bp == NULL)
			return NULL;
	}

	if (bp->canary != (u_short)d->canary1 || bucket != bp->bucket)
		wrterror(d, "chunk info corrupted");

	r /= MALLOC_CHUNK_LISTS;
	/* do we need more random bits? */
	if (bp->total > 256 / MALLOC_CHUNK_LISTS)
		r = r << 8 | getrbyte(d);
	/* bias, as bp->total is not a power of 2 */
	i = r % bp->total;

	j = i % MALLOC_BITS;
	i /= MALLOC_BITS;
	lp = &bp->bits[i];
	/* the free chunks of this short from j on, or else all of them */
	bits = *lp & (~0U << j);
	if (bits == 0)
		bits = *lp;
	while (bits == 0) {	/* none: on to the next short */
		if (++i >= bp->offset)
			i = 0;
		lp = &bp->bits[i];
		bits = *lp;
	}
	k = __builtin_ffs(bits) - 1;
	*lp ^= 1 << k;

	/* If there are no more free, remove from free-list */
	if (--bp->free == 0)
		OBM_LIST_REMOVE(bp, entries);

	/* Adjust to the real offset of that chunk */
	k += i * MALLOC_BITS;

	if (mopts.chunk_canaries && size > 0)
		bp->bits[bp->offset + k] = size;


	p = (char *)bp->page + k * B2ALLOC(bucket);
	if (bucket > 0) {
		validate_junk(d, p, B2SIZE(bucket));
		if (mopts.chunk_canaries)
			fill_canary(p, size, B2SIZE(bucket));
	}
	return p;
}

static void
validate_canary(struct dir_info *d, u_char *ptr, size_t sz, size_t allocated)
{
	size_t check_sz = allocated - sz;
	u_char *p, *q;

	if (check_sz > CHUNK_CHECK_LENGTH)
		check_sz = CHUNK_CHECK_LENGTH;
	p = ptr + sz;
	q = p + check_sz;

	while (p < q) {
		if (*p != canary_byte(p)) {	/* OBM FIX (#2) */
			wrterror(d, "canary corrupted %p[%tu]@%zu/%zu%s",
			    ptr, p - ptr, sz, allocated,
			    *p == SOME_FREEJUNK ? " (double free?)" : "");
		}
		p++;
	}
}

static inline uint32_t
find_chunknum(struct dir_info *d, struct chunk_info *info, void *ptr, int check)
{
	uintptr_t offset;
	uint32_t chunknum;

	if (info->canary != (u_short)d->canary1)
		wrterror(d, "chunk info corrupted");

	/* Find the chunk number on the page */
	offset = (uintptr_t)ptr & MALLOC_PAGEMASK;
	chunknum = offset / B2ALLOC(info->bucket);

	if (chunknum >= info->total ||
	    offset != chunknum * B2ALLOC(info->bucket))
		wrterror(d, "modified chunk-pointer %p", ptr);
	if (CHUNK_FREE(info, chunknum))
		wrterror(d, "double free %p", ptr);
	if (check && info->bucket > 0) {
		validate_canary(d, ptr, info->bits[info->offset + chunknum],
		    B2SIZE(info->bucket));
	}
	return chunknum;
}

/*
 * Free a chunk, and possibly the page it's on, if the page becomes empty.
 */
static void
free_bytes(struct dir_info *d, struct region_info *r, void *ptr)
{
	struct chunk_head *mp;
	struct chunk_info *info;
	uint32_t chunknum;
	uint32_t listnum;

	info = (struct chunk_info *)r->size;
	chunknum = find_chunknum(d, info, ptr, 0);

	info->bits[chunknum / MALLOC_BITS] |= 1U << (chunknum % MALLOC_BITS);
	info->free++;

	if (info->free == 1) {
		/* Page became non-full */
		listnum = getrbyte(d) % MALLOC_CHUNK_LISTS;
		mp = &d->chunk_dir[info->bucket][listnum];
		OBM_LIST_INSERT_HEAD(mp, info, entries);
		return;
	}

	if (info->free != info->total)
		return;

	OBM_LIST_REMOVE(info, entries);

	if (info->bucket == 0)
		unmap_malloc0_page(d, info->page);
	else
		unmap(d, info->page, MALLOC_PAGESIZE, 0);

	delete(d, r);
	mp = &d->chunk_info_list[info->bucket];
	OBM_LIST_INSERT_HEAD(mp, info, entries);
}

/*
 * OBM FIX (#64): how much of a new block of sz bytes calloc() and
 * recallocarray() clear: all that malloc_usable_size() will say is there.
 * That is more than was asked for in a small block without canaries only; the
 * rest was junk, or what the last owner had left.
 */
static inline size_t
usable_end(size_t sz)
{
	if (sz == 0 || sz > MALLOC_MAXCHUNK || mopts.chunk_canaries)
		return sz;
	return B2SIZE(find_bucket(sz));
}

/*
 * Where the pages of a large block of size sz (as recorded: with its guard
 * page) end, counted from p, the block itself: it may lie towards the end of
 * its page.  Its canary goes that far.
 */
static inline size_t
large_end(const struct region_info *r, const void *p, size_t sz)
{
	return PAGEROUND(sz - mopts.malloc_guard) -
	    (size_t)((const char *)p - (const char *)r->p);
}

static void *
omalloc(struct dir_info *pool, size_t sz, int zero_fill)
{
	void *p;
	size_t psz;

	if (sz > MALLOC_MAXCHUNK) {
		if (sz >= SIZE_MAX - mopts.malloc_guard - MALLOC_PAGESIZE) {
			errno = ENOMEM;
			return NULL;
		}
		sz += mopts.malloc_guard;
		psz = PAGEROUND(sz);
		p = map(pool, psz, zero_fill);
		if (p == MAP_FAILED) {
			errno = ENOMEM;
			return NULL;
		}
		/*
		 * OBM FIX (#38): no guard page (at Linux's limit on mappings),
		 * no memory; this aborted.  Whoever takes the block from the
		 * cache closes its guard page, or fails like this.
		 */
		if ((mopts.malloc_guard &&
		    mprotect((char *)p + psz - mopts.malloc_guard,
		    mopts.malloc_guard, PROT_NONE)) || insert(pool, p, sz)) {
			unmap(pool, p, psz, 0);
			errno = ENOMEM;
			return NULL;
		}

		if (MALLOC_MOVE_COND(sz)) {
			/* fill whole allocation */
			if (pool->malloc_junk == 2)
				memset(p, SOME_JUNK, psz - mopts.malloc_guard);
			/* shift towards the end */
			p = MALLOC_MOVE(p, sz);
			/* fill zeros if needed and overwritten above */
			if (zero_fill && pool->malloc_junk == 2)
				memset(p, 0, sz - mopts.malloc_guard);
			/*
			 * OBM FIX (#67): up to 15 bytes are left behind it,
			 * which had no canary
			 */
			if (mopts.chunk_canaries)
				fill_canary(p, sz - mopts.malloc_guard,
				    MALLOC_PAGESIZE -
				    ((uintptr_t)p & MALLOC_PAGEMASK));
		} else {
			if (pool->malloc_junk == 2) {
				if (zero_fill)
					memset((char *)p + sz -
					    mopts.malloc_guard, SOME_JUNK,
					    psz - sz);
				else
					memset(p, SOME_JUNK,
					    psz - mopts.malloc_guard);
			}
			if (mopts.chunk_canaries)
				fill_canary(p, sz - mopts.malloc_guard,
				    psz - mopts.malloc_guard);
		}

	} else {
		/* takes care of SOME_JUNK */
		p = malloc_bytes(pool, sz);
		if (p == NULL)		/* OBM FIX (#45): was the system's */
			errno = ENOMEM;
		if (zero_fill && p != NULL && sz > 0)
			memset(p, 0, usable_end(sz));
	}

	return p;
}

/*
 * Common function for handling recursion.  Only
 * print the error message once, to avoid making the problem
 * potentially worse.
 */
static void
malloc_recurse(struct dir_info *d)
{
	static int noprint;

	if (noprint == 0) {
		noprint = 1;
		wrterror(d, "recursive call");
	}
	d->active--;
	obm_unlock_pool(d);
	errno = EDEADLK;
}

/*
 * Set up pool descriptor d as pool i (0: the conceal pool).  Split out of
 * _malloc_init() so that a fork child can set up fresh pools too.
 */
static void
omalloc_poolsetup(struct dir_info *d, u_int i)
{
	u_int j;

	if (i == 0) {
		omalloc_poolinit(d, OBM_MAP_CONCEAL);
		d->malloc_junk = 2;
		d->bigcache_size = 0;
		for (j = 0; j < MAX_SMALLCACHEABLE_SIZE; j++)
			d->smallcache[j].max = 0;
	} else {
		size_t sz = 0;

		omalloc_poolinit(d, 0);
		d->malloc_junk = mopts.def_malloc_junk;
		d->bigcache_size = mopts.def_maxcache;
		for (j = 0; j < MAX_SMALLCACHEABLE_SIZE; j++) {
			d->smallcache[j].max =
			    mopts.def_maxcache >> (j / 8);
			sz += d->smallcache[j].max * sizeof(void *);
		}
		sz += d->bigcache_size * sizeof(struct bigcache);
		if (sz > 0) {
			void *p = MMAP(sz, 0);
			if (p == MAP_FAILED) {
				/*
				 * OBM FIX (#59): no memory for them (in a
				 * fork child, most likely): do without
				 * caches, as above; this aborted.
				 */
				d->bigcache_size = 0;
				for (j = 0; j < MAX_SMALLCACHEABLE_SIZE; j++)
					d->smallcache[j].max = 0;
				d->mutex = i;
				return;
			}
			obm_seal(p, sz, PROT_READ | PROT_WRITE);
			for (j = 0; j < MAX_SMALLCACHEABLE_SIZE; j++) {
				d->smallcache[j].pages = p;
				p = (char *)p + d->smallcache[j].max *
				    sizeof(void *);
			}
			d->bigcache = p;
		}
	}
	d->mutex = i;
}

static void
_malloc_init(int from_rthreads)
{
	u_int i, nmutexes;
	struct dir_info *d;

	obm_lock(1);
	if (!from_rthreads && mopts.malloc_pool[1]) {
		obm_unlock(1);
		return;
	}
	if (!mopts.malloc_canary) {
		char *p;
		size_t sz, roundup_sz, d_avail;

		omalloc_init();
		/*
		 * Allocate dir_infos with a guard page on either side. Also
		 * randomise offset inside the page at which the dir_infos
		 * lay (subject to alignment by 1 << MALLOC_MINSHIFT)
		 */
		sz = mopts.malloc_mutexes * sizeof(*d);
		roundup_sz = (sz + MALLOC_PAGEMASK) & ~MALLOC_PAGEMASK;
		if ((p = MMAPNONE(roundup_sz + 2 * MALLOC_PAGESIZE, 0)) ==
		    MAP_FAILED)
			wrterror(NULL, "malloc_init mmap1 failed");
		if (mprotect(p + MALLOC_PAGESIZE, roundup_sz,
		    PROT_READ | PROT_WRITE))
			wrterror(NULL, "malloc_init mprotect1 failed");
		d_avail = (roundup_sz - sz) >> MALLOC_MINSHIFT;
		d = (struct dir_info *)(p + MALLOC_PAGESIZE +
		    (obm_arc4random_uniform(d_avail) << MALLOC_MINSHIFT));
#ifdef OBM_TEST_HOOKS
		obm_pool_block = p;
#endif
		obm_pool_block_len = roundup_sz + 2 * MALLOC_PAGESIZE;
		obm_seal_guarded(p, obm_pool_block_len);
		for (i = 0; i < mopts.malloc_mutexes; i++)
			mopts.malloc_pool[i] = &d[i];
		if (((uintptr_t)&malloc_readonly & MALLOC_PAGEMASK) == 0) {
			/*
			 * OBM FIX (#56): the canaries' key stays out of core
			 * dumps, as the random state does; best effort.
			 */
#if defined(MADV_DONTDUMP)
			(void)madvise(&malloc_readonly,
			    sizeof(malloc_readonly), MADV_DONTDUMP);
#elif defined(MADV_NOCORE)
			(void)madvise((void *)&malloc_readonly,
			    sizeof(malloc_readonly), MADV_NOCORE);
#endif
			if (mprotect(&malloc_readonly, sizeof(malloc_readonly),
			    PROT_READ))
				wrterror(NULL,
				    "malloc_init mprotect r/o failed");
			obm_seal(&malloc_readonly, sizeof(malloc_readonly),
			    PROT_READ);
		}
	}

	nmutexes = from_rthreads ? mopts.malloc_mutexes : 2;
	for (i = 0; i < nmutexes; i++) {
		d = mopts.malloc_pool[i];
		if (d->canary1 == ~d->canary2)
			continue;
		omalloc_poolsetup(d, i);
	}

	obm_unlock(1);
}

#define PROLOGUE(p, fn)			\
	d = (p); 			\
	if (d == NULL) { 		\
		obm_init();		\
		d = (p);		\
	}				\
	obm_lock_pool(d);		\
	d->func = fn;			\
	if (d->active++) {		\
		malloc_recurse(d);	\
		return NULL;		\
	}				\

#define EPILOGUE()				\
	d->active--;				\
	obm_unlock_pool(d);		\
	if (r == NULL && mopts.malloc_xmalloc)	\
		wrterror(d, "out of memory");	\
	if (r != NULL)				\
		errno = saved_errno;		\
	
OBM_EXPORT void *
OBM_NAME(malloc)(size_t size)
{
	void *r;
	struct dir_info *d;
	int saved_errno = errno;

	PROLOGUE(getpool(), "malloc")
	r = omalloc(d, size, 0);
	EPILOGUE()
	return r;
}

OBM_EXPORT void *
OBM_NAME(malloc_conceal)(size_t size)
{
	void *r;
	struct dir_info *d;
	int saved_errno = errno;

	PROLOGUE(getconcealpool(), "malloc_conceal")
	r = omalloc(d, size, 0);
	EPILOGUE()
	return r;
}

/*
 * Where findpool() last found a block of another pool for this thread, and
 * so where it looks first next time: a thread that frees what another one
 * allocates usually frees many.
 */
OBM_THREAD_VAR(unsigned int, obm_last_found);

/* Do the bytes from lo up to hi and the len bytes at q have any in common? */
static int
overlap(uintptr_t lo, uintptr_t hi, const void *q, size_t len)
{
	return q != NULL && lo < (uintptr_t)q + len && (uintptr_t)q < hi;
}

/*
 * Do any of the sz bytes at p belong to this pool: to a page that it uses or
 * keeps in its caches, or to its own records?  Goes through all of them.
 * (Pages of records not used yet are left out: they are all zeros.)
 */
static int
pool_uses(struct dir_info *d, void *p, size_t sz)
{
	uintptr_t lo = (uintptr_t)p, hi = lo + sz;
	struct chunk_info *info;
	size_t i, j, len;

	if (hi < lo)
		return 1;
	if (overlap(lo, hi, d, sizeof(*d)))
		return 1;
	if (overlap(lo, hi, d->r, d->regions_total * sizeof(*d->r)))
		return 1;
	for (i = 0; i < d->regions_total; i++) {
		void *q = d->r[i].p;

		if (((uintptr_t)q & MALLOC_PAGEMASK) != 0) {
			/* a page of chunks, and the page of its chunk_info */
			info = (struct chunk_info *)d->r[i].size;
			if (overlap(lo, hi, MASK_POINTER(info),
			    MALLOC_PAGESIZE))
				return 1;
			len = MALLOC_PAGESIZE;
		} else
			len = PAGEROUND(d->r[i].size);
		if (overlap(lo, hi, MASK_POINTER(q), len))
			return 1;
	}
	for (i = 0; i <= BUCKETS; i++) {
		for (info = OBM_LIST_FIRST(&d->chunk_info_list[i]);
		    info != NULL; info = OBM_LIST_NEXT(info, entries)) {
			if (overlap(lo, hi, MASK_POINTER(info),
			    MALLOC_PAGESIZE))
				return 1;
		}
	}
	len = d->bigcache_size * sizeof(struct bigcache);
	for (i = 0; i < MAX_SMALLCACHEABLE_SIZE; i++) {
		len += d->smallcache[i].max * sizeof(void *);
		for (j = 0; j < d->smallcache[i].length; j++) {
			if (overlap(lo, hi,
			    MASK_POINTER(d->smallcache[i].pages[j]),
			    (i + 1) << MALLOC_PAGESHIFT))
				return 1;
		}
	}
	for (i = 0; i < d->bigcache_size; i++) {
		if (overlap(lo, hi, d->bigcache[i].page,
		    d->bigcache[i].psize << MALLOC_PAGESHIFT))
			return 1;
	}
	/* one mapping holds the arrays of both caches */
	return overlap(lo, hi, d->smallcache[0].pages, len);
}

/*
 * The pool that p is from.  In a fork child, NULL if it may be from a pool
 * that was lost at the fork and the caller can do without (lost_ok).
 * OBM FIX (#44): such a caller may want to clear the block (OBM FIX #39),
 * clear bytes: not if any of them belong to a pool that is still there.
 */
static struct region_info *
findpool(void *p, struct dir_info *argpool, struct dir_info **foundpool,
    const char ** saved_function, int lost_ok, size_t clear)
{
	struct dir_info *pool = argpool;
	int bogus = 0;
	struct region_info *r = find(pool, p);
	/*
	 * OTTO FIX (#10): argpool->func was read after argpool's lock was
	 * dropped, racing with the thread that holds it (TSan).  Only the
	 * name in error messages was affected; take a copy while locked.
	 */
	const char *func = argpool->func;

	if (r == NULL) {
		u_int i, own = argpool->mutex, start = obm_tget(obm_last_found);

		if (obm_lost && clear > 0)
			bogus = pool_uses(pool, p, clear);
		for (i = 0; i < mopts.malloc_mutexes; i++) {
			u_int j = (start + i) & (mopts.malloc_mutexes - 1);

			if (j == own)
				continue;
			pool->active--;
			obm_unlock_pool(pool);
			pool = mopts.malloc_pool[j];
			obm_lock_pool(pool);
			pool->active++;
#ifdef OBM_TEST_HOOKS
			atomic_fetch_add_explicit(&obm_pools_searched, 1,
			    memory_order_relaxed);
#endif
			r = find(pool, p);
			if (r != NULL) {
				obm_tset(obm_last_found, j);
				*saved_function = pool->func;
				pool->func = func;
				break;
			}
			if (obm_lost && clear > 0 && !bogus)
				bogus = pool_uses(pool, p, clear);
		}
		if (r == NULL && obm_lost && !bogus) {
			/*
			 * OBM FIX (#4): in a fork child, p may belong to a
			 * pool set aside at the fork.  free() leaks it (the
			 * caller asked with lost_ok); nothing else can work
			 * without that pool's metadata.
			 */
			if (lost_ok) {
				*saved_function = pool->func;
				pool->func = func;
				*foundpool = pool;
				return NULL;
			}
			pool->func = func;
			wrterror(pool, "%p: from a pool that was busy at "
			    "fork(), or bogus", p);
		}
		if (r == NULL) {
			pool->func = func;	/* OTTO FIX (#10) */
			wrterror(pool, "bogus pointer (double free?) %p", p);
		}
	}
	*foundpool = pool;
	return r;
}

/*
 * OTTO FIX (#2): is p still waiting in the delayed-free list?  Without
 * this, a second free() of p was caught only if it drew the same one of
 * the 16 slots, and realloc() of a freed p could return it as live.
 * Sixteen pointer compares; the 'F' option additionally validates junk.
 */
static inline void
check_delayed(struct dir_info *pool, void *p, const char *what)
{
	u_int i;

	for (i = 0; i <= MALLOC_DELAYED_CHUNK_MASK; i++)
		if (pool->delayed_chunks[i] == p)
			wrterror(pool, "%s %p", what, p);
}

/*
 * OBM FIX (#9): a block that grows or moves in place would make its old
 * canary readable as data, and a canary that can be read can be forged
 * (it depends only on its address and the key).  Overwrite it with junk
 * first: up to CHUNK_CHECK_LENGTH bytes from "from", not past "end".
 * OBM FIX (#40): the same when a block is freed.  The next owner of the
 * memory could read the old canary, and it is good again for a later block
 * of the same size there.
 */
static inline void
hide_canary(void *p, size_t from, size_t end)
{
	size_t n;

	if (!mopts.chunk_canaries || from >= end)
		return;
	n = end - from;
	if (n > CHUNK_CHECK_LENGTH)
		n = CHUNK_CHECK_LENGTH;
	memset((char *)p + from, SOME_JUNK, n);
}

static void
ofree(struct dir_info **argpool, void *p, int clear, int check, size_t argsz)
{
	struct region_info *r;
	struct dir_info *pool;
	const char *saved_function;
	size_t sz;

	r = findpool(p, *argpool, &pool, &saved_function, 1,
	    clear ? argsz : 0);
	if (r == NULL) {		/* OBM FIX (#4): leaked, see findpool */
		/*
		 * OBM FIX (#39): freezero() must clear it all the same.  The
		 * size can only be the caller's: the lost pool's records may
		 * be half-updated.  findpool() has made sure that no other
		 * pool uses this memory.  For the same reason, free() cannot
		 * clear a block of malloc_conceal() here.
		 */
		if (clear && argsz > 0)
			obm_explicit_bzero(p, argsz);
		if (*argpool != pool) {
			pool->func = saved_function;
			*argpool = pool;
		}
		return;
	}

	REALSIZE(sz, r);
	if (check) {
		if (sz <= MALLOC_MAXCHUNK) {
			if (mopts.chunk_canaries && sz > 0) {
				struct chunk_info *info =
				    (struct chunk_info *)r->size;
				uint32_t chunknum =
				    find_chunknum(pool, info, p, 0);

				if (info->bits[info->offset + chunknum] < argsz)
					wrterror(pool, "recorded size %hu"
					    " < %zu",
					    info->bits[info->offset + chunknum],
					    argsz);
			} else {
				if (sz < argsz)
					wrterror(pool, "chunk size %zu < %zu",
					    sz, argsz);
			}
		} else if (REQSIZE(r, sz) < argsz) {	/* OBM FIX (#7) */
			wrterror(pool, "recorded size %zu < %zu",
			    REQSIZE(r, sz), argsz);
		}
	}
	/*
	 * OBM FIX (#50): a block of malloc_conceal() is always cleared.
	 * OBM FIX (#72): and all of a block is, not only the bytes that
	 * freezero() was told of: realloc() may have made it smaller where it
	 * was, or moved it within its page, and left data in the rest.
	 */
	if (pool->mmap_flag)
		clear = 1;
	if (sz > MALLOC_MAXCHUNK) {
		if (!MALLOC_MOVE_COND(sz)) {
			if (r->p != p)
				wrterror(pool, "bogus pointer %p", p);
		} else if (p != MALLOC_MOVE(r->p, sz))
			wrterror(pool, "bogus moved pointer %p", p);
		if (mopts.chunk_canaries) {	/* OBM FIX (#7, #67) */
			validate_canary(pool, p, REQSIZE(r, sz),
			    large_end(r, p, sz));
			/* OBM FIX (#40) */
			hide_canary(p, REQSIZE(r, sz), large_end(r, p, sz));
		}
		if (sz < mopts.malloc_guard)
			wrterror(pool, "guard size");
		/* the guard page stays closed, see open_size() */
		unmap(pool, r->p, PAGEROUND(sz),
		    clear ? PAGEROUND(sz - mopts.malloc_guard) : 0);
		delete(pool, r);
	} else {
		void *tmp;
		u_int i, chunknum;

		/* Validate and optionally canary check */
		struct chunk_info *info = (struct chunk_info *)r->size;
		if (B2SIZE(info->bucket) != sz)
			wrterror(pool, "internal struct corrupt");

		if (!mopts.malloc_freecheck)		/* OTTO FIX (#2) */
			check_delayed(pool, p, "double free");
		if (mopts.malloc_freecheck) {
			for (i = 0; i <= MALLOC_DELAYED_CHUNK_MASK; i++) {
				tmp = pool->delayed_chunks[i];
				if (tmp == p)
					wrterror(pool,
					    "double free %p", p);
				if (tmp != NULL) {
					size_t tmpsz;

					r = find(pool, tmp);
					if (r == NULL)
						wrterror(pool,
						    "bogus pointer ("
						    "double free?) %p", tmp);
					REALSIZE(tmpsz, r);
					validate_junk(pool, tmp, tmpsz);
				}
			}
		}
		/*
		 * OBM FIX (#46): after the checks for a double free, whose
		 * canary is gone (OBM FIX #40)
		 */
		chunknum = find_chunknum(pool, info, p, mopts.chunk_canaries);

		if (clear && sz > 0)			/* OBM FIX (#72) */
			obm_explicit_bzero(p, sz);
		if (mopts.chunk_canaries && sz > 0)	/* OBM FIX (#40) */
			hide_canary(p, info->bits[info->offset + chunknum], sz);
		junk_free(pool->malloc_junk, p, sz);

		i = getrbyte(pool) & MALLOC_DELAYED_CHUNK_MASK;
		tmp = p;
		p = pool->delayed_chunks[i];
		if (tmp == p)
			wrterror(pool, "double free %p", p);
		pool->delayed_chunks[i] = tmp;
		if (p != NULL) {
			r = find(pool, p);
			if (r == NULL)
				wrterror(pool,
				    "bogus pointer (double free?) %p", p);
			if (!mopts.malloc_freecheck) {
				REALSIZE(sz, r);
				validate_junk(pool, p, sz);
			}
			free_bytes(pool, r, p);
		}
	}

	if (*argpool != pool) {
		pool->func = saved_function;
		*argpool = pool;
	}
}

/*
 * free() for this allocator's own pointers (obm_realloc_own() below is
 * realloc()'s): the public functions pass other zones' pointers on
 * first, on Darwin.  Never name these obm_<standard name>: with
 * -DOBM_PREFIX that is the public function (tests/fuzz_ops_prefix).
 */
static void
obm_free_own(void *ptr)
{
	struct dir_info *d;
	int saved_errno = errno;

	/* This is legal. */
	if (ptr == NULL)
		return;

	d = getpool();
	if (d == NULL)
		wrterror(d, "free() called before allocation");
	obm_lock_pool(d);
	d->func = "free";
	if (d->active++) {
		malloc_recurse(d);
		return;
	}
	ofree(&d, ptr, 0, 0, 0);
	d->active--;
	obm_unlock_pool(d);
	errno = saved_errno;
}

OBM_EXPORT void
OBM_NAME(free)(void *ptr)
{
#if OBM_MALLOC_ZONE
	malloc_zone_t *z = obm_zone_other(ptr);

	if (z != NULL) {
		malloc_zone_free(z, ptr);
		return;
	}
#endif
	obm_free_own(ptr);
}

OBM_EXPORT void
OBM_NAME(freezero)(void *ptr, size_t sz)
{
	struct dir_info *d;
	int saved_errno = errno;

	/* This is legal. */
	if (ptr == NULL)
		return;

	d = getpool();
	if (d == NULL)
		wrterror(d, "freezero() called before allocation");
	obm_lock_pool(d);
	d->func = "freezero";
	if (d->active++) {
		malloc_recurse(d);
		return;
	}
	ofree(&d, ptr, 1, 1, sz);
	d->active--;
	obm_unlock_pool(d);
	errno = saved_errno;
}

static void *
orealloc(struct dir_info **argpool, void *p, size_t newsz)
{
	struct region_info *r;
	struct dir_info *pool;
	const char *saved_function;
	struct chunk_info *info = NULL;
	size_t oldsz, goldsz, gnewsz, datasz, oldend = 0;
	void *q, *ret;
	uint32_t chunknum = 0;
	int forced;

	if (p == NULL)
		return omalloc(*argpool, newsz, 0);

	if (newsz >= SIZE_MAX - mopts.malloc_guard - MALLOC_PAGESIZE) {
		errno = ENOMEM;
		return  NULL;
	}

	r = findpool(p, *argpool, &pool, &saved_function, 0, 0);

	REALSIZE(oldsz, r);
	if (oldsz <= MALLOC_MAXCHUNK) {
		check_delayed(pool, p, "realloc of freed pointer"); /* OTTO FIX (#2) */
		/*
		 * OBM FIX (#62): always, not only with canaries: a pointer
		 * into the middle of a small block, or to one freed long ago,
		 * came back as live, and was then given out again.
		 * OBM FIX (#63): and look at the canary, here and below: what
		 * follows may overwrite it.
		 */
		info = (struct chunk_info *)r->size;
		chunknum = find_chunknum(pool, info, p, mopts.chunk_canaries);
	} else if (!MALLOC_MOVE_COND(oldsz) ? r->p != p :
	    p != MALLOC_MOVE(r->p, oldsz)) {
		/*
		 * OBM FIX (#8): a pointer into the middle of a large block,
		 * which free() rejects, was taken for the block itself.
		 */
		wrterror(pool, "bogus pointer %p", p);
	} else {
		oldend = large_end(r, p, oldsz);
		if (mopts.chunk_canaries)
			validate_canary(pool, p, REQSIZE(r, oldsz), oldend);
	}

	goldsz = oldsz;
	if (oldsz > MALLOC_MAXCHUNK) {
		if (oldsz < mopts.malloc_guard)
			wrterror(pool, "guard size");
		oldsz -= mopts.malloc_guard;
	}
	/*
	 * OBM FIX (#9, #7): how much of the block is data: with canaries,
	 * what was asked for, not the slot, which ends in canary bytes.
	 */
	if (oldsz > MALLOC_MAXCHUNK)
		datasz = r->req ? r->req - 1 : oldsz;
	else if (mopts.chunk_canaries && oldsz > 0)
		datasz = info->bits[info->offset + chunknum];
	else
		datasz = oldsz;

	gnewsz = newsz;
	if (gnewsz > MALLOC_MAXCHUNK)
		gnewsz += mopts.malloc_guard;

	forced = mopts.malloc_realloc || pool->mmap_flag;
	if (newsz > MALLOC_MAXCHUNK && oldsz > MALLOC_MAXCHUNK && !forced) {
		/* First case: from n pages sized allocation to m pages sized
		   allocation, m > n */
		size_t roldsz = PAGEROUND(goldsz);
		size_t rnewsz = PAGEROUND(gnewsz);

		if (rnewsz < roldsz && rnewsz > roldsz / 2 &&
		    roldsz - rnewsz < mopts.def_maxcache * MALLOC_PAGESIZE &&
		    !mopts.malloc_guard) {
			/*
			 * The block keeps its pages.  OBM FIX (#65): record
			 * what was asked for; nothing did, and an overflow
			 * into the rest went unnoticed.
			 */
			hide_canary(p, datasz, oldend);
			r->req = newsz + 1;
			if (mopts.chunk_canaries)
				fill_canary(p, newsz, oldend);
			ret = p;
			goto done;
		}

		if (rnewsz > roldsz) {
			/* try to extend existing region */
			if (!mopts.malloc_guard) {
				void *hint = (char *)r->p + roldsz;
				size_t needed = rnewsz - roldsz;

				q = MMAPA(hint, needed, mopts.map_noreplace |
				    pool->mmap_flag);
				/*
				 * OBM FIX (#1): without a flag that refuses
				 * to replace a mapping, the hint is only a
				 * hint, and the kernel may map the pages
				 * elsewhere.  They used to leak.
				 */
				if (q != MAP_FAILED && q != hint)
					munmap(q, needed);
				if (q == hint) {
					if (pool->malloc_junk == 2)
						memset(q, SOME_JUNK, needed);
					r->size = gnewsz;
					r->req = 0;
					/* OBM FIX (#9) */
					hide_canary(p, datasz, oldend);
					if (r->p != p) {
						/* old pointer is moved */
						memmove(r->p, p, datasz);
						p = r->p;
					}
					if (mopts.chunk_canaries)
						fill_canary(p, newsz,
						    PAGEROUND(newsz));
					ret = p;
					goto done;
				}
			}
		} else if (rnewsz < roldsz) {
			/*
			 * shrink number of pages
			 * OBM FIX (#43): the old canary may lie among the
			 * pages that stay, if an earlier shrink failed.
			 */
			hide_canary(p, datasz, oldend);
			if (mopts.malloc_guard) {
				char *guard = (char *)r->p + rnewsz -
				    mopts.malloc_guard;

				/* data until now; nothing opens it again */
				memset(guard, 0, mopts.malloc_guard);
				if (mprotect(guard, mopts.malloc_guard,
				    PROT_NONE)) {
					/*
					 * OBM FIX (#38): the block keeps its
					 * pages; record what was asked for.
					 */
					r->req = newsz + 1;
					if (mopts.chunk_canaries)
						fill_canary(p, newsz, roldsz -
						    mopts.malloc_guard);
					ret = p;
					goto done;
				}
			}
			release(pool, (char *)r->p + rnewsz, roldsz - rnewsz,
			    0);
			r->size = gnewsz;
			r->req = 0;
			if (MALLOC_MOVE_COND(gnewsz)) {
				void *pp = MALLOC_MOVE(r->p, gnewsz);
				memmove(pp, p, newsz);
				p = pp;
			}
			if (mopts.chunk_canaries)
				fill_canary(p, newsz, large_end(r, p, gnewsz));
			ret = p;
			goto done;
		} else {
			/* number of pages remains the same */
			void *pp = r->p;

			hide_canary(p, datasz, oldend);	/* OBM FIX (#9) */
			r->size = gnewsz;
			r->req = 0;
			if (MALLOC_MOVE_COND(gnewsz))
				pp = MALLOC_MOVE(r->p, gnewsz);
			if (p != pp) {
				memmove(pp, p, datasz < newsz ? datasz : newsz);
				p = pp;
			}
			if (p == r->p && newsz > oldsz &&
			    pool->malloc_junk == 2)
				memset((char *)p + newsz, SOME_JUNK,
				    rnewsz - mopts.malloc_guard - newsz);
			/*
			 * OBM FIX (#49): free() looked for no canary where
			 * the block counts as moved, if by 0 bytes, and never
			 * hid the one written here.  It does since #67.
			 */
			if (mopts.chunk_canaries)
				fill_canary(p, newsz, large_end(r, p, gnewsz));
			ret = p;
			goto done;
		}
	}
	if (oldsz <= MALLOC_MAXCHUNK && oldsz > 0 &&
	    newsz <= MALLOC_MAXCHUNK && newsz > 0 &&
	    !forced && find_bucket(newsz) == find_bucket(oldsz)) {
		/* do not reallocate if new size fits good in existing chunk */
		if (pool->malloc_junk == 2)
			memset((char *)p + newsz, SOME_JUNK, oldsz - newsz);
		if (mopts.chunk_canaries) {
			/* OBM FIX (#9) */
			hide_canary(p, datasz, B2SIZE(info->bucket));
			info->bits[info->offset + chunknum] = newsz;
			fill_canary(p, newsz, B2SIZE(info->bucket));
		}
		ret = p;
	} else if (newsz != oldsz || forced) {
		/* create new allocation */
		q = omalloc(pool, newsz, 0);
		if (q == NULL) {
			ret = NULL;
			goto done;
		}
		if (newsz != 0 && datasz != 0)		/* OBM FIX (#9) */
			memcpy(q, p, datasz < newsz ? datasz : newsz);
		ofree(&pool, p, 0, 0, 0);
		ret = q;
	} else {
		/* oldsz == newsz */
		if (newsz != 0)
			wrterror(pool, "realloc internal inconsistency");
		ret = p;
	}
done:
	if (*argpool != pool) {
		pool->func = saved_function;
		*argpool = pool;
	}
	return ret;
}

static void *
obm_realloc_own(void *ptr, size_t size)
{
	struct dir_info *d;
	void *r;
	int saved_errno = errno;

	PROLOGUE(getpool(), "realloc")
	r = orealloc(&d, ptr, size);
	EPILOGUE()
	return r;
}

OBM_EXPORT void *
OBM_NAME(realloc)(void *ptr, size_t size)
{
#if OBM_MALLOC_ZONE
	malloc_zone_t *z = obm_zone_other(ptr);

	if (z != NULL)
		return malloc_zone_realloc(z, ptr, size);
#endif
	return obm_realloc_own(ptr, size);
}

/*
 * This is sqrt(SIZE_MAX+1), as s1*s2 <= SIZE_MAX
 * if both s1 < MUL_NO_OVERFLOW and s2 < MUL_NO_OVERFLOW
 */
#define MUL_NO_OVERFLOW	(1UL << (sizeof(size_t) * 4))

OBM_EXPORT void *
OBM_NAME(calloc)(size_t nmemb, size_t size)
{
	struct dir_info *d;
	void *r;
	int saved_errno = errno;

	PROLOGUE(getpool(), "calloc")
	if ((nmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) &&
	    nmemb > 0 && SIZE_MAX / nmemb < size) {
		d->active--;
		obm_unlock_pool(d);
		if (mopts.malloc_xmalloc)
			wrterror(d, "out of memory");
		errno = ENOMEM;
		return NULL;
	}

	size *= nmemb;
	r = omalloc(d, size, 1);
	EPILOGUE()
	return r;
}

OBM_EXPORT void *
OBM_NAME(calloc_conceal)(size_t nmemb, size_t size)
{
	struct dir_info *d;
	void *r;
	int saved_errno = errno;

	PROLOGUE(getconcealpool(), "calloc_conceal")
	if ((nmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) &&
	    nmemb > 0 && SIZE_MAX / nmemb < size) {
		d->active--;
		obm_unlock_pool(d);
		if (mopts.malloc_xmalloc)
			wrterror(d, "out of memory");
		errno = ENOMEM;
		return NULL;
	}

	size *= nmemb;
	r = omalloc(d, size, 1);
	EPILOGUE()
	return r;
}

static void *
orecallocarray(struct dir_info **argpool, void *p, size_t oldsize,
    size_t newsize)
{
	struct region_info *r;
	struct dir_info *pool;
	const char *saved_function;
	void *newptr;
	size_t sz, end, keep = oldsize < newsize ? oldsize : newsize;

	if (p == NULL)
		return omalloc(*argpool, newsize, 1);

	/*
	 * OBM FIX (#6): upstream returned p here when oldsize == newsize,
	 * before any of the checks below: a freed or bogus pointer came
	 * back as live.  That case now returns after them.
	 */
	r = findpool(p, *argpool, &pool, &saved_function, 0, 0);

	REALSIZE(sz, r);
	if (sz <= MALLOC_MAXCHUNK) {
		if (mopts.chunk_canaries && sz > 0) {
			struct chunk_info *info = (struct chunk_info *)r->size;
			uint32_t chunknum = find_chunknum(pool, info, p, 0);

			if (info->bits[info->offset + chunknum] != oldsize)
				wrterror(pool, "recorded size %hu != %zu",
				    info->bits[info->offset + chunknum],
				    oldsize);
		} else {
			if (sz < oldsize)
				wrterror(pool, "chunk size %zu < %zu",
				    sz, oldsize);
		}
	} else {
		if (REQSIZE(r, sz) < oldsize)		/* OBM FIX (#7) */
			wrterror(pool, "recorded size %zu < %zu",
			    REQSIZE(r, sz), oldsize);
		/*
		 * OTTO FIX (#1): posix_memalign() and aligned_alloc() record
		 * a whole page for any smaller request, so for a one-page
		 * block every old size up to a page is legitimate.
		 * OTTO FIX (#5): realloc() shrinks a block in place, keeping
		 * the old recorded size, whenever the new size still needs
		 * more than half of the pages.  Accept every old size such a
		 * realloc can leave behind; compare in pages, as it does.
		 * OBM FIX (#24): with guard pages realloc() always records
		 * the new size, so upstream's stricter test holds.  Counting
		 * the guard as data let a block of two pages pass with any
		 * old size.
		 * OBM FIX (#38): a shrunk block may have kept its pages; the
		 * size it was shrunk to is then recorded.
		 */
		if (r->req != oldsize + 1 &&
		    sz - mopts.malloc_guard != MALLOC_PAGESIZE &&
		    (mopts.malloc_guard ?
		    oldsize < (sz - mopts.malloc_guard) / 2 :
		    PAGEROUND(oldsize) <= PAGEROUND(sz) / 2))
			wrterror(pool,
			    "recorded size %zu inconsistent with %zu",
			    sz - mopts.malloc_guard, oldsize);
	}

	/*
	 * OBM FIX (#6): a live block only.  OBM FIX (#66): also before it is
	 * copied; free() below looks at it too late.
	 */
	if (sz <= MALLOC_MAXCHUNK) {
		check_delayed(pool, p, "double free");
		find_chunknum(pool, (struct chunk_info *)r->size, p,
		    mopts.chunk_canaries);
	} else if (!MALLOC_MOVE_COND(sz) ? r->p != p :
	    p != MALLOC_MOVE(r->p, sz))
		wrterror(pool, "bogus pointer %p", p);
	else if (mopts.chunk_canaries)
		validate_canary(pool, p, REQSIZE(r, sz), large_end(r, p, sz));

	if (oldsize == newsize) {
		newptr = p;
		goto done;
	}

	newptr = omalloc(pool, newsize, 0);
	if (newptr == NULL)
		goto done;

	memcpy(newptr, p, keep);
	end = usable_end(newsize);
	if (end > keep)
		memset((char *)newptr + keep, 0, end - keep);

	/*
	 * OTTO FIX (#1): discard the whole old block, not just oldsize
	 * bytes.  The old size is now allowed to be smaller than the block
	 * (see above), and recallocarray() promises that memory becoming
	 * unallocated is cleared.
	 */
	ofree(&pool, p, 1, 0,
	    sz > MALLOC_MAXCHUNK ? sz - mopts.malloc_guard : sz);

done:
	if (*argpool != pool) {
		pool->func = saved_function;
		*argpool = pool;
	}

	return newptr;
}

OBM_EXPORT void *
OBM_NAME(recallocarray)(void *ptr, size_t oldnmemb, size_t newnmemb, size_t size)
{
	struct dir_info *d;
	size_t oldsize = 0, newsize;
	void *r;
	int saved_errno = errno;

	PROLOGUE(getpool(), "recallocarray")

	if ((newnmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) &&
	    newnmemb > 0 && SIZE_MAX / newnmemb < size) {
		d->active--;
		obm_unlock_pool(d);
		if (mopts.malloc_xmalloc)
			wrterror(d, "out of memory");
		errno = ENOMEM;
		return NULL;
	}
	newsize = newnmemb * size;

	if (ptr != NULL) {
		if ((oldnmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) &&
		    oldnmemb > 0 && SIZE_MAX / oldnmemb < size) {
			d->active--;
			obm_unlock_pool(d);
			errno = EINVAL;
			return NULL;
		}
		oldsize = oldnmemb * size;
	}

	r = orecallocarray(&d, ptr, oldsize, newsize);
	EPILOGUE()
	return r;
}

static void *
mapalign(struct dir_info *d, size_t alignment, size_t sz, int zero_fill)
{
	char *p, *q;

	if (alignment < MALLOC_PAGESIZE || ((alignment - 1) & alignment) != 0)
		wrterror(d, "mapalign bad alignment");
	if (sz != PAGEROUND(sz))
		wrterror(d, "mapalign round");

	/* Allocate sz + alignment bytes of memory, which must include a
	 * subrange of size bytes that is properly aligned.  Unmap the
	 * other bytes, and then return that subrange.
	 */

	/* We need sz + alignment to fit into a size_t. */
	if (alignment > SIZE_MAX - sz)
		return MAP_FAILED;

	p = map(d, sz + alignment, zero_fill);
	if (p == MAP_FAILED)
		return MAP_FAILED;
	q = (char *)(((uintptr_t)p + alignment - 1) & ~(alignment - 1));
	/* OBM FIX (#38): fail, rather than lose the rest at every call */
	if (q != p && unmap_refused(d, p, q - p)) {
		release(d, p, sz + alignment, 0);
		return MAP_FAILED;
	}
	if (unmap_refused(d, q + sz, alignment - (q - p))) {
		release(d, q, sz + alignment - (q - p), 0);
		return MAP_FAILED;
	}

	return q;
}

static void *
omemalign(struct dir_info *pool, size_t alignment, size_t sz, int zero_fill)
{
	size_t psz;
	void *p;
	size_t reqsz = sz;		/* OTTO FIX (#1) */

	/* If between half a page and a page, avoid MALLOC_MOVE. */
	if (sz > MALLOC_MAXCHUNK && sz < MALLOC_PAGESIZE)
		sz = MALLOC_PAGESIZE;
	if (alignment <= MALLOC_PAGESIZE) {
		size_t pof2;
		/*
		 * max(size, alignment) rounded up to power of 2 is enough
		 * to assure the requested alignment. Large regions are
		 * always page aligned.
		 */
		if (sz < alignment)
			sz = alignment;
		if (sz < MALLOC_PAGESIZE) {
			pof2 = MALLOC_MINSIZE;
			while (pof2 < sz)
				pof2 <<= 1;
		} else
			pof2 = sz;
		p = omalloc(pool, pof2, zero_fill);
		/*
		 * OTTO FIX (#1): the chunk was sized for the alignment, not
		 * the request.  With canaries, record the requested size and
		 * put the canary right after it, as malloc() does; otherwise
		 * recallocarray() rejects the true old size, and overflows
		 * into the padding go unnoticed.
		 */
		if (p != NULL && mopts.chunk_canaries &&
		    pof2 > MALLOC_MAXCHUNK && reqsz < pof2) {
			/* OBM FIX (#7): a page from its start; canary too */
			struct region_info *r = find(pool, p);

			if (r == NULL)
				wrterror(pool, "bogus pointer %p", p);
			r->req = reqsz + 1;
			fill_canary(p, reqsz, PAGEROUND(pof2));
		} else if (p != NULL && mopts.chunk_canaries &&
		    pof2 <= MALLOC_MAXCHUNK && reqsz < pof2) {
			struct region_info *r = find(pool, p);
			struct chunk_info *info;
			uint32_t chunknum;

			if (r == NULL)
				wrterror(pool, "bogus pointer %p", p);
			info = (struct chunk_info *)r->size;
			chunknum = find_chunknum(pool, info, p, 0);
			info->bits[info->offset + chunknum] = reqsz;
			fill_canary(p, reqsz, B2SIZE(info->bucket));
		}
		return p;
	}

	if (sz >= SIZE_MAX - mopts.malloc_guard - MALLOC_PAGESIZE) {
		errno = ENOMEM;
		return NULL;
	}

	if (sz < MALLOC_PAGESIZE)
		sz = MALLOC_PAGESIZE;
	sz += mopts.malloc_guard;
	psz = PAGEROUND(sz);

	p = mapalign(pool, alignment, psz, zero_fill);
	if (p == MAP_FAILED) {
		errno = ENOMEM;
		return NULL;
	}

	if ((mopts.malloc_guard &&	/* OBM FIX (#38), see omalloc() */
	    mprotect((char *)p + psz - mopts.malloc_guard,
	    mopts.malloc_guard, PROT_NONE)) || insert(pool, p, sz)) {
		unmap(pool, p, psz, 0);
		errno = ENOMEM;
		return NULL;
	}

	if (pool->malloc_junk == 2) {
		if (zero_fill)
			memset((char *)p + sz - mopts.malloc_guard,
			    SOME_JUNK, psz - sz);
		else
			memset(p, SOME_JUNK, psz - mopts.malloc_guard);
	}
	if (mopts.chunk_canaries) {
		if (reqsz < sz - mopts.malloc_guard) {	/* OBM FIX (#7) */
			struct region_info *r = find(pool, p);

			if (r == NULL)
				wrterror(pool, "bogus pointer %p", p);
			r->req = reqsz + 1;
			fill_canary(p, reqsz, psz - mopts.malloc_guard);
		} else
			fill_canary(p, sz - mopts.malloc_guard,
			    psz - mopts.malloc_guard);
	}

	return p;
}

OBM_EXPORT int
OBM_NAME(posix_memalign)(void **memptr, size_t alignment, size_t size)
{
	struct dir_info *d;
	int res, saved_errno = errno;
	void *r;

	/* Make sure that alignment is a large enough power of 2. */
	if (((alignment - 1) & alignment) != 0 || alignment < sizeof(void *))
		return EINVAL;

	d = getpool();
	if (d == NULL) {
		obm_init();
		d = getpool();
	}
	obm_lock_pool(d);
	d->func = "posix_memalign";
	if (d->active++) {
		malloc_recurse(d);
		goto err;
	}
	r = omemalign(d, alignment, size, 0);
	d->active--;
	obm_unlock_pool(d);
	if (r == NULL) {
		if (mopts.malloc_xmalloc)
			wrterror(d, "out of memory");
		goto err;
	}
	errno = saved_errno;
	*memptr = r;
	return 0;

err:
	res = errno;
	errno = saved_errno;
	return res;
}

OBM_EXPORT void *
OBM_NAME(aligned_alloc)(size_t alignment, size_t size)
{
	struct dir_info *d;
	int saved_errno = errno;
	void *r;

	/* Make sure that alignment is a positive power of 2. */
	if (((alignment - 1) & alignment) != 0 || alignment == 0) {
		errno = EINVAL;
		return NULL;
	}
	/*
	 * OTTO FIX (#9): C11 required size to be a multiple of alignment;
	 * C17 and C23 dropped that rule (DR 460) and glibc never enforced
	 * it.  omemalign() handles any size, so accept them all.
	 */

	PROLOGUE(getpool(), "aligned_alloc")
	r = omemalign(d, alignment, size, 0);
	EPILOGUE()
	return r;
}

/* ------------------------------------------------------------------ */
/* Porting layer, part 2: start-up and fork                           */
/* ------------------------------------------------------------------ */

static pthread_mutex_t obm_init_lock = PTHREAD_MUTEX_INITIALIZER;
OBM_THREAD_VAR(int, obm_initialising);

/*
 * fork(2).  No pool lock is held across fork (OBM FIX #4; see the pool
 * locks above for why that deadlocked).  The child instead resets every
 * pool lock -- a thread that held one does not exist there -- and
 * resets every pool that was busy at the moment of the fork, since its
 * state may be half-updated: obm_reset_pools().  The old pool's memory
 * is never touched again: free() of it leaks it, realloc() and the like
 * abort, since they would need its metadata.
 *
 * OBM FIX (#68): nor is the init lock held (it was).  These handlers are
 * registered when setup is over, so nobody needs it any more; but a fork()
 * from a signal handler, or from another library's fork handler, that came
 * between them waited for it, for ever.  (Blocking all signals there, as a
 * first fix did, makes a garbage collector wait for ever that stops threads
 * with signals.)
 */
#define OBM_FORK_SPINS		100
/*
 * OBM FIX (#14): the wait is bounded in time too, at 2 ms.  A yield may
 * hand the CPU to another runnable thread for a whole time slice: on
 * Solaris, with 16 threads busy in malloc on 2 CPUs, 100 yields made one
 * fork() take up to 8 seconds.  Waiting longer gains nothing, since the
 * child replaces the pools that are still busy.
 */
#define OBM_FORK_WAIT_NS	2000000L

#ifdef OBM_TEST_HOOKS
/* Test hook (hidden): how often the library has yielded the CPU. */
OBM_HIDDEN unsigned long	obm_test_yields(void);

static atomic_ulong obm_yields;

unsigned long
obm_test_yields(void)
{
	return atomic_load(&obm_yields);
}
#endif

/* one step of a wait: for busy pools in fork(), or for a new child's reset */
static void
obm_fork_yield(void)
{
#ifdef OBM_TEST_HOOKS
	atomic_fetch_add(&obm_yields, 1);
#endif
	sched_yield();
#ifdef OBM_TEST_HOOKS
	if (obm_slow_yield_ms != 0) {
		struct timespec ts = { 0, (long)obm_slow_yield_ms * 1000000L };

		nanosleep(&ts, NULL);
	}
#endif
}

static void
obm_atfork_prepare(void)
{
	struct timespec t0, t;
	int i, spin, timed;

	/* in a signal handler that interrupted malloc: its pool is mid-way */
	if (obm_tget(obm_held) != 0 || obm_tget(obm_initialising))
		wrterror(NULL, "fork() called while malloc was active (from "
		    "a signal handler?)");
	/*
	 * Give pools in use a moment to finish, so that fewer are set aside
	 * in the child.  Never wait for them: their owners may be blocked on
	 * a lock that the C library holds across fork.  Without a clock,
	 * only the count bounds the wait.
	 */
	timed = clock_gettime(CLOCK_MONOTONIC, &t0) == 0;
	for (spin = 0; spin < OBM_FORK_SPINS; spin++) {
		for (i = 0; i < OBM_MAX_POOLS; i++)
			if (atomic_load_explicit(&obm_mutexes[i].s.busy,
			    memory_order_acquire))
				break;
		if (i == OBM_MAX_POOLS)
			break;
		if (timed && clock_gettime(CLOCK_MONOTONIC, &t) == 0 &&
		    (t.tv_sec - t0.tv_sec) * 1000000000L +
		    (t.tv_nsec - t0.tv_nsec) >= OBM_FORK_WAIT_NS)
			break;
		obm_fork_yield();
	}
}

/*
 * In a fork child (single-threaded): each pool in lost starts afresh in
 * its own descriptor, wiped and set up as _malloc_init() would.  Its old
 * state (region table, chunk lists, caches) is dropped, and that memory
 * is leaked, never reused.  The descriptors are in the read/write middle
 * of the sealed pool block, and the table of pools on the options page
 * is not written: it stays sealed (OBM FIX #16).  This works at any depth
 * of forks; replacing the descriptor with a new mapping, as before,
 * meant writing the table.
 */
static void
obm_reset_pools(uint32_t lost)
{
	struct dir_info *d;
	u_int i;

	for (i = 0; i < mopts.malloc_mutexes; i++) {
		if (!(lost & ((uint32_t)1 << i)))
			continue;
		d = mopts.malloc_pool[i];
		memset(d, 0, sizeof(*d));
#ifdef OBM_TEST_HOOKS
		(void)obm_test_pthread_call("obm_reset_pools");
#endif
		omalloc_poolsetup(d, i);
	}
}

#if OBM_NODUMP_AGAIN
/*
 * OBM FIX (#74): in a fork child, where the kernel does not pass on the mark:
 * keep out of core dumps again what the parent kept out, that is the options
 * page with the canaries' key, the random state, and all memory from
 * malloc_conceal(), with the pool's own records about it.  Best effort, as in
 * the parent.
 */
static void
obm_nodump_again(int conceal_pool_lost)
{
	struct dir_info *d = mopts.malloc_pool[0];
	struct chunk_info *info;
	int saved_errno = errno;
	size_t i, len;
	void *p, *last = NULL;

	if (((uintptr_t)&malloc_readonly & MALLOC_PAGEMASK) == 0)
		(void)madvise((void *)&malloc_readonly,
		    sizeof(malloc_readonly), MADV_DONTDUMP);
	(void)madvise((void *)mopts.reservoir, OBM_RESERVOIRS_SIZE,
	    MADV_DONTDUMP);
	/* a pool that was busy at fork() may have been cut off in mid-change */
	if (conceal_pool_lost)
		goto done;
	if (mopts.malloc_canary != (d->canary1 ^ (uint32_t)(uintptr_t)d) ||
	    d->canary1 != ~d->canary2)
		wrterror(d, "internal struct corrupt");
	/* what is left for new records */
	if (d->chunk_pages != NULL && d->chunk_pages_used < CHUNK_INFO_PAGES)
		(void)madvise((char *)d->chunk_pages + d->chunk_pages_used *
		    MALLOC_PAGESIZE, (CHUNK_INFO_PAGES - d->chunk_pages_used) *
		    MALLOC_PAGESIZE, MADV_DONTDUMP);
	if (d->regions_total > 0)
		(void)madvise((void *)d->r, PAGEROUND(d->regions_total *
		    sizeof(*d->r)), MADV_DONTDUMP);
	for (i = 0; i < d->regions_total; i++) {
		p = d->r[i].p;
		if (p == NULL)
			continue;
		len = PAGEROUND(d->r[i].size);
		/* a page of chunks has the bucket's number in the low bits */
		if (((uintptr_t)p & MALLOC_PAGEMASK) != 0) {
			info = (struct chunk_info *)d->r[i].size;
			(void)madvise(MASK_POINTER(info), MALLOC_PAGESIZE,
			    MADV_DONTDUMP);
			len = MALLOC_PAGESIZE;
		}
		(void)madvise(MASK_POINTER(p), len, MADV_DONTDUMP);
	}
	for (i = 0; i <= BUCKETS; i++)
		for (info = OBM_LIST_FIRST(&d->chunk_info_list[i]);
		    info != NULL; info = OBM_LIST_NEXT(info, entries)) {
			/* many are in one page, one after the other */
			if ((p = MASK_POINTER(info)) != last)
				(void)madvise(p, MALLOC_PAGESIZE,
				    MADV_DONTDUMP);
			last = p;
		}
done:
	errno = saved_errno;
}
#endif

/*
 * Put the allocator in order in a fork child.  zeroed: the kernel has cleared
 * the random state, and *mopts.settled with it.  When that says that all is
 * done, other threads go on, so it comes last.
 *
 * Another thread of the child may call fork() meanwhile, and then the
 * grandchild has to do all this again: until a pool is set up anew, it must
 * count as busy.  Signals are blocked (obm_block_signals()).
 */
static void
obm_child_reset(int zeroed)
{
	uint32_t lost = 0;
	int i, r;

	for (i = 0; i < OBM_MAX_POOLS; i++) {
		if (atomic_load_explicit(&obm_mutexes[i].s.busy,
		    memory_order_acquire))
			lost |= (uint32_t)1 << i;
		/*
		 * Its owner, if any, is not in this process.  Before the
		 * threads library is ready, nobody has used it (OBM FIX #10).
		 */
		if (!obm_threads_ready())
			continue;
		r = pthread_mutex_init(&obm_mutexes[i].s.m, NULL);
		if (r != 0)
			obm_lock_failed("cannot make a lock", r);
	}
	obm_random_forked();
	/*
	 * OBM FIX (#75): even if the kernel has cleared it.  A signal handler
	 * may have made this child in the middle of malloc() and returned into
	 * it, which then put its parent's seed there again.
	 */
	obm_reservoirs_forked();
	obm_seal_off = 1;		/* see obm_seal() */
	/* a new placement window: not the parent's (option M) */
	atomic_store_explicit(&obm_rwin, 0, memory_order_relaxed);
	atomic_store_explicit(&obm_rwin_uses, 0, memory_order_relaxed);
	if (lost != 0 && obm_is_ready()) {
		obm_reset_pools(lost);
		obm_lost |= lost;
	}
#if OBM_NODUMP_AGAIN
	if (obm_is_ready())
		obm_nodump_again(lost & 1);
#endif
	for (i = 0; i < OBM_MAX_POOLS; i++)
		if (lost & ((uint32_t)1 << i))
			atomic_store_explicit(&obm_mutexes[i].s.busy, 0,
			    memory_order_release);
	if (mopts.settled != NULL)
		atomic_store_explicit(mopts.settled,
		    zeroed ? OBM_SETTLED_CHILD : OBM_SETTLED,
		    memory_order_release);
}

/*
 * No signal handler runs while a thread puts the child in order: one that
 * allocated would wait for that thread, for ever.  Only there, and only in the
 * child: a signal that has to stop all threads (garbage collectors) is late,
 * not lost.  That thread takes no pool lock and waits for no other one, but
 * for the random generator's lock where the C library's is used, or where the
 * kernel cannot wipe memory and another thread allocates meanwhile.
 *
 * Not blocked: SIGABRT, and what obm_most_signals() leaves out.
 */
static int
obm_block_signals(sigset_t *old)
{
	sigset_t all;

	obm_most_signals(&all);
	(void)sigdelset(&all, SIGABRT);
	/* before the threads library is ready there is one thread only */
	return (obm_threads_ready() ? pthread_sigmask(SIG_BLOCK, &all, old) :
	    sigprocmask(SIG_BLOCK, &all, old)) == 0;
}

static void
obm_restore_signals(const sigset_t *old)
{
	if (obm_threads_ready())
		(void)pthread_sigmask(SIG_SETMASK, old, NULL);
	else
		(void)sigprocmask(SIG_SETMASK, old, NULL);
}

/*
 * The library's fork handler.  OBM FIX (#69): it leaves alone what an
 * allocation in another one has put in order already (obm_early_child()):
 * that one may have started threads.  Some systems promise to zero
 * *mopts.settled, and do not: then nothing has been put in order yet.
 */
static void
obm_atfork_child(void)
{
	sigset_t old;
	int blocked;

#ifdef OBM_TEST_HOOKS
	if (obm_unwiped && mopts.settled != NULL)
		atomic_store_explicit(mopts.settled, OBM_SETTLED,
		    memory_order_relaxed);
#endif
	if (obm_is_new_child())
		obm_early_child();
	else if (mopts.settled == NULL || atomic_load_explicit(mopts.settled,
	    memory_order_relaxed) == OBM_SETTLED) {
		blocked = obm_block_signals(&old);
		obm_child_reset(0);
		if (blocked)
			obm_restore_signals(&old);
	}
}

/*
 * Wait for another thread to put a new child in order.  That is over in a
 * moment; if not, sleep, so that a thread of lower real-time priority gets the
 * CPU too.
 */
static void
obm_wait_for_reset(unsigned int *rounds)
{
	struct timespec ts = { 0, 1000 * 1000 };
	int cancel;

	if (*rounds < 100) {
		(*rounds)++;
		obm_fork_yield();
		return;
	}
	cancel = obm_disable_cancel();	/* malloc() is no cancellation point */
	if (nanosleep(&ts, NULL) != 0 && errno != EINTR)
		obm_fork_yield();	/* a sandbox may refuse to sleep */
	obm_restore_cancel(cancel);
}

/*
 * The first use of a pool in a fork child whose *mopts.settled is zero.  One
 * thread puts the allocator in order; others that come meanwhile wait.  All in
 * a loop: a signal handler that runs here may make a child of this child past
 * libc's fork(), and return in it.  That one is new again, with nobody else to
 * do the work.
 */
OBM_THREAD_VAR(int, obm_settling);

static void
obm_early_child(void)
{
	int saved_errno = errno, expect, blocked;
	unsigned int rounds = 0;
	sigset_t old;

	/* made in a signal handler that interrupted malloc: as in fork() */
	if (obm_tget(obm_held) != 0 || obm_tget(obm_initialising))
		wrterror(NULL, "fork() called while malloc was active (from "
		    "a signal handler?)");
	/* never wait for oneself, should signals not have been blocked */
	if (obm_tget(obm_settling))
		wrterror(NULL, "recursive call");
	do {
		if (atomic_load_explicit(mopts.settled, memory_order_acquire) !=
		    OBM_NEW_CHILD) {
			obm_wait_for_reset(&rounds);
			continue;
		}
		expect = OBM_NEW_CHILD;
		blocked = obm_block_signals(&old);
		obm_tset(obm_settling, 1);
		if (atomic_compare_exchange_strong_explicit(mopts.settled,
		    &expect, OBM_SETTLING, memory_order_acquire,
		    memory_order_acquire))
			obm_child_reset(1);
		obm_tset(obm_settling, 0);
		if (blocked)
			obm_restore_signals(&old);
	} while (obm_is_new_child());
	errno = saved_errno;
}

/*
 * Set the pools up, once, on the first call that needs them (or from the
 * constructor below, whichever is first: malloc is often called before
 * any constructor runs).  The library is always in multi-pool mode.
 */
static void
obm_init(void)
{
	int first = 0, saved_errno = errno, cancel;
	long pg;

	/* open(2), read(2) are cancellation points; not with a lock held */
	cancel = obm_disable_cancel();
	if (obm_tget(obm_initialising))
		wrterror(NULL, "malloc called while it was being set up");
	obm_mutex_lock(&obm_init_lock);
	if (!atomic_load_explicit(&obm_ready, memory_order_relaxed)) {
		obm_tset(obm_initialising, 1);
		pg = sysconf(_SC_PAGESIZE);
		if (pg <= 0 || (unsigned long)pg != MALLOC_PAGESIZE) {
			obm_errf("%s: obsdmalloc was built for %lu-byte pages, "
			    "but this system uses %ld-byte pages; rebuild it "
			    "with OBM_PAGE_SHIFT set to match\n",
			    obm_progname(), (unsigned long)MALLOC_PAGESIZE, pg);
			abort();
		}
		_malloc_init(1);
		atomic_store_explicit(&obm_ready, 1, memory_order_release);
		obm_tset(obm_initialising, 0);
		first = 1;
	}
	obm_mutex_unlock(&obm_init_lock);
	/*
	 * Outside the lock: pthread_atfork() itself may call malloc (it does
	 * in glibc and musl).  The handlers registered first run last before
	 * fork, so ours, registered early, runs after other libraries'.  If
	 * the threads library cannot be used yet, the next call that needs a
	 * pool registers them (obm_register_atfork_late()).
	 */
	if (first) {
#if OBM_MALLOC_ZONE
		/* the zone's lock hooks are the fork handlers: see there */
		obm_zone_register();
#else
		atomic_store_explicit(&obm_atfork_pending, 1,
		    memory_order_relaxed);
		obm_register_atfork_late();
#endif
	}
	obm_restore_cancel(cancel);
	errno = saved_errno;
}

/*
 * Register the fork handlers, once, as soon as the threads library can be
 * used.  Never with a lock held: pthread_atfork() may call malloc.
 */
static void
obm_register_atfork_late(void)
{
	int expect = 1;

	if (!obm_threads_ready() ||
	    !atomic_compare_exchange_strong(&obm_atfork_pending, &expect, 0))
		return;
	if (pthread_atfork(obm_atfork_prepare, NULL, obm_atfork_child) != 0)
		wrterror(NULL, "pthread_atfork failed: fork() would be unsafe");
}

/*
 * OBM FIX (#33): seal the library's own segments.  On OpenBSD, malloc is in
 * libc, whose segments ld.so makes immutable like every library's loaded
 * at startup.  Elsewhere nobody does, so code that could call mprotect()
 * could rewrite the allocator itself, or its relocated pointers, whatever
 * the options page's seal.  Only in the shared library (the Makefile
 * defines OBM_SHARED_LIB): linked into a program, these are the program's
 * segments, which it may have reason to change.  It is never unloaded
 * (dlopen() is unsupported), so nothing needs to unmap them.
 *
 * From the constructor, not from obm_init(): by then the loader is done
 * with them (it makes RELRO read-only after relocating), and the options
 * page, inside the data segment, is already read-only.
 */
#if defined(OBM_SHARED_LIB) && OBM_HAVE_DL_ITERATE_PHDR && \
    (defined(SYS_mseal) || defined(PROT_MAX))
/* seal [lo, hi) as prot, but for the options page: obm_init() did that */
static void
obm_seal_range(uintptr_t lo, uintptr_t hi, int prot)
{
	uintptr_t o = (uintptr_t)&malloc_readonly;
	uintptr_t oe = o + sizeof(malloc_readonly);

	if (lo < oe && hi > o) {
		if (lo < o)
			obm_seal((void *)lo, o - lo, prot);
		lo = oe;
	}
	if (lo < hi)
		obm_seal((void *)lo, hi - lo, prot);
}

static int
obm_seal_segments(struct dl_phdr_info *info, size_t size, void *arg)
{
	const __typeof__(info->dlpi_phdr[0]) *ph = info->dlpi_phdr;
	uintptr_t here = (uintptr_t)&malloc_readonly, base = info->dlpi_addr;
	uintptr_t lo, hi, ro = 0, roe = 0;
	int i, prot, mine = 0;

	(void)size;
	(void)arg;
	for (i = 0; i < info->dlpi_phnum; i++) {
		lo = base + ph[i].p_vaddr;
		hi = lo + ph[i].p_memsz;
		if (ph[i].p_type == PT_LOAD && here >= lo && here < hi)
			mine = 1;
		/* read-only, as loaders round it: whole pages only */
		if (ph[i].p_type == PT_GNU_RELRO) {
			ro = lo & ~(uintptr_t)MALLOC_PAGEMASK;
			roe = hi & ~(uintptr_t)MALLOC_PAGEMASK;
		}
	}
	if (!mine)
		return 0;			/* the next object */
	for (i = 0; i < info->dlpi_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0)
			continue;
		lo = base + ph[i].p_vaddr;
		hi = PAGEROUND(lo + ph[i].p_memsz);
		lo &= ~(uintptr_t)MALLOC_PAGEMASK;
		prot = ((ph[i].p_flags & PF_R) ? PROT_READ : 0) |
		    ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) |
		    ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
		if (ro < roe && lo < roe && hi > ro) {
			if (lo < ro)
				obm_seal_range(lo, ro, prot);
			obm_seal_range(ro > lo ? ro : lo,
			    roe < hi ? roe : hi, PROT_READ);
			lo = roe;
		}
		obm_seal_range(lo, hi, prot);
	}
	return 1;
}

static void
obm_seal_library(void)
{
	(void)dl_iterate_phdr(obm_seal_segments, NULL);
}
#else
#define obm_seal_library()	((void)0)
#endif

/*
 * OBM FIX (#53): a set-ID program ignores OBSDMALLOC_OPTIONS (it is its
 * caller's), but passed it on: what it starts after taking on its new IDs for
 * good is no set-ID program any more, and obeyed.  So its value is emptied,
 * in place, and wherever it is given twice (a shell keeps the last one).
 * Not unsetenv(), which other constructors, or a thread, may not expect.
 */
#if OBM_MALLOC_ZONE
#include <crt_externs.h>
#define OBM_ENVIRON	(*_NSGetEnviron())
#else
extern char **environ;
#define OBM_ENVIRON	environ
#endif

static void
obm_blank_environment(void)
{
	static const char name[] = "OBSDMALLOC_OPTIONS=";
	char **e = OBM_ENVIRON;

	if (e == NULL || obm_issetugid() != 1)
		return;
	for (; *e != NULL; e++)
		if (strncmp(*e, name, sizeof(name) - 1) == 0 &&
		    (*e)[sizeof(name) - 1] != '\0')	/* may be read-only */
			(*e)[sizeof(name) - 1] = '\0';
}

/*
 * Before the threads library is ready (obm_threads_ready()), leave the
 * setup to the first allocation.  OBM FIX (#18): in a static program on
 * DragonFly 6.4 a constructor that calls open() -- here, for the options
 * file -- crashes until libthread_xu has set itself up, whatever the
 * malloc.
 */
__attribute__((__constructor__))
static void
obm_constructor(void)
{
	obm_blank_environment();
	if (!obm_is_ready() && obm_threads_ready())
		obm_init();
	if (obm_is_ready())
		obm_seal_library();
}

/* ------------------------------------------------------------------ */
/* Standard functions that are not in OpenBSD's malloc.c              */
/* ------------------------------------------------------------------ */

/*
 * malloc_usable_size(): glibc, musl and the BSDs have it; OpenBSD does
 * not.  Validates p the way free() does, and also rejects a pointer that
 * is still in the delayed-free list.  With chunk canaries ('C') the bytes
 * after the request are canary, so only the requested size is usable.
 */
#if OBM_HAVE_USABLE_CONST	/* const, unless a header says otherwise */
#define OBM_USABLE_CONST	const
#else
#define OBM_USABLE_CONST
#endif

/*
 * What malloc_usable_size() reports for p in the large block of region
 * r (REALSIZE sz) into *usable; 0 if p is not where that block starts.
 * OBM FIX (#11): exactly what orealloc() keeps when it moves the block
 * (its datasz), never the page's slack.  SQLite sizes arrays by this and
 * lost their tail.
 */
static int
obm_large_usable(struct region_info *r, const void *p, size_t sz,
    size_t *usable)
{
	if (!MALLOC_MOVE_COND(sz)) {
		if (r->p != p)
			return 0;
		*usable = REQSIZE(r, sz);
	} else {
		if (p != MALLOC_MOVE(r->p, sz))
			return 0;
		*usable = sz - mopts.malloc_guard;
	}
	return 1;
}

OBM_EXPORT size_t
OBM_NAME(malloc_usable_size)(OBM_USABLE_CONST void *cp)
{
	struct dir_info *d, *pool;
	struct region_info *r;
	struct chunk_info *info;
	const char *saved_function = NULL;
	void *p = (void *)(uintptr_t)cp;
	uint32_t chunknum;
	size_t sz, ret;
	u_int i;
	int saved_errno = errno;

	if (p == NULL)
		return 0;
#if OBM_MALLOC_ZONE
	if (obm_zone_other(p) != NULL)
		return malloc_size(p);
#endif
	d = getpool();
	if (d == NULL)
		wrterror(d, "malloc_usable_size() called before allocation");
	obm_lock_pool(d);
	d->func = "malloc_usable_size";
	if (d->active++) {
		malloc_recurse(d);
		return 0;
	}
	r = findpool(p, d, &pool, &saved_function, 0, 0);
	REALSIZE(sz, r);
	if (sz <= MALLOC_MAXCHUNK) {
		info = (struct chunk_info *)r->size;
		if (B2SIZE(info->bucket) != sz)
			wrterror(pool, "internal struct corrupt");
		chunknum = find_chunknum(pool, info, p, 0);
		for (i = 0; i <= MALLOC_DELAYED_CHUNK_MASK; i++)
			if (pool->delayed_chunks[i] == p)
				wrterror(pool, "pointer already freed %p", p);
		if (sz == 0)
			ret = 0;
		else if (mopts.chunk_canaries)
			ret = info->bits[info->offset + chunknum];
		else
			ret = sz;
	} else {
		if (sz < mopts.malloc_guard)
			wrterror(pool, "guard size");
		if (!obm_large_usable(r, p, sz, &ret)) {
			if (MALLOC_MOVE_COND(sz))
				wrterror(pool, "bogus moved pointer %p", p);
			wrterror(pool, "bogus pointer %p", p);
		}
	}
	if (d != pool) {
		pool->func = saved_function;
		d = pool;
	}
	d->active--;
	obm_unlock_pool(d);
	errno = saved_errno;
	return ret;
}

/* OpenBSD's reallocarray.c: realloc() with an overflow check. */
OBM_EXPORT void *
OBM_NAME(reallocarray)(void *optr, size_t nmemb, size_t size)
{
	if ((nmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) &&
	    nmemb > 0 && SIZE_MAX / nmemb < size) {
		/* OBM FIX (#77): the options are read by the first call */
		if (getpool() == NULL)
			obm_init();
		if (mopts.malloc_xmalloc)
			wrterror(getpool(), "out of memory");
		errno = ENOMEM;
		return NULL;
	}
	return OBM_NAME(realloc)(optr, size * nmemb);
}

/*
 * memalign(), valloc(), pvalloc(): obsolete, but still called.  Like
 * glibc's, memalign() accepts any alignment and rounds it up to a power
 * of two of at least sizeof(void *).
 */
OBM_EXPORT void *
OBM_NAME(memalign)(size_t alignment, size_t size)
{
	size_t al = sizeof(void *);
	void *p;
	int error;

	while (al < alignment) {
		if (al > SIZE_MAX / 2) {
			errno = EINVAL;
			return NULL;
		}
		al <<= 1;
	}
	error = OBM_NAME(posix_memalign)(&p, al, size);
	if (error != 0) {
		errno = error;
		return NULL;
	}
	return p;
}

OBM_EXPORT void *
OBM_NAME(valloc)(size_t size)
{
	return OBM_NAME(memalign)(MALLOC_PAGESIZE, size);
}

OBM_EXPORT void *
OBM_NAME(pvalloc)(size_t size)
{
	if (size > SIZE_MAX - MALLOC_PAGEMASK) {
		if (getpool() == NULL)	/* OBM FIX (#77) */
			obm_init();
		if (mopts.malloc_xmalloc)
			wrterror(getpool(), "out of memory");
		errno = ENOMEM;
		return NULL;
	}
	size = size == 0 ? MALLOC_PAGESIZE : PAGEROUND(size);
	return OBM_NAME(memalign)(MALLOC_PAGESIZE, size);
}

/*
 * C23 free_sized() and free_aligned_sized(): free() that checks the size
 * the caller says the object has, as freezero() does (a size larger than
 * the block aborts; with canaries, larger than the request), and for
 * free_aligned_sized() also the alignment.
 */
static void
obm_free_checked(void *ptr, size_t sz, int check_align, size_t alignment,
    const char *fn)
{
	struct dir_info *d;
	int saved_errno = errno;

	if (ptr == NULL)
		return;
	d = getpool();
	if (d == NULL)
		wrterror(d, "%s() called before allocation", fn);
	obm_lock_pool(d);
	d->func = fn;
	if (d->active++) {
		malloc_recurse(d);
		return;
	}
	if (check_align && (alignment == 0 ||
	    (alignment & (alignment - 1)) != 0 ||
	    ((uintptr_t)ptr & (alignment - 1)) != 0))
		wrterror(d, "pointer %p not aligned to %zu (bad alignment?)",
		    ptr, alignment);
	ofree(&d, ptr, 0, 1, sz);
	d->active--;
	obm_unlock_pool(d);
	errno = saved_errno;
}

OBM_EXPORT void
OBM_NAME(free_sized)(void *ptr, size_t size)
{
	obm_free_checked(ptr, size, 0, 0, "free_sized");
}

OBM_EXPORT void
OBM_NAME(free_aligned_sized)(void *ptr, size_t alignment, size_t size)
{
	obm_free_checked(ptr, size, 1, alignment, "free_aligned_sized");
}

#if OBM_MALLOC_ZONE
/* ------------------------------------------------------------------ */
/* The default malloc zone (Darwin's libmalloc)                       */
/* ------------------------------------------------------------------ */

/*
 * libSystem's malloc() and friends hand every request to the default
 * zone, the first in libmalloc's list, so the library is a zone (see
 * obm_port.h), put first by obm_zone_register() once obm_init() is done.
 * Blocks allocated before that (by the loader and libSystem's set-up)
 * stay in the system's zone: free() and realloc() find a block's zone by
 * asking each zone's size() in turn, so obm_zone_size() must answer 0
 * for any pointer outside the pools, quickly and without aborting.
 */

/*
 * 0 if p is in none of the pools; otherwise what malloc_usable_size()
 * reports for it, but at least 1 (libmalloc reads 0 as "not this
 * zone's": a zero-size block must still come back here).  A pointer that
 * is in a pool but bogus (inside a block, already freed) is claimed too,
 * with 1, so that free() reaches ofree() and its diagnostics.
 */
static size_t
obm_zone_owned(const void *cp)
{
	void *p = (void *)(uintptr_t)cp;
	struct dir_info *pool;
	struct region_info *r;
	struct chunk_info *info;
	uintptr_t offset;
	uint32_t chunknum;
	size_t sz, ret = 0;
	u_int i, k, n;

	if (p == NULL || !obm_is_ready())
		return 0;
	/*
	 * libSystem's free() asks this for every block: start with the
	 * calling thread's pool, which most blocks a thread frees are from.
	 */
	n = mopts.malloc_mutexes;
	i = (u_int)obm_pool_index(getpool());
	for (k = 0; k < n && ret == 0; k++, i = (i + 1) % n) {
		pool = mopts.malloc_pool[i];
		obm_lock_pool(pool);
		r = find(pool, p);
		if (r != NULL) {
			REALSIZE(sz, r);
			ret = 1;
			if (sz > MALLOC_MAXCHUNK) {
				if (!obm_large_usable(r, p, sz, &ret))
					ret = 1;
			} else if (sz > 0) {
				info = (struct chunk_info *)r->size;
				offset = (uintptr_t)p & MALLOC_PAGEMASK;
				chunknum = offset / B2ALLOC(info->bucket);
				if (info->canary == (u_short)pool->canary1 &&
				    chunknum < info->total &&
				    offset == chunknum * B2ALLOC(info->bucket) &&
				    !CHUNK_FREE(info, chunknum))
					ret = mopts.chunk_canaries ?
					    info->bits[info->offset + chunknum] :
					    sz;
			}
			if (ret == 0)
				ret = 1;
		}
		obm_unlock_pool(pool);
	}
	return ret;
}

static size_t
obm_zone_size(malloc_zone_t *zone, const void *p)
{
	(void)zone;
	return obm_zone_owned(p);
}

static void *
obm_zone_malloc(malloc_zone_t *zone, size_t size)
{
	(void)zone;
	return OBM_NAME(malloc)(size);
}

static void *
obm_zone_calloc(malloc_zone_t *zone, size_t nmemb, size_t size)
{
	(void)zone;
	return OBM_NAME(calloc)(nmemb, size);
}

static void *
obm_zone_valloc(malloc_zone_t *zone, size_t size)
{
	(void)zone;
	return OBM_NAME(valloc)(size);
}

static void
obm_zone_free(malloc_zone_t *zone, void *p)
{
	(void)zone;
	obm_free_own(p);
}

/* libmalloc passes the size it got from size(): free() checks enough. */
static void
obm_zone_free_definite_size(malloc_zone_t *zone, void *p, size_t size)
{
	(void)zone;
	(void)size;
	obm_free_own(p);
}

static void *
obm_zone_realloc(malloc_zone_t *zone, void *p, size_t size)
{
	(void)zone;
	return obm_realloc_own(p, size);
}

static void *
obm_zone_memalign(malloc_zone_t *zone, size_t alignment, size_t size)
{
	void *p;

	(void)zone;
	return OBM_NAME(posix_memalign)(&p, alignment, size) == 0 ? p : NULL;
}

static unsigned
obm_zone_batch_malloc(malloc_zone_t *zone, size_t size, void **results,
    unsigned n)
{
	unsigned i;

	(void)zone;
	for (i = 0; i < n; i++)
		if ((results[i] = OBM_NAME(malloc)(size)) == NULL)
			break;
	return i;
}

static void
obm_zone_batch_free(malloc_zone_t *zone, void **p, unsigned n)
{
	unsigned i;

	(void)zone;
	for (i = 0; i < n; i++)
		obm_free_own(p[i]);
}

static boolean_t
obm_zone_claimed_address(malloc_zone_t *zone, void *p)
{
	(void)zone;
	return obm_zone_owned(p) != 0;
}

/* nothing is given back on request, and the zone is never destroyed */
static size_t
obm_zone_pressure_relief(malloc_zone_t *zone, size_t goal)
{
	(void)zone;
	(void)goal;
	return 0;
}

static void
obm_zone_destroy(malloc_zone_t *zone)
{
	(void)zone;
}

/*
 * Introspection (heap tools, statistics) is not offered: the block list
 * would hand out where every allocation is.
 *
 * Fork: libSystem's fork() runs its own child hooks first (libmalloc's,
 * then libc's, libdispatch's, ...), and they allocate; pthread_atfork()
 * handlers run last.  A child handler registered there came too late:
 * the child had already used a pool that was busy at the fork ("recursive
 * call", fork_threads).  libmalloc calls every zone's force_lock() just
 * before the fork system call, force_unlock() in the parent and
 * reinit_lock() in the child before anyone else: those are the library's
 * fork handlers here, in place of pthread_atfork().
 *
 * And here prepare takes every pool lock, as OpenBSD (and libmalloc, for
 * its own zones) do, instead of setting busy pools aside in the child:
 * the other threads keep running while xnu copies the address space, so
 * the child's copy of a pool descriptor and of its busy flag can come
 * from different moments (found: a pool idle by its flag, but with a
 * thread inside by the descriptor).  Holding the locks is safe here, as
 * it is not elsewhere (OBM FIX #4): libmalloc's step is the last before
 * the system call, after libc's and every handler that may allocate, and
 * a thread inside the allocator waits on no lock of libc's, so it always
 * finishes.  The child re-initialises every pool lock
 * (obm_atfork_child()); with all of them held no pool was busy.
 *
 * But PureDarwin's libSystem (unlike Apple's, which runs them first)
 * runs the program's pthread_atfork() prepare handlers after libmalloc's
 * step, and its parent handlers before libmalloc's parent step: a
 * handler that allocates then runs with every lock held by its own
 * thread (fork_handlers_allocate; libmalloc's own zones trap there).
 * The forking thread is marked as holding them (obm_fork_owner), and
 * allocates without locking: no other thread can be inside a pool.
 */
static kern_return_t
obm_zone_enumerator(task_t task, void *context, unsigned type_mask,
    vm_address_t zone_address, memory_reader_t reader,
    vm_range_recorder_t recorder)
{
	(void)task;
	(void)context;
	(void)type_mask;
	(void)zone_address;
	(void)reader;
	(void)recorder;
	return KERN_SUCCESS;
}

static size_t
obm_zone_good_size(malloc_zone_t *zone, size_t size)
{
	(void)zone;
	return size;
}

static boolean_t
obm_zone_check(malloc_zone_t *zone)
{
	(void)zone;
	return 1;
}

static void
obm_zone_print(malloc_zone_t *zone, boolean_t verbose)
{
	(void)zone;
	(void)verbose;
}

static void
obm_zone_log(malloc_zone_t *zone, void *address)
{
	(void)zone;
	(void)address;
}

static void
obm_zone_fork_prepare(malloc_zone_t *zone)
{
	int i;

	(void)zone;
	/* in a signal handler that interrupted malloc: its pool is mid-way */
	if (obm_tget(obm_held) != 0 || obm_tget(obm_initialising))
		wrterror(NULL, "fork() called while malloc was active (from "
		    "a signal handler?)");
	obm_mutex_lock(&obm_init_lock);
	for (i = 0; i < OBM_MAX_POOLS; i++)
		obm_mutex_lock(&obm_mutexes[i].s.m);
	obm_tset(obm_fork_owner, 1);
}

static void
obm_zone_fork_parent(malloc_zone_t *zone)
{
	int i;

	(void)zone;
	obm_tset(obm_fork_owner, 0);
	for (i = OBM_MAX_POOLS - 1; i >= 0; i--)
		obm_mutex_unlock(&obm_mutexes[i].s.m);
	obm_mutex_unlock(&obm_init_lock);
}

static void
obm_zone_fork_child(malloc_zone_t *zone)
{
	(void)zone;
	obm_tset(obm_fork_owner, 0);
	obm_atfork_child();
	obm_mutex_unlock(&obm_init_lock);
}

static void
obm_zone_statistics(malloc_zone_t *zone, malloc_statistics_t *stats)
{
	(void)zone;
	memset(stats, 0, sizeof(*stats));
}

static boolean_t
obm_zone_locked(malloc_zone_t *zone)
{
	(void)zone;
	return 0;
}

/* Read-only: function pointers are a target for whoever corrupts memory. */
static const struct malloc_introspection_t obm_zone_introspect = {
	.enumerator =		obm_zone_enumerator,
	.good_size =		obm_zone_good_size,
	.check =		obm_zone_check,
	.print =		obm_zone_print,
	.log =			obm_zone_log,
	.force_lock =		obm_zone_fork_prepare,
	.force_unlock =		obm_zone_fork_parent,
	.statistics =		obm_zone_statistics,
	.zone_locked =		obm_zone_locked,
	.reinit_lock =		obm_zone_fork_child,	/* version 9 and up */
};

static const malloc_zone_t obm_zone = {
	.size =			obm_zone_size,
	.malloc =		obm_zone_malloc,
	.calloc =		obm_zone_calloc,
	.valloc =		obm_zone_valloc,
	.free =			obm_zone_free,
	.realloc =		obm_zone_realloc,
	.destroy =		obm_zone_destroy,
	.zone_name =		"obsdmalloc",
	.batch_malloc =		obm_zone_batch_malloc,
	.batch_free =		obm_zone_batch_free,
	.introspect =		(struct malloc_introspection_t *)
				    (uintptr_t)&obm_zone_introspect,
	.version =		10,	/* up to claimed_address */
	.memalign =		obm_zone_memalign,
	.free_definite_size =	obm_zone_free_definite_size,
	.pressure_relief =	obm_zone_pressure_relief,
	.claimed_address =	obm_zone_claimed_address,
};

/*
 * A program linked with the library calls its free(), realloc() and
 * malloc_usable_size() directly, not through libmalloc, which would find
 * the block's zone: a block of another zone (made before the library's
 * set-up, or by a zone the program created) must go back to its own.
 * NULL for the library's blocks, and for pointers no zone claims, which
 * the library then diagnoses.  The zone's own entry points come from
 * libmalloc, which has already done this, so they skip it.
 */
static malloc_zone_t *
obm_zone_other(const void *p)
{
	vm_address_t *zones;
	malloc_zone_t *z;
	unsigned int i, n;

	if (p == NULL)
		return NULL;
	/*
	 * Not malloc_zone_from_ptr(): it asks the library's zone first, and
	 * obm_zone_size() locks every pool in turn: on every free(), it
	 * nearly doubled threads_stress's time.  The other zones' size()
	 * is cheap, and a pointer none of them claims is the library's to
	 * find (or diagnose).
	 */
	/*
	 * OBM FIX (#30): except in a fork handler.  This thread then holds
	 * every zone's locks, and the system zone's size() takes one for a
	 * page-aligned pointer: libSystem aborts on the second lock.  The
	 * library's own locks are not taken again (obm_fork_holds()).
	 */
	if (obm_fork_holds() && obm_zone_owned(p) != 0)
		return NULL;
	if (malloc_get_all_zones(mach_task_self(), NULL, &zones, &n) !=
	    KERN_SUCCESS)
		return NULL;
	for (i = 0; i < n; i++) {
		z = (malloc_zone_t *)zones[i];
		if (z != &obm_zone && z->size(z, p) != 0)
			return z;
	}
	return NULL;
}

/*
 * Register the zone and make it the default.  libmalloc has no call for
 * that, but unregistering a zone moves the last one into its place: so
 * the zone in front is unregistered and registered again (to the back)
 * until the library's is in front, as jemalloc does.
 */
static void
obm_zone_register(void)
{
	malloc_zone_t *z = (malloc_zone_t *)(uintptr_t)&obm_zone, *front;
	vm_address_t *zones;
	unsigned int n, i;

	malloc_zone_register(z);
	for (i = 0; i < 16; i++) {
		zones = NULL;
		n = 0;
		if (malloc_get_all_zones(mach_task_self(), NULL, &zones,
		    &n) != KERN_SUCCESS || n == 0)
			break;
		front = (malloc_zone_t *)zones[0];
		if (front == z)
			return;
		malloc_zone_unregister(front);
		malloc_zone_register(front);
	}
	wrterror(NULL, "cannot make obsdmalloc the default malloc zone");
}
#endif /* OBM_MALLOC_ZONE */
