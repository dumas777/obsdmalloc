/*
 * A program may have functions of its own named poll() and send(): ISO C does
 * not reserve these names, and the linker then binds the library's calls to
 * them, too.  After an error in the heap the library called the program's event
 * loop, with signals blocked, and the program did not end (found by review).
 * Linked with the library, not preloaded: so it shows on every system.
 */
#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__has_include)
#if __has_include(<sys/syscall.h>)
#include <sys/syscall.h>
#endif
#endif

#include "no_core.h"

static int seen[2];

/* not declared by any header above */
int		poll(void);
long		send(const char *);

int
poll(void)
{
	(void)!write(seen[1], "p", 1);
	for (;;)
		pause();
}

long
send(const char *what)
{
	(void)what;
	(void)!write(seen[1], "s", 1);
	return 1;
}

/* returns 1 if the program called one of its own, or did not end */
static int
error_with(int full)
{
	static char block[4096], out[1 << 20];
	int err[2], status, i;
	pid_t pid, ended = 0;
	size_t n = 0;
	ssize_t r;
	char called = 0;

	if (pipe(err) != 0 || pipe(seen) != 0 ||
	    fcntl(seen[0], F_SETFL, O_NONBLOCK) != 0 ||
	    fcntl(err[0], F_SETFL, O_NONBLOCK) != 0 ||
	    fcntl(err[1], F_SETFL, O_NONBLOCK) != 0)
		return 2;
	while (full && write(err[1], block, sizeof(block)) > 0)
		;
	while (full && write(err[1], block, 1) > 0)
		;
	if (fcntl(err[1], F_SETFL, 0) != 0 || (pid = fork()) < 0)
		return 2;
	if (pid == 0) {
		void *volatile p = malloc(200000);

		no_core();
		if (dup2(err[1], STDERR_FILENO) != STDERR_FILENO)
			_exit(2);
		free(p);
		free(p);
		_exit(3);
	}
	for (i = 0; i < 1000 && ended == 0 && called != 'p'; i++) {
		ended = waitpid(pid, &status, WNOHANG);
		if (ended == 0)
			(void)usleep(10000);
		(void)!read(seen[0], &called, 1);
	}
	if (ended == 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
	}
	while (n < sizeof(out) - 1 &&
	    (r = read(err[0], out + n, sizeof(out) - 1 - n)) > 0)
		n += (size_t)r;
	for (i = 0; (size_t)i + 9 <= n; i++)
		if (memcmp(out + i, "in free()", 9) == 0)
			break;
	printf("own_names: stderr %s: the program %s (%#x), %s", full ?
	    "full" : "free", ended == 0 ? "did not end" : "ended",
	    (unsigned)status, called == 0 ? "" : called == 'p' ?
	    "its own poll() was called, " : "its own send() was called, ");
	printf("the message %s\n", (size_t)i + 9 <= n ? "arrived" :
	    "did not arrive");
	(void)close(err[0]);
	(void)close(err[1]);
	(void)close(seen[0]);
	(void)close(seen[1]);
	return ended == 0 || called != 0 || !WIFSIGNALED(status) ||
	    WTERMSIG(status) != SIGABRT || (!full && (size_t)i + 9 > n);
}

int
main(void)
{
	int bad = error_with(0) | error_with(1);

#if !defined(SYS_poll) && !defined(SYS_ppoll) && !defined(SYS_pollsys)
	if (bad == 1) {
		puts("own_names: ok (this system has no number for poll(2): "
		    "the library can only call it by its name)");
		return 0;
	}
#endif
	puts(bad ? "own_names: FAIL" : "own_names: ok");
	return bad;
}
