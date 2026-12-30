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
 * Exits 0 when the inner fork() came back; when it hangs, SIGALRM ends it.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t raises, direct, refused, inner;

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
