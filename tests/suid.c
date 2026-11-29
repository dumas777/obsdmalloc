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
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int
main(void)
{
	if (malloc(SIZE_MAX / 2) == NULL) {
		printf("suid ok: OBSDMALLOC_OPTIONS was ignored\n");
		return 0;
	}
	printf("suid FAIL: allocation unexpectedly succeeded\n");
	return 1;
}
