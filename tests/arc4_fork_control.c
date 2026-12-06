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
static volatile unsigned int sink;
static int running;		/* spinners that have called arc4random() */

static void *
spin(void *arg)
{
	(void)arg;
	sink += arc4random();
	__atomic_fetch_add(&running, 1, __ATOMIC_RELEASE);
	while (!stop)
		sink += arc4random();
	return NULL;
}

int
main(void)
{
	pthread_t t[SPINNERS];
	int i, st, hung = 0;

	for (i = 0; i < SPINNERS; i++)
		if (pthread_create(&t[i], NULL, spin, NULL) != 0)
			return 2;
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
		printf("arc4_fork_control: the C library's arc4random() hung "
		    "in a fork child (fork %d)\n", i);
	return hung;
}
