/*
 * A program that defines malloc_options gets those options.  Here "X"
 * (xmalloc): an allocation that fails must abort instead of returning
 * NULL.  Exits 0 only if that happens.  Run with LD_PRELOAD: the
 * program's definition overrides the library's weak default.
 *
 * A program only exports its symbols to the dynamic linker if a shared
 * library it is linked with refers to them, so a program that is not
 * linked with -lobsdmalloc must be linked with -rdynamic for this to
 * work, as this test is.
 */
#include <sys/resource.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../obsdmalloc.h"

const char *const malloc_options = "X";

int
main(void)
{
	struct rlimit rl = { 0, 0 };
	int status;
	pid_t pid;

	setrlimit(RLIMIT_CORE, &rl);
	pid = fork();
	if (pid == 0) {
		(void)malloc(SIZE_MAX / 2);
		_exit(0);		/* returned NULL: option ignored */
	}
	waitpid(pid, &status, 0);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) {
		printf("%-24s ok\n", "opts_global");
		return 0;
	}
	printf("%-24s FAIL\n", "opts_global");
	return 1;
}
