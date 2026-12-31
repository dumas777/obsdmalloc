/*
 * In a set-ID program OBSDMALLOC_OPTIONS, which is its caller's, must be
 * ignored, and emptied, so that what the program starts does not get it either
 * (OBM FIX #53).
 *
 * "make test" runs a set-group-ID copy of this (tests/check_suid.sh): that
 * takes no root, only a second group.  A set-user-ID one takes root, once, on a
 * file system that is not mounted nosuid:
 *
 *   make tests/suid
 *   sudo chown root tests/suid && sudo chmod 4755 tests/suid
 *   OBSDMALLOC_OPTIONS=X ./tests/suid        # as a normal user
 *
 * The library is linked in, because the dynamic linker ignores LD_PRELOAD paths
 * with a slash in set-ID programs.
 *
 * With 'X' honoured, the failed allocations below would abort with
 * "out of memory"; ignored, they return NULL and this prints "ok".
 *
 * Run any other way, the result would prove nothing: without 'X' the
 * allocation fails quietly either way, and in a program that is not set-ID 'X'
 * is rightly honoured.  Then this says the run is INVALID and exits 2, before
 * allocating.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../obm_config.h"
#if OBM_HAVE_ISSETUGID
int	issetugid(void);
#elif OBM_HAVE_GETAUXVAL
#include <sys/auxv.h>
#endif

static volatile size_t huge = SIZE_MAX / 2;
static int had_x;
static void *early;

/* 1 or 0; -1: no way to tell here, so the library always ignores options */
static int
system_says_set_id(void)
{
#if OBM_HAVE_ISSETUGID
	return issetugid() != 0;
#elif OBM_HAVE_GETAUXVAL
	return getauxval(AT_SECURE) != 0;
#else
	return -1;
#endif
}

static int
ids_differ(void)
{
	return geteuid() != getuid() || getegid() != getgid();
}

/* GNU/Hurd: a group that the user is in anyway gives no new rights */
static int
group_does_not_count(void)
{
	return geteuid() == getuid() && system_says_set_id() == 0;
}

/*
 * Before the library's constructor, which empties the variable: until
 * 2026-12-31 main() looked, and so called every valid run INVALID.  An
 * allocation this early sets the library up while 'X' is still there: later,
 * nothing would show whether it is ignored, or only gone.
 */
__attribute__((constructor(101)))
static void
look_first(void)
{
	const char *opts = getenv("OBSDMALLOC_OPTIONS");

	had_x = opts != NULL && strchr(opts, 'X') != NULL;
	if (had_x && ids_differ() && !group_does_not_count())
		early = malloc(huge);
}

int
main(void)
{
	const char *opts;

	if (!had_x) {
		printf("suid INVALID: run with OBSDMALLOC_OPTIONS=X\n");
		return 2;
	}
	if (!ids_differ()) {
		printf("suid INVALID: not set-ID "
		    "(chown root, chmod 4755, run as another user)\n");
		return 2;
	}
	if (group_does_not_count()) {
		printf("suid skipped: a program that is set-group-ID to one of "
		    "the user's own groups is no set-ID program here\n");
		return 77;
	}
	if (early != NULL || malloc(huge) != NULL) {
		printf("suid FAIL: allocation unexpectedly succeeded\n");
		return 1;
	}
	opts = getenv("OBSDMALLOC_OPTIONS");
	if (system_says_set_id() == 1 && opts != NULL && *opts != '\0') {
		printf("suid FAIL: OBSDMALLOC_OPTIONS was ignored, but would be "
		    "passed on\n");
		return 1;
	}
	printf("suid ok: OBSDMALLOC_OPTIONS was ignored and not passed on\n");
	return 0;
}
