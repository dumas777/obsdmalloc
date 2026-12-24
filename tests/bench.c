/*
 * Allocator benchmark: the same fixed work, run once with the system's
 * malloc and once with obsdmalloc preloaded.  tests/bench.sh runs both,
 * alternately and several times, and compares the medians.
 *
 * Each thread does the same number of operations whatever the number of
 * threads, from a random sequence of its own that is the same for both
 * allocators.  On an idle machine with a CPU for each thread, n threads
 * would then take as long as one if they shared nothing.
 *
 * Workloads (sizes in bytes, as programs ask for them; with 4K pages
 * obsdmalloc serves up to 2 KiB from chunks and the rest as pages):
 *   small    random replacement in 4096 slots, 8 to 2047 bytes, mostly
 *            the smaller sizes
 *   medium   the same in 1024 slots, 2 KiB to 32 KiB
 *   large    the same in 32 slots, 64 KiB to 2 MiB
 *   realloc  16 strings per thread, each grown by 1 to 128 bytes at a
 *            time to 64 bytes .. 64 KiB, then freed and started again
 *   xthread  batches of 256 small blocks, each handed to the next thread
 *            in a ring, which checks and frees them
 * A block gets a tag at both ends (one, under 16 bytes), checked before it
 * is freed, and a byte written in each page between: the work cannot be
 * optimised away, a broken allocator is noticed, and pages are touched as
 * a program that uses its memory touches them.
 *
 * usage: bench [-w workload] [-t threads] [-n scale]
 * Prints one line:
 *   result <workload> <threads> <allocator> <wall s> <user s> <sys s>
 *          <max RSS KiB>
 * where the allocator is "obsdmalloc" if malloc_conceal() is found (none
 * of the C libraries this runs on has it), else "system".
 */
#include <sys/resource.h>
#include <sys/time.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum work { W_SMALL, W_MEDIUM, W_LARGE, W_REALLOC, W_XTHREAD };
static const char *const work_names[] = {
	"small", "medium", "large", "realloc", "xthread"
};
/* operations per thread at scale 1: 0.3 to 1.3 s each with musl's malloc
 * on one Cortex-A76 core (xthread: batches) */
static const double work_ops[] = {
	3000000, 2000000, 3000, 1500000, 3000
};

#define MAX_THREADS	256
#define BATCH		256
#define STRINGS		16

struct slot {
	unsigned char	*p;
	size_t		 n;
};

static enum work	work;
static long		ops;
static int		nthreads;
static size_t		pagesz;

static struct {
	pthread_mutex_t	m;
	pthread_cond_t	c;
	int		ready, go;
} gate = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 };

/* xthread: one mailbox per thread, filled by the thread before it */
struct mbox {
	pthread_mutex_t	m;
	pthread_cond_t	c;
	int		full;
	struct slot	items[BATCH];
};
static struct mbox	*mboxes;

static void
die(const char *msg)
{
	fprintf(stderr, "bench: %s\n", msg);
	exit(1);
}

