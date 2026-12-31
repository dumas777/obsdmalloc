/*
 * For the build of make msan, included ahead of each source file (cc
 * -include tests/msan.h).  Where MemorySanitizer does not know
 * getentropy() (musl, NetBSD), it has to be told that the call filled the
 * buffer: else it reports the random seed as uninitialised.
 * obm_port.h includes every system header, so the name can be mapped after
 * it.
 */
#ifndef OBM_MSAN_H
#define OBM_MSAN_H

#include "../obm_port.h"
#include <sanitizer/msan_interface.h>

static inline int
msan_getentropy(void *buf, size_t n)
{
	int r = getentropy(buf, n);

	if (r == 0)
		__msan_unpoison(buf, n);
	return r;
}
#define getentropy(buf, n)	msan_getentropy((buf), (n))

#endif
