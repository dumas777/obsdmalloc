/*
 * Control for the libc-arc4random run of make test: does the C library's
 * own arc4random() work in the child of a fork() made while other
 * threads were calling it?  Run with the system's malloc, never with
 * obsdmalloc.
 *
 * GNU/Hurd's glibc 2.43 fails this: its getrandom() keeps a lock that a
 * fork child inherits held and never resets, so the child's first
 * arc4random() waits forever (48 of 50 children, 2026-12-05).
 * obsdmalloc's fork child handler draws random bytes, so fork_threads
 * hung in that run there, whatever obsdmalloc did.  Where this program
 * fails, make test skips the tests that fork while other threads run in
 * that run alone, and says so; where the C library is fixed, the run is
 * strict again by itself.
 *
 * FreeBSD's libc (seen on MidnightBSD 4.0.9, 2026-12-23) fails it another
 * way: its lock stays held in the child too, but is skipped until the child
 * creates a thread.  So each child calls arc4random() itself, then from a
 * new thread.
 *
 * Exits 0 when every child got its bytes, 1 when one hung.
 */
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SPINNERS = 2, FORKS = 20 };

static volatile sig_atomic_t stop;
static int running;		/* spinners that have called arc4random() */

static void *
spin(void *arg)
{
	/* large: a generator with a lock then holds it nearly all the time */
	static char buf[SPINNERS][1 << 18];
	char *b = buf[*(int *)arg];

	arc4random_buf(b, sizeof(buf[0]));
	__atomic_fetch_add(&running, 1, __ATOMIC_RELEASE);
	while (!stop)
		arc4random_buf(b, sizeof(buf[0]));
	return NULL;
}

static void *
once(void *arg)
{
	(void)arg;
	(void)arc4random();
	return NULL;
}

int
main(void)
{
	pthread_t t[SPINNERS], c;
	int i, st, hung = 0, id[SPINNERS];

	for (i = 0; i < SPINNERS; i++) {
		id[i] = i;
		if (pthread_create(&t[i], NULL, spin, &id[i]) != 0)
			return 2;
	}
	/* fork only while they are calling it */
	while (__atomic_load_n(&running, __ATOMIC_ACQUIRE) < SPINNERS)
		sched_yield();
	for (i = 0; i < FORKS && !hung; i++) {
		pid_t pid = fork();

		if (pid < 0)
			return 2;
		if (pid == 0) {
			alarm(2);	/* default action: killed */
			(void)arc4random();
			if (pthread_create(&c, NULL, once, NULL) != 0)
				_exit(1);
			pthread_join(c, NULL);
			_exit(0);
		}
		if (waitpid(pid, &st, 0) != pid)
			return 2;
		hung = !WIFEXITED(st) || WEXITSTATUS(st) != 0;
	}
	stop = 1;
	for (i = 0; i < SPINNERS; i++)
		pthread_join(t[i], NULL);
	if (hung)
		printf("%-24s ok (known system bug: the C library's own "
		    "arc4random hangs after fork, so this run skips the "
		    "tests that need it)\n", "arc4_fork_control");
	return hung;
}
