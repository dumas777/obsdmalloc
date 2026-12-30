/*
 * Control for the test fork_handler_forks: does fork() in a signal handler
 * that interrupted fork(), while the handlers of pthread_atfork() run, come
 * back at all?  Run with the system's malloc, never with obsdmalloc.
 *
 * NetBSD's fork() holds a lock of its own while it runs those handlers, so
 * the inner one waits for ever, whatever the malloc (11.1, 2026-12-29).  Where
 * this program hangs, the test is skipped, and says so; where the C library is
 * fixed, it is strict again by itself.
 *
 * With an argument the handler calls fork() itself, without a signal: Solaris
 * and illumos refuse that (EDEADLK), and it exits with 3.
 *
 * With "raw" it is about a child made past the C library's fork()
 * (raw_fork.h): can that child call fork()?  With "raw-again": can it make one
 * more such child in a signal handler?  On illumos both crash in the C library
 * (OpenIndiana, 2026-12-30).
 *
 * Exits 0 when the inner fork() came back; when it hangs, SIGALRM ends it.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "raw_fork.h"

static volatile sig_atomic_t raises, direct, refused, inner;

#ifdef HAVE_RAW_FORK
static volatile pid_t again_child = -1;

static void
forks_raw(int sig)
{
	(void)sig;
	again_child = raw_fork();
}

static int
raw_child(int again)
{
	struct sigaction sa;
	int status;
	pid_t pid;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = forks_raw;
	if (sigaction(SIGUSR2, &sa, NULL) != 0)
		return 2;
	pid = raw_fork();
	if (pid == 0) {
		alarm(5);
		if (again) {
			kill(getpid(), SIGUSR2);
			pid = again_child;
		} else
			pid = fork();
		if (pid == 0)
			_exit(0);
		_exit(pid < 0 || waitpid(pid, &status, 0) != pid ||
		    status != 0);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid)
		return 2;
	return status == 0 ? 0 : 4;
}
#endif

static void
handler(int sig)
{
	int saved = errno, status;
	pid_t pid;

	(void)sig;
	raises = 0;
	pid = fork();
	if (pid == 0)
		_exit(0);
	if (pid < 0)
		refused = 1;
	if (pid > 0 && waitpid(pid, &status, 0) == pid)
		inner++;
	errno = saved;
}

static void
prepare(void)
{
	if (raises && direct)
		handler(0);
	else if (raises)
		raise(SIGUSR1);
}

int
main(int argc, char **argv)
{
	struct sigaction sa;
	int status;
	pid_t pid;

#ifdef HAVE_RAW_FORK
	if (argc > 1 && strncmp(argv[1], "raw", 3) == 0)
		return raw_child(argv[1][3] != '\0');
#endif
	(void)argv;
	direct = argc > 1;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    pthread_atfork(prepare, NULL, NULL) != 0)
		return 2;
	alarm(10);
	raises = 1;
	pid = fork();
	if (pid == 0)
		_exit(0);
	if (pid < 0 || waitpid(pid, &status, 0) != pid)
		return 2;
	return inner == 1 ? 0 : refused ? 3 : 2;
}
