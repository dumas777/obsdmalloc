/*
 * Manual test: OBSDMALLOC_OPTIONS must be ignored in set-user-ID programs.
 * Needs root, so "make test" doesn't run it.  Link the library in (the
 * dynamic linker ignores LD_PRELOAD paths with a slash in setuid
 * programs):
 *
 *   make tests/suid
 *   sudo chown root tests/suid && sudo chmod 4755 tests/suid
 *   OBSDMALLOC_OPTIONS=X ./tests/suid        # as a normal user
 *
 * With 'X' honoured, the failed allocation below would abort with
 * "out of memory"; ignored, it returns NULL and this prints "ok".
 *
 * Run any other way, the result would prove nothing: without 'X' the
 * allocation fails quietly either way, and without set-user-ID 'X' is
 * rightly honoured.  Then this says the run is INVALID and exits 2,
 * before allocating.  "make test" checks that (tests/check_suid.sh).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
	const char *opts = getenv("OBSDMALLOC_OPTIONS");

	/* getenv, strchr and the uid calls don't allocate */
	if (opts == NULL || strchr(opts, 'X') == NULL) {
		printf("suid INVALID: run with OBSDMALLOC_OPTIONS=X\n");
		return 2;
	}
	if (geteuid() == getuid()) {
		printf("suid INVALID: not set-user-ID "
		    "(chown root, chmod 4755, run as another user)\n");
		return 2;
	}
	if (malloc(SIZE_MAX / 2) == NULL) {
		printf("suid ok: OBSDMALLOC_OPTIONS was ignored\n");
		return 0;
	}
	printf("suid FAIL: allocation unexpectedly succeeded\n");
	return 1;
}
