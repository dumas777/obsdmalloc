/*
 * Does this sanitizer work on this machine at all?  A program without
 * obsdmalloc that does what the fuzzers need: it allocates, and starts and
 * joins a thread that uses thread-local storage (gcc's TSan on musl and on
 * NetBSD stops there).  tests/san_run.sh builds and runs it once a
 * sanitizer build or run has failed.  With -DOBM_LIBFUZZER: an empty
 * libFuzzer target.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static __thread volatile long tls;

static void *
thread(void *arg)
{
	char *p = malloc(100);

	tls++;
	if (p != NULL)
		p[0] = (char)tls;
	free(p);
	return arg;
}

static int
try_it(void)
{
	pthread_t t;

	if (pthread_create(&t, NULL, thread, NULL) != 0)
		return 1;
	return pthread_join(t, NULL) != 0;
}

#ifdef OBM_LIBFUZZER
int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t len)
{
	(void)data;
	(void)len;
	if (try_it() != 0)
		abort();
	return 0;
}
#else
int
main(void)
{
	return try_it();
}
#endif
