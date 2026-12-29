/*
 * For the build of the library in tests/fuzz_ops_nomem (make fuzz-nomem):
 * included ahead of each of its source files (cc -include tests/nomem.h),
 * it lets the fuzzer make mmap(), mprotect() and munmap() fail with
 * ENOMEM.  Kernels do that when memory runs out, and Linux also at its
 * limit on the number of mappings (vm.max_map_count), where mprotect()
 * or munmap() of a part of a mapping fails (OBM FIX #38).
 * obm_port.h includes every system header, so the names can be mapped
 * after it.
 */
#ifndef OBM_NOMEM_H
#define OBM_NOMEM_H

#include "../obm_port.h"

enum { NOMEM_MMAP = 1, NOMEM_MPROTECT = 2, NOMEM_MUNMAP = 4 };
int	nomem_fail(int);	/* tests/fuzz_ops.c: fail this call? */

static inline void *
nomem_mmap(void *p, size_t len, int prot, int flags, int fd, off_t off)
{
	return nomem_fail(NOMEM_MMAP) ? MAP_FAILED :
	    mmap(p, len, prot, flags, fd, off);
}

static inline int
nomem_mprotect(void *p, size_t len, int prot)
{
	return nomem_fail(NOMEM_MPROTECT) ? -1 : mprotect(p, len, prot);
}

static inline int
nomem_munmap(void *p, size_t len)
{
	return nomem_fail(NOMEM_MUNMAP) ? -1 : munmap(p, len);
}

#undef mmap
#undef mprotect
#undef munmap
#define mmap(p, len, prot, flags, fd, off) \
	nomem_mmap((p), (len), (prot), (flags), (fd), (off))
#define mprotect(p, len, prot)	nomem_mprotect((p), (len), (prot))
#define munmap(p, len)		nomem_munmap((p), (len))

#endif /* OBM_NOMEM_H */
