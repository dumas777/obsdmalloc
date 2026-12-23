/*
 * posix_spawn() from a program with many shared libraries loaded, as big
 * desktop programs are (VirtualBox: about 180).
 *   spawn_test <runs> <libraries> <library name prefix>
 * Each run is a fresh process, because libc's calls are bound to their
 * addresses only once per process: it loads <prefix>0.so, <prefix>1.so ...
 * and spawns this program again, which exits with 7 (not /bin/sh: that can
 * be a 32-bit program, as on illumos, into which the dynamic linker refuses
 * to load a 64-bit library and kills it).  This program watches it and
 * kills it after a time limit: where the spawned child dies holding the
 * dynamic linker's lock, its parent waits forever, possibly with signals
 * blocked (so no alarm()).  Stops at the first failed run; exit status 1
 * then, 0 if all passed, 2 if the test could not run.
 *
 * Built in three ways:
 *   (plain)          the test, run with the library preloaded
 *   -DSPAWN_CONTROL  the control, run with the system's malloc: a block of
 *                    4096 bytes asked for inside posix_spawn() gets an
 *                    inaccessible page below it.  FreeBSD's libc (PR
 *                    295991) runs the child on such a block and overflows
 *                    it: if the control fails, the system is at fault.
 *   -DSPAWN_LIB      the trivial shared library to load many copies of
 */
#ifdef SPAWN_LIB

int	spawn_lib(void);

int
spawn_lib(void)
{
	return (7);
}

#else

#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <dlfcn.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define	LIMIT_SECS	20

extern char **environ;

static volatile int armed;

#ifdef SPAWN_CONTROL
#define	CHILD_STACK	4096

static unsigned char *guarded;		/* the block handed out */

static void *
next_function(const char *name)
{
	void *f = dlsym(RTLD_NEXT, name);

	if (f == NULL)
		_exit(2);
	return (f);
}

void *
malloc(size_t n)
{
	static void *(*next)(size_t);
	static int looking;
	static union { char c[16384]; long double align; } early;
	static size_t used;
	unsigned char *p;
	size_t page;

	if (armed && n == CHILD_STACK && guarded == NULL) {
		page = (size_t)sysconf(_SC_PAGESIZE);
		p = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED || mprotect(p, page, PROT_NONE) != 0)
			_exit(2);
		guarded = p + page;
		return (guarded);
	}
	if (next == NULL) {
		if (looking) {		/* dlsym() itself allocates */
			n = (n + 15) & ~(size_t)15;
			if (n > sizeof(early.c) - used)
				return (NULL);
			used += n;
			return (early.c + used - n);
		}
		looking = 1;
		*(void **)&next = next_function("malloc");
		looking = 0;
	}
	return (next(n));
}

void
free(void *p)
{
	static void (*next)(void *);

	if (p == NULL || p == guarded)
		return;
	if (next == NULL)
		*(void **)&next = next_function("free");
	next(p);
}
#endif /* SPAWN_CONTROL */

static int
spawn_once(char *self, int nlibs, const char *prefix)
{
	char *av[] = { self, "exit7", NULL };
	char path[1024];
	pid_t pid;
	int e, i, st;

	for (i = 0; i < nlibs; i++) {
		snprintf(path, sizeof(path), "%s%d.so", prefix, i);
		if (dlopen(path, RTLD_LAZY | RTLD_GLOBAL) == NULL) {
			fprintf(stderr, "spawn_test: %s\n", dlerror());
			return (2);
		}
	}
	armed = 1;
	e = posix_spawn(&pid, self, NULL, NULL, av, environ);
	armed = 0;
	if (e != 0) {
		fprintf(stderr, "posix_spawn: %s\n", strerror(e));
		return (1);
	}
	if (waitpid(pid, &st, 0) != pid) {
		perror("waitpid");
		return (1);
	}
	if (WIFSIGNALED(st)) {
		fprintf(stderr, "the spawned child died of signal %d\n",
		    WTERMSIG(st));
		_exit(1);	/* exit() would wait for the linker's lock */
	}
	if (WEXITSTATUS(st) != 7) {
		fprintf(stderr, "the spawned child's exit status was %d, "
		    "not 7\n", WEXITSTATUS(st));
		return (1);
	}
	return (0);
}

/* One run in a fresh process: 0, 1 or 2, as the exit status. */
static int
run(char **argv)
{
	struct timespec ms = { 0, 1000000 };
	char *av[] = { argv[0], "once", argv[2], argv[3], NULL };
	time_t end = time(NULL) + LIMIT_SECS;
	pid_t pid, r;
	int st;

	pid = fork();
	if (pid == -1) {
		perror("fork");
		return (2);
	}
	if (pid == 0) {
		execv(argv[0], av);
		perror(argv[0]);
		_exit(2);
	}
	while ((r = waitpid(pid, &st, WNOHANG)) == 0) {
		if (time(NULL) > end) {
			kill(pid, SIGKILL);
			waitpid(pid, &st, 0);
			fprintf(stderr, "hung in posix_spawn (%d s)\n",
			    LIMIT_SECS);
			return (1);
		}
		nanosleep(&ms, NULL);
	}
	if (r == -1) {
		perror("waitpid");
		return (2);
	}
	if (WIFSIGNALED(st)) {
		fprintf(stderr, "the program died of signal %d\n",
		    WTERMSIG(st));
		return (1);
	}
	return (WEXITSTATUS(st));
}

int
main(int argc, char **argv)
{
	int i, n, rc;

	if (argc == 2 && strcmp(argv[1], "exit7") == 0)
		return (7);	/* the spawned child */
	if (argc != 4) {
		fprintf(stderr, "usage: spawn_test runs libraries prefix\n");
		return (2);
	}
	if (strcmp(argv[1], "once") == 0)
		return (spawn_once(argv[0], atoi(argv[2]), argv[3]));
	n = atoi(argv[1]);
	for (i = 1; i <= n; i++) {
		if ((rc = run(argv)) != 0) {
			fprintf(stderr, "run %d of %d failed\n", i, n);
			return (rc);
		}
	}
	return (n > 0 ? 0 : 2);
}
#endif /* SPAWN_LIB */