static uint64_t
rnd(uint64_t *s)
{
	/* splitmix64 */
	uint64_t z = (*s += 0x9e3779b97f4a7c15ULL);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

/* a random size in [base << b, 2 * (base << b)) for b in [0, nb) */
static size_t
size_log(uint64_t *s, size_t base, unsigned nb)
{
	uint64_t r = rnd(s);
	size_t lo = base << (r % nb);

	return lo + (r >> 32) % lo;
}

/* 8 to 2047 bytes; each doubling of the size half as likely or less */
static size_t
size_small(uint64_t *s)
{
	uint64_t r = rnd(s);
	unsigned a = r % 8, b = (r >> 8) % 8;
	size_t lo = (size_t)8 << (a < b ? a : b);

	return lo + (r >> 32) % lo;
}

static uint64_t
tag_of(const void *p, size_t n)
{
	return ((uint64_t)(uintptr_t)p * 0x9e3779b97f4a7c15ULL) ^ n;
}

static void
fill(struct slot *sl, size_t n)
{
	unsigned char *p = malloc(n);
	uint64_t t;
	size_t off;

	if (p == NULL)
		die("malloc failed");
	t = tag_of(p, n);
	memcpy(p, &t, sizeof(t));
	if (n >= 2 * sizeof(t))
		memcpy(p + n - sizeof(t), &t, sizeof(t));
	for (off = pagesz; off + sizeof(t) < n; off += pagesz)
		p[off] = 1;
	sl->p = p;
	sl->n = n;
}

static void
drop(struct slot *sl)
{
	uint64_t t = tag_of(sl->p, sl->n);

	if (memcmp(sl->p, &t, sizeof(t)) != 0 || (sl->n >= 2 * sizeof(t) &&
	    memcmp(sl->p + sl->n - sizeof(t), &t, sizeof(t)) != 0)) {
		fprintf(stderr, "bench: block %p (%zu bytes) changed\n",
		    (void *)sl->p, sl->n);
		abort();
	}
	free(sl->p);
	sl->p = NULL;
}

static void
churn(uint64_t *s, size_t nslots, size_t (*size)(uint64_t *), size_t base,
    unsigned nb)
{
	struct slot *sl = calloc(nslots, sizeof(*sl));
	long i;
	size_t k;

	if (sl == NULL)
		die("calloc failed");
	for (i = 0; i < ops; i++) {
		k = rnd(s) % nslots;
		if (sl[k].p != NULL)
			drop(&sl[k]);
		fill(&sl[k], size != NULL ? size(s) : size_log(s, base, nb));
	}
	for (k = 0; k < nslots; k++)
		if (sl[k].p != NULL)
			drop(&sl[k]);
	free(sl);
}

struct str {
	unsigned char	*p;
	size_t		 len, target;
	uint64_t	 tag;
};

static void
str_start(uint64_t *s, struct str *st)
{
	st->len = 16;
	if ((st->p = malloc(st->len)) == NULL)
		die("malloc failed");
	st->tag = rnd(s);
	memcpy(st->p, &st->tag, sizeof(st->tag));
	memset(st->p + sizeof(st->tag), 0x55, st->len - sizeof(st->tag));
	st->target = size_log(s, 64, 10);
}

static void
str_end(struct str *st)
{
	if (memcmp(st->p, &st->tag, sizeof(st->tag)) != 0 ||
	    st->p[st->len - 1] != (unsigned char)st->len) {
		fprintf(stderr, "bench: string %p (%zu bytes) changed\n",
		    (void *)st->p, st->len);
		abort();
	}
	free(st->p);
}

static void
strings(uint64_t *s)
{
	struct str st[STRINGS];
	unsigned char *q;
	size_t add;
	long i;
	int k;

	for (k = 0; k < STRINGS; k++)
		str_start(s, &st[k]);
	for (i = 0; i < ops; i++) {
		uint64_t r = rnd(s);

		k = r % STRINGS;
		add = 1 + (r >> 8) % 128;
		if ((q = realloc(st[k].p, st[k].len + add)) == NULL)
			die("realloc failed");
		memset(q + st[k].len, (unsigned char)(st[k].len + add), add);
		st[k].p = q;
		st[k].len += add;
		if (st[k].len >= st[k].target) {
			str_end(&st[k]);
			str_start(s, &st[k]);
		}
	}
	for (k = 0; k < STRINGS; k++) {
		st[k].p[st[k].len - 1] = (unsigned char)st[k].len;
		str_end(&st[k]);
	}
}

static void
handoff(uint64_t *s, int me)
{
	struct mbox *to = &mboxes[(me + 1) % nthreads], *in = &mboxes[me];
	struct slot b[BATCH];
	long i;
	int k;

	for (i = 0; i < ops; i++) {
		for (k = 0; k < BATCH; k++)
			fill(&b[k], size_small(s));
		pthread_mutex_lock(&to->m);
		while (to->full)
			pthread_cond_wait(&to->c, &to->m);
		memcpy(to->items, b, sizeof(b));
		to->full = 1;
		pthread_cond_broadcast(&to->c);
		pthread_mutex_unlock(&to->m);

		pthread_mutex_lock(&in->m);
		while (!in->full)
			pthread_cond_wait(&in->c, &in->m);
		memcpy(b, in->items, sizeof(b));
		in->full = 0;
		pthread_cond_broadcast(&in->c);
		pthread_mutex_unlock(&in->m);
		for (k = 0; k < BATCH; k++)
			drop(&b[k]);
	}
}

static void *
worker(void *arg)
{
	int me = (int)(intptr_t)arg;
	uint64_t s = 0x6f62736d616c6c6fULL ^ ((uint64_t)(me + 1) << 32) ^
	    (uint64_t)work;

	pthread_mutex_lock(&gate.m);
	gate.ready++;
	pthread_cond_broadcast(&gate.c);
	while (!gate.go)
		pthread_cond_wait(&gate.c, &gate.m);
	pthread_mutex_unlock(&gate.m);

	switch (work) {
	case W_SMALL:
		churn(&s, 4096, size_small, 0, 0);
		break;
	case W_MEDIUM:
		churn(&s, 1024, NULL, 2048, 4);
		break;
	case W_LARGE:
		churn(&s, 32, NULL, 65536, 5);
		break;
	case W_REALLOC:
		strings(&s);
		break;
	case W_XTHREAD:
		handoff(&s, me);
		break;
	}
	return NULL;
}

static double
tv_s(struct timeval tv)
{
	return tv.tv_sec + tv.tv_usec / 1e6;
}

int
main(int argc, char **argv)
{
	pthread_t tid[MAX_THREADS];
	struct timespec t0, t1;
	struct rusage r0, r1;
	double scale = 1;
	const char *wname = "small";
	long ps;
	int c, i;

	nthreads = 1;
	while ((c = getopt(argc, argv, "n:t:w:")) != -1) {
		switch (c) {
		case 'n':
			scale = strtod(optarg, NULL);
			break;
		case 't':
			nthreads = atoi(optarg);
			break;
		case 'w':
			wname = optarg;
			break;
		default:
			fprintf(stderr, "usage: bench [-w small|medium|large|"
			    "realloc|xthread] [-t threads] [-n scale]\n");
			return 2;
		}
	}
	for (i = 0; i < (int)(sizeof(work_names) / sizeof(work_names[0]));
	    i++)
		if (strcmp(wname, work_names[i]) == 0)
			break;
	if (i == (int)(sizeof(work_names) / sizeof(work_names[0])))
		die("unknown workload");
	work = (enum work)i;
	if (nthreads < 1 || nthreads > MAX_THREADS)
		die("threads: 1 to 256");
	if (!(scale > 0))
		die("scale must be positive");
	ops = (long)(work_ops[work] * scale);
	if (ops < 1)
		ops = 1;
	if ((ps = sysconf(_SC_PAGESIZE)) <= 0)
		die("no page size");
	pagesz = (size_t)ps;

	if (work == W_XTHREAD) {
		if ((mboxes = calloc(nthreads, sizeof(*mboxes))) == NULL)
			die("calloc failed");
		for (i = 0; i < nthreads; i++) {
			pthread_mutex_init(&mboxes[i].m, NULL);
			pthread_cond_init(&mboxes[i].c, NULL);
		}
	}
	for (i = 0; i < nthreads; i++)
		if (pthread_create(&tid[i], NULL, worker,
		    (void *)(intptr_t)i) != 0)
			die("pthread_create failed");
	pthread_mutex_lock(&gate.m);
	while (gate.ready < nthreads)
		pthread_cond_wait(&gate.c, &gate.m);
	getrusage(RUSAGE_SELF, &r0);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	gate.go = 1;
	pthread_cond_broadcast(&gate.c);
	pthread_mutex_unlock(&gate.m);
	for (i = 0; i < nthreads; i++)
		pthread_join(tid[i], NULL);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	getrusage(RUSAGE_SELF, &r1);

	printf("result %s %d %s %.4f %.4f %.4f %ld\n", wname, nthreads,
	    dlsym(RTLD_DEFAULT, "malloc_conceal") != NULL ? "obsdmalloc" :
	    "system",
	    (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9,
	    tv_s(r1.ru_utime) - tv_s(r0.ru_utime),
	    tv_s(r1.ru_stime) - tv_s(r0.ru_stime), (long)r1.ru_maxrss);
	return 0;
}
