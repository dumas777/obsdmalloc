/*
 * The system-wide options file (/etc/obsdmalloc.conf in a normal build).
 * This test runs with LD_PRELOAD set to a copy of the library built with
 * -DOBM_MALLOC_CONF=\"<path>\" and writes that file itself.  Options are
 * read when the library loads, so each case runs in a freshly exec'd
 * process.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../obsdmalloc.h"
#include "no_core.h"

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
enum kind { NO_FILE, REGULAR, FIFO, WRITABLE, UNREADABLE, LOOP, TOO_LONG,
    READ_FAILS };

/*
 * What the library says when the file is there but cannot be read or is
 * not to be trusted, and when its line is too long: only then (a missing
 * file is the normal case, and says nothing).
 */
#define WARNING	"its options are not in effect"
#define CUT	"only its first 64 options are in effect"

/*
 * A child still running after this long is stuck at startup.  The parent
 * kills it: on GNU/Hurd the child's own alarm() does nothing that early.
 */
#define STUCK_SECS	5

/* Make the file (with contents conf), then see whether 'X' took effect. */
/* OBSDMALLOC_OPTIONS for the next case's child (NULL: unset) */
static const char *child_env;
/* the child acts as in a set-ID program, and tests for the option C; "-1":
 * as where the system cannot tell */
static const char *child_setid;

