/*
 * The system-wide options file (/etc/obsdmalloc.conf in a normal build).
 * This test runs with LD_PRELOAD set to a copy of the library built with
 * -DOBM_MALLOC_CONF=\"<path>\" and writes that file itself.  Options are
 * read when the library loads, so each case runs in a freshly exec'd
 * process.
 */
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../obsdmalloc.h"

#ifndef OBM_MALLOC_CONF
#error "build with -DOBM_MALLOC_CONF=\"path\""
#endif

static int failures;
static const char *self;
/*
 * What to put at the options file's path.  (Not marker strings compared
 * by address: a compiler may give an identical string literal the same
 * address, as clang did.)
 */
enum kind { NO_FILE, REGULAR, FIFO, WRITABLE };

/* Make the file (with contents conf), then see whether 'X' took effect. */
/* OBSDMALLOC_OPTIONS for the next case's child (NULL: unset) */
static const char *child_env;

static void
check_kind(const char *name, enum kind kind, const char *conf,
    int expect_abort)
{
	int status, aborted;
	pid_t pid;

	unlink(OBM_MALLOC_CONF);
	if (kind == FIFO) {
		if (mkfifo(OBM_MALLOC_CONF, 0600) != 0) {
			perror("mkfifo");
			failures++;
			return;
		}
	} else if (kind != NO_FILE) {
		FILE *f = fopen(OBM_MALLOC_CONF, "w");

		if (f == NULL) {
			perror(OBM_MALLOC_CONF);
			failures++;
			return;
		}
		fputs(conf, f);
		fclose(f);
		/* as an administrator's file would be, whatever the umask */
		chmod(OBM_MALLOC_CONF, kind == WRITABLE ? 0666 : 0644);
	}
	pid = fork();
	if (pid == 0) {
		alarm(5);		/* a hang at startup fails the test */
		if (child_env != NULL)
			setenv("OBSDMALLOC_OPTIONS", child_env, 1);
		execl(self, self, "child", (char *)NULL);
		_exit(127);
	}
	waitpid(pid, &status, 0);
	aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
	if (aborted == expect_abort && (aborted || (WIFEXITED(status) &&
	    WEXITSTATUS(status) == 0)))
		printf("%-24s ok\n", name);
	else {
		printf("%-24s FAIL\n", name);
		failures++;
	}
}

static void
check(const char *name, const char *conf, int expect_abort)
{
	check_kind(name, conf == NULL ? NO_FILE : REGULAR, conf, expect_abort);
}

int
main(int argc, char *argv[])
{
	struct rlimit rl = { 0, 0 };

	if (argc == 2 && strcmp(argv[1], "child") == 0) {
		setrlimit(RLIMIT_CORE, &rl);
		(void)malloc(SIZE_MAX / 2);
		return 0;		/* returned NULL: no 'X' */
	}
	self = argv[0];
	unsetenv("OBSDMALLOC_OPTIONS");
	check("conf_missing", NULL, 0);
	check("conf_x", "X\n", 1);
	check("conf_x_no_newline", "X", 1);
	check("conf_only_first_line", "J\nX\n", 0);
	/* the README's example form: several letters, no prefix */
	check("conf_several_options", "CGJX\n", 1);
	/* longer than the internal buffer: truncated, never overflowed */
	check("conf_long_line", "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX"
	    "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\n", 1);
	check("conf_empty", "", 0);
	/* OTTO FIX (#4): a FIFO must not hang every program at startup */
	check_kind("conf_fifo_ignored", FIFO, NULL, 0);
	/*
	 * A file that others can write to must be ignored: any local user
	 * could otherwise weaken every program, setuid ones included.
	 * Found by review.
	 */
	check_kind("conf_writable_ignored", WRITABLE, "X\n", 0);
	/*
	 * The sources apply in order (file, then OBSDMALLOC_OPTIONS, then
	 * malloc_options), each letter overriding the earlier ones: a user
	 * may undo what the administrator's file turned on, and the other
	 * way round.
	 */
	child_env = "x";
	check("conf_then_env_undo", "X\n", 0);
	child_env = "X";
	check("conf_then_env_redo", "x\n", 1);
	child_env = NULL;
	unlink(OBM_MALLOC_CONF);
	return failures != 0;
}
