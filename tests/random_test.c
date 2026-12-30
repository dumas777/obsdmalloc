/*
 * Tests for the random numbers the allocator uses: obm_arc4random() and
 * friends from obm_port.h.  They are the embedded generator (obm_random.c,
 * linked in directly: its functions are hidden in the shared library but
 * link statically), or with OBM_SYSTEM_ARC4RANDOM=1 the C library's own
 * arc4random, whose fork safety this then checks too.  "make test" runs
 * this as built; the embedded generator with -DOBM_RANDOM_FALLBACK, which
 * forces the fork detection used where the kernel cannot wipe the state in
 * fork children; and, where libc has arc4random, against libc's.
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../obm_port.h"
#include "no_core.h"
#include "raw_fork.h"

static int failures;
static const char *label = "";

static void
result(const char *name, int ok)
{
	printf("%s%-*s %s\n", label, 24 - (int)strlen(label), name,
	    ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

static int
all_zero(const unsigned char *p, size_t n)
{
	while (n--)
		if (*p++ != 0)
			return 0;
	return 1;
}

static void
t_buf_lengths(void)
{
	static unsigned char a[5000 + 16], b[5000 + 16];
	size_t n;
	int ok = 1;

	for (n = 0; n <= 5000; n += (n < 100 ? 1 : 97)) {
		memset(a, 0, sizeof(a));
		memset(b, 0, sizeof(b));
		obm_arc4random_buf(a, n);
		obm_arc4random_buf(b, n);
		if (n >= 16 && (all_zero(a, n) || memcmp(a, b, n) == 0))
			ok = 0;
		if (!all_zero(a + n, 16))	/* wrote past the end */
			ok = 0;
	}
	result("random_buf_lengths", ok);
}

static void
t_uniform(void)
{
	static const uint32_t bounds[] = { 2, 3, 7, 10, 1000, 65537,
	    0x80000001u, 0xffffffffu };
	unsigned hist[10] = { 0 };
	size_t i;
	int j, ok = obm_arc4random_uniform(0) == 0 &&
	    obm_arc4random_uniform(1) == 0;

	for (i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++)
		for (j = 0; j < 10000; j++)
			if (obm_arc4random_uniform(bounds[i]) >= bounds[i])
				ok = 0;
	for (j = 0; j < 100000; j++)
		hist[obm_arc4random_uniform(10)]++;
	for (j = 0; j < 10; j++)		/* expect 10000 each */
		if (hist[j] < 9000 || hist[j] > 11000)
			ok = 0;
	result("random_uniform", ok);
}

static void
t_bit_balance(void)
{
	static unsigned char buf[1 << 20];
	unsigned long ones = 0;
	size_t i;

	obm_arc4random_buf(buf, sizeof(buf));
	for (i = 0; i < sizeof(buf); i++)
		ones += (unsigned long)__builtin_popcount(buf[i]);
	/* 8M bits: the standard deviation is about 1450 */
	result("random_bit_balance", ones > 4194304 - 20000 &&
	    ones < 4194304 + 20000);
}

/* Past the 1-2 MiB reseed interval, several times over. */
static void
t_reseed(void)
{
	static unsigned char buf[1 << 16];
	int i, ok = 1;

	for (i = 0; i < 100; i++) {
		obm_arc4random_buf(buf, sizeof(buf));
		if (all_zero(buf, sizeof(buf)))
			ok = 0;
	}
	result("random_reseed", ok);
}

/*
 * A fork child must not repeat the parent's stream.  make_child creates
 * the child; the child writes its next 32 bytes to a pipe.
 */
static int
child_differs(pid_t (*make_child)(void))
{
	unsigned char mine[32], theirs[32];
	int fd[2], status;
	pid_t pid;

	obm_arc4random_buf(mine, 1);		/* state exists */
	if (pipe(fd) != 0)
		return 0;
	pid = make_child();
	if (pid < 0)
		return 0;
	if (pid == 0) {
		obm_arc4random_buf(theirs, sizeof(theirs));
		(void)!write(fd[1], theirs, sizeof(theirs));
		_exit(0);
	}
	obm_arc4random_buf(mine, sizeof(mine));
	close(fd[1]);
	if (read(fd[0], theirs, sizeof(theirs)) != sizeof(theirs))
		return 0;
	close(fd[0]);
	waitpid(pid, &status, 0);
	return memcmp(mine, theirs, sizeof(mine)) != 0;
}

static pid_t
libc_fork(void)
{
	return fork();
}

static void
t_fork(void)
{
	int i, ok = 1;

	for (i = 0; i < 20; i++)
		if (!child_differs(libc_fork))
			ok = 0;
	result("random_fork", ok);
#ifdef HAVE_RAW_FORK
	ok = 1;
	for (i = 0; i < 20; i++)
		if (!child_differs(raw_fork))
			ok = 0;
	result("random_raw_clone", ok);
#endif
}

static void *
hammer(void *arg)
{
	unsigned char buf[300];
	int i;

	(void)arg;
	for (i = 0; i < 20000; i++) {
		obm_arc4random_buf(buf, (size_t)i % sizeof(buf));
		(void)obm_arc4random();
	}
	return NULL;
}

static void
t_threads(void)
{
	pthread_t t[8];
	int i;

	for (i = 0; i < 8; i++)
		pthread_create(&t[i], NULL, hammer, NULL);
	for (i = 0; i < 8; i++)
		pthread_join(t[i], NULL);
	result("random_threads", 1);
}

#if !OBM_SYSTEM_ARC4RANDOM
/*
 * OBM FIX (#52): the count of buffered bytes says where to read and clear;
 * overwritten, it must stop the program, whichever call comes next.
 */
static void
t_count_modified(void)
{
	int which, status, ok = 1;
	pid_t pid;

	for (which = 0; which < 2; which++) {
		(void)obm_arc4random();
		pid = fork();
		if (pid == 0) {
			size_t *have, len, pg = (size_t)sysconf(_SC_PAGESIZE);
			char buf[8];

			no_core();
			(void)obm_arc4random();
			have = (size_t *)((char *)obm_random_area(&len) + pg);
			if (*have == 0 || *have > 4096)
				_exit(3);	/* not the count */
			*have = (size_t)1 << 20;
			if (close(2) != 0)
				_exit(3);
			if (which == 0)
				(void)obm_arc4random();
			else
				obm_arc4random_buf(buf, sizeof(buf));
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status) ||
		    WTERMSIG(status) != SIGABRT) {
			fprintf(stderr, "call %d: status 0x%x\n", which,
			    status);
			ok = 0;
		}
	}
	result("random_count_modified", ok);
}
#endif

int
main(void)
{
	if (getenv("OBM_TEST_LABEL") != NULL)
		label = getenv("OBM_TEST_LABEL");
	t_buf_lengths();
	t_uniform();
	t_bit_balance();
	t_reseed();
	t_fork();
	t_threads();
#if !OBM_SYSTEM_ARC4RANDOM
	t_count_modified();
#endif
	return failures != 0;
}