static void
check_kind(const char *name, enum kind kind, const char *conf,
    int expect_abort)
{
	int status, aborted, warned, stuck = 0, fds[2];
	time_t start;
	char err[4096];
	size_t len = 0;
	ssize_t n;
	pid_t pid;

	unlink(OBM_MALLOC_CONF);
	if (kind == LOOP) {
		/* a link to itself: open() fails with ELOOP, even for root */
		const char *base = strrchr(OBM_MALLOC_CONF, '/');

		base = base != NULL ? base + 1 : OBM_MALLOC_CONF;
		if (symlink(base, OBM_MALLOC_CONF) != 0) {
			perror("symlink");
			failures++;
			return;
		}
	} else if (kind == READ_FAILS) {
		/*
		 * A regular file of this user's that opens, but whose first
		 * page cannot be read: Linux has one, the program's memory.
		 */
		static const char mem[] = "/proc/self/mem";
		struct stat st;
		char c;
		int fd = open(mem, O_RDONLY);
		int fits = fd >= 0 && fstat(fd, &st) == 0 &&
		    S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
		    (st.st_mode & 022) == 0 && read(fd, &c, 1) < 0;

		if (fd >= 0)
			close(fd);
		if (!fits) {
			printf("%-24s skipped (no file here that opens but "
			    "cannot be read)\n", name);
			return;
		}
		if (symlink(mem, OBM_MALLOC_CONF) != 0) {
			perror("symlink");
			failures++;
			return;
		}
	} else if (kind == FIFO) {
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
		chmod(OBM_MALLOC_CONF, kind == WRITABLE ? 0666 :
		    kind == UNREADABLE ? 0 : 0644);
		if (kind == UNREADABLE && access(OBM_MALLOC_CONF, R_OK) == 0) {
			/* root (or a user namespace's) reads it all the same */
			printf("%-24s skipped (file readable at mode 0)\n", name);
			return;
		}
	}
	if (pipe(fds) != 0) {
		perror("pipe");
		failures++;
		return;
	}
	pid = fork();
	if (pid == 0) {
		close(fds[0]);
		dup2(fds[1], STDERR_FILENO);
		if (child_env != NULL)
			setenv("OBSDMALLOC_OPTIONS", child_env, 1);
		if (child_setid != NULL)
			setenv("OBM_TEST_SETID", child_setid, 1);
		execl(self, self, child_setid != NULL ? "canary" : "child",
		    (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	start = time(NULL);
	for (;;) {
		struct pollfd pf = { .fd = fds[0], .events = POLLIN };

		if (poll(&pf, 1, 500) > 0) {
			n = read(fds[0], err + len, sizeof(err) - 1 - len);
			if (n == 0 || (n < 0 && errno != EINTR))
				break;
			if (n > 0)
				len += (size_t)n;
		} else if (!stuck && time(NULL) - start > STUCK_SECS) {
			stuck = 1;
			kill(pid, SIGKILL);
		}
	}
	close(fds[0]);
	err[len] = '\0';
	waitpid(pid, &status, 0);
	aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
	/* warned exactly when options are left out */
	warned = strstr(err, kind == TOO_LONG ? CUT : WARNING) != NULL ||
	    (kind != TOO_LONG && strstr(err, CUT) != NULL);
	if (stuck) {
		printf("%-24s FAIL\n    stuck at startup: killed after %d s\n",
		    name, STUCK_SECS);
		failures++;
	} else if (warned != (kind != NO_FILE && kind != REGULAR)) {
		printf("%-24s FAIL\n    %s warning; stderr: %s\n", name,
		    warned ? "unexpected" : "no", err);
		failures++;
	} else if (aborted == expect_abort && (aborted ||
	    (WIFEXITED(status) && WEXITSTATUS(status) == 0)))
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
	if (argc == 2 && strcmp(argv[1], "child") == 0) {
		no_core();
		(void)malloc(SIZE_MAX / 2);
		return 0;		/* returned NULL: no 'X' */
	}
	if (argc == 2 && strcmp(argv[1], "canary") == 0) {
		volatile size_t sz = 20;	/* else gcc warns, rightly */
		volatile char *p = malloc(sz);

		no_core();
		p[sz] ^= 1;		/* noticed with C, and so with S */
		free((void *)p);
		return 0;
	}
	self = argv[0];
	unsetenv("OBSDMALLOC_OPTIONS");
	check("conf_missing", NULL, 0);
	check("conf_x", "X\n", 1);
	check("conf_x_no_newline", "X", 1);
	check("conf_only_first_line", "J\nX\n", 0);
	/* the README's example form: several letters, no prefix */
	check("conf_several_options", "CGJX\n", 1);
	/* more than OpenBSD's 15: those at the end were lost (OBM FIX #41) */
	check("conf_20_letters", ">>>>>>>>+++++++CFGJX\n", 1);
	check("conf_64_letters", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
	    "xxxxxxxxxxxxxxxxxxxxxxxX\n# a comment\n", 1);
	/* longer than that: truncated, with a warning, never overflowed */
	check_kind("conf_65_letters", TOO_LONG, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
	    "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxX\n", 0);
	check_kind("conf_long_line", TOO_LONG, "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX"
	    "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\n", 1);
	check("conf_empty", "", 0);
	/* OTTO FIX (#4): a FIFO must not hang every program at startup */
	check_kind("conf_fifo_ignored", FIFO, NULL, 0);
	/*
	 * A file that others can write to must be ignored: any local user
	 * could otherwise weaken every program, setuid ones included.
	 * Found by review.  Not silently (OBM FIX #41).
	 */
	check_kind("conf_writable_ignored", WRITABLE, "X\n", 0);
	/*
	 * A file that is there but cannot be read (a confined SELinux domain,
	 * a mode that leaves the user out) is left out with a warning: never
	 * silently, as if there were no file.  The owner's choice, 2026-12-05.
	 */
	check_kind("conf_unreadable_warns", UNREADABLE, "X\n", 0);
	check_kind("conf_loop_warns", LOOP, NULL, 0);
	check_kind("conf_read_fails_warns", READ_FAILS, NULL, 0);
	/*
	 * OBM FIX (#54): who starts a set-ID program can keep it from reading
	 * the file; it then uses S.  Not where the file is only missing, or
	 * readable, nor in another program.
	 */
	child_setid = "1";
	check_kind("conf_setid_uses_S", LOOP, NULL, 1);
	check_kind("conf_setid_read_fails", READ_FAILS, NULL, 1);
	check("conf_setid_missing", NULL, 0);
	check("conf_setid_readable", "j\n", 0);
	check("conf_setid_C", "C\n", 1);
	/* where the system cannot tell, any program may be one */
	child_setid = "-1";
	check_kind("conf_unknown_setid_uses_S", LOOP, NULL, 1);
	check("conf_unknown_setid_missing", NULL, 0);
	child_setid = NULL;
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
