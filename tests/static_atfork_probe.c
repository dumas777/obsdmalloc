/*
 * Can a statically linked program call pthread_atfork() from an early
 * constructor?  Not on DragonFly 6.4, whatever the malloc: its static
 * thread library is not set up yet, and the call crashes.  The Makefile
 * builds tests/obmtest_fullstatic with -DOBM_TEST_NO_EARLY_ATFORK where
 * this program, linked with -static, does not exit 0.
 */
#include <pthread.h>

static void
nothing(void)
{
}

__attribute__((constructor(101)))
static void
early(void)
{
	pthread_atfork(nothing, nothing, nothing);
}

int
main(void)
{
	return 0;
}
