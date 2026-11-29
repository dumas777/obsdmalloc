# obsdmalloc security review

**Scope:** the whole library: `obsdmalloc.c` (OpenBSD malloc.c rev 1.303, adapted), `obm_random.c` (OpenBSD arc4random rev 1.58), `obm_port.h`, the build, and the exported API.
**Date:** 2026-11-29
**Tested on:** Linux x86_64 in a VM: glibc 2.41 (gcc 14, clang 19) and musl 1.2.6 (gcc 15, clang 22). FreeBSD, NetBSD, Cygwin and aarch64 have been reviewed for portability, but not run.

## Method

| What | How |
|------|-----|
| Unit tests | `tests/obmtest.c`: 110 tests, each in a fresh process with its own options. Each test expects one outcome: a clean exit, `SIGABRT` with a given message, or `SIGSEGV`. `make test` runs the suite with the library preloaded, then linked in statically, then in a fully static program (`-static`), then built with every uninitialised local filled with a garbage pattern, then built as if the kernel could neither refuse to replace a mapping nor wipe memory in fork children, then (where libc has one) with the C library's arc4random. Every fix below was written test-first: its test failed before the fix and passes after it. |
| Mutation checks | `make mutate` (`tests/mutate.py`): 29 protections broken on purpose, one at a time, plus 4 bugs planted for the fuzzer: message format, unknown-option warning, `free_sized` size check, `free_aligned_sized` alignment check, delayed double-free check, `reallocarray` overflow check, `memalign` and `pvalloc` rounding, conceal `MADV_DONTDUMP`, recursion detection, fork handlers, non-blocking options file, page-size check, program `malloc_options`, export list, canary-aware and freed-pointer-aware usable size, both fork-safety paths of the random generator, both of the per-pool generators' (no wipe and no reset; no pid check), the cache-line padding of the pool mutexes and of the pool descriptors, the pool-index check, the fork-handler lock bypass, the per-address canaries, and the in-place realloc unmap. The fuzzer found all four planted bugs (in `valloc`, `pvalloc`, `reallocarray` and `free_sized`). A test caught every one of them. |
| Fuzzing | `tests/fuzz_ops.c` runs sequences of allocator calls (the whole API, `reallocarray`, `memalign`, `valloc`, `pvalloc`, `free_sized` and `free_aligned_sized` included) against a shadow model that checks contents, alignment, overlap, zeroing and usable size. It runs with the real library preloaded, and with the library built with `obm_*` names under ASan+UBSan for 14 option sets with 1 and 4 threads, under TSan, and under libFuzzer. |
| Integration | Real programs preloaded (`sh`, `ls`, `sort`, `awk`, `grep`, `tar`, `find`, `perl`, threaded `python3`, `git`, `cc`). Also: C++ (aligned `new`, exceptions, threads, double `delete`), libc's own allocations (`strdup`, `getline`), fork while other threads allocate, fork handlers that allocate, thousands of short-lived threads, thread-specific-data destructors, signal re-entry, and both GNU and LLVM toolchains on glibc and musl. |
| Manual review | All new code; in the OpenBSD code, everything the port touches, the realloc and canary paths, and option parsing. |

## Findings

"Upstream" means the bug is in OpenBSD's code. "Port" means it is in porting code.

### Found in this library

| # | Where | Severity | Problem | Status |
|---|-------|----------|---------|--------|
| OBM 1 | port | Low | Growing a large block in place maps the pages after it, and the port must stop that mmap from replacing an existing mapping. Where the kernel has no such flag (NetBSD, Cygwin), the address is only a hint. When something was mapped there already, the kernel put the pages elsewhere and they were never unmapped. Every such `realloc` leaked address space, which is a denial of service under memory pressure. The same hole exists in ottomalloc. | Fixed, test `realloc_hint_no_leak` (runs under `libobm_hintonly.so`) |
| OBM 2 | upstream | **Medium** (hardening) | With canaries (`C`), every canary byte holds the same per-process random value. An overflow that writes that value passes the check everywhere: either one blind guess (1 in 256), or canary bytes copied from a neighbouring chunk or read back from memory. Canary bytes now depend on their own address and a secret key kept in the read-only options page, so each byte is independent. The bytes still avoid 0 and the junk values, as upstream does. | Fixed, tests `canary_copy_small`, `canary_copy_large`, `canary_uniform_overwrite` |
| OBM 3 | upstream | Low (hardening) | Each pool's lock index (`d->mutex`) lives in its writable descriptor, and it selects the pool's mutex (and here also its random generator) without a bounds check. If heap corruption changed it, the next call indexed those arrays out of bounds: a crash, or silently wrong memory with a negative index. It is now checked, and a bad index aborts. | Fixed, tests `static_pool_index_high`, `static_pool_index_negative` |

### Found while porting the same malloc.c as ottomalloc (all fixed here too)

| # | Where | Severity | Problem | Test |
|---|-------|----------|---------|------|
| OTTO 1 | upstream | Low | `posix_memalign` and `aligned_alloc` recorded a size rounded up for the alignment. `recallocarray` then rejected the true old size and aborted. With canaries, aligned chunks had no overflow canary. | `recallocarray_memalign*`, `memalign_canary_*` |
| OTTO 2 | upstream | **Medium** | A double free inside the delayed-free window was caught only 1 time in 16 with default options, and never if the chunk was handed out again in between. `realloc` of a just-freed chunk could hand it back as live. | `double_free_immediate`, `realloc_after_free*`, `libc_double_free` |
| OTTO 3 | port | Low | On Linux, `malloc_conceal` memory appeared in core dumps. It now gets `MADV_DONTDUMP`. | `conceal_nodump` |
| OTTO 4 | port | Low | A FIFO or device at the options file path would hang every program at startup. | `conf_fifo_ignored` |
| OTTO 5 | upstream | Low | After `realloc` shrank a large block in place, `recallocarray` rejected the new, correct size and aborted. | `recallocarray_after_shrink*` |
| OTTO 6 | upstream | **Medium** | `unmap()` with the big cache shrunk below 4 slots used an uninitialised index: an out-of-bounds read and write of `bigcache[]`. | `bigcache_*_slot(s)` (pattern build) |
| OTTO 7 | upstream | Info | An `mprotect` failure message printed the wrong pointer. | (message only) |
| OTTO 8 | port | Low | Re-entering malloc on the same thread (from a signal handler) deadlocked silently. It now aborts with "recursive call". | `signal_reentry` |
| OTTO 9 | upstream | Low (compat) | `aligned_alloc` refused sizes that are not a multiple of the alignment, which C17 and C23 allow. | `aligned_alloc*` |
| OTTO 10 | upstream | Info | `findpool()` read another pool's `func` field without its lock: a data race affecting only error messages. | TSan |

### Hazards that come with replacing the system malloc, handled by design

- **The error path never allocates.** Errors are reported while a pool lock is held. stdio (`dprintf`) may call malloc, and that would re-enter the allocator. Diagnostics are therefore formatted on the stack and written with `write(2)`. An error inside error reporting goes straight to `abort()`.
- **Thread-locals use the initial-exec TLS model.** The general model can call `__tls_get_addr`, which may allocate from inside malloc.
- **Fork.** The prepare handler takes every lock, so a child never inherits a lock held by a thread that does not exist in it. While the forking thread holds them all, its own locking becomes a no-op. Fork handlers registered before the library's, which run after its prepare handler, can therefore still allocate (test `fork_handlers_allocate`, under the static build).
- **Lazy, race-free start-up.** The pools are set up on the first call or in the library's constructor, whichever comes first, under a lock. They are published with release/acquire ordering. Allocating while the pools are being set up aborts instead of deadlocking.
- **The options are read-only** (`PROT_READ`) once set up, as on OpenBSD. So are the canary key and the mmap flags.
- **Random numbers** come from the C library's arc4random on FreeBSD, or with `OBM_SYSTEM_ARC4RANDOM=1`. Such an arc4random must never allocate and must be fork-safe on its own. `make test` checks glibc's for both, by running the whole suite and the fork tests (including a raw `clone`) against it. Everywhere else, the embedded generator is used, so musl works; it never allocates either. That process-wide generator only seeds the **per-pool generators**: each pool runs its own ChaCha20 (arc4random's construction, key replaced after every 1 KiB block, reseeded after 1 to 2 MiB) under its own lock. Upstream drew every 32 bytes from the one locked arc4random, so threads in different pools queued on it. The per-pool states sit in one guarded, non-dumped mapping that is wiped in fork children, cleared by the fork handler, and (where the kernel can't wipe) checked against the owner's pid. A fork child therefore never repeats its parent's random choices (tests `fork_random_diverges`, `raw_clone_random_diverges`). The mapping's address is in the read-only options page. The embedded generator's own state is mapped so that fork children get it zeroed and reseed: `MADV_WIPEONFORK` on Linux, `minherit` with `INHERIT_ZERO` or `MAP_INHERIT_ZERO` on the BSDs. Elsewhere, a getpid check plus the fork handler does the job. The state is kept out of core dumps. A fork child forgets a half set-up state. If no entropy is available, the process is killed.

## Residual risks and limitations

- **Not yet run on FreeBSD, NetBSD, Cygwin or aarch64**, or on 16K or 64K-page kernels. Their code paths (`MAP_EXCL`, `MAP_NOCORE`, `minherit`, `getprogname`, `issetugid`) are reviewed but untested. All testing so far ran in a Linux VM.
- **The page size is fixed at build time.** A library built for 4 KiB pages refuses to run on a 16 KiB-page kernel (it aborts every program). Build it on, or for, the machine it will run on.
- **The set-user-ID path is untested.** It needs root (`tests/suid.c`, manual). `OBSDMALLOC_OPTIONS` is ignored when `AT_SECURE` or `issetugid()` says so.
- **The defaults are OpenBSD's:** junk filling, the delayed-free list and randomisation are on; canaries (`C`), guard pages (`G`) and thorough free checks (`F`) are off. Use `S`, or set the options file, for more checking at some cost in speed.
- **Detection is probabilistic in places.** A double free after the chunk was handed out again looks like the new owner's legitimate free, so it can't be detected. A one-byte overflow into a canary still matches by chance 1 time in 256.
- **Concealed memory may appear in core dumps on NetBSD and Cygwin**, where `MAP_CONCEAL` has no equivalent.
- **Calling malloc from a signal handler that interrupted malloc aborts** ("recursive call"). That is safer than glibc's silent corruption, but programs that do it will now crash.
- **Loading the library with `dlopen()` is not supported.** A malloc replacement must be present from the start, and the initial-exec TLS needs it there.
- **The random generator's fallback fork detection** (systems without wipe-on-fork) misses a child that never ran the fork handlers and whose pid equals the pid the state was created under. That needs a raw `clone`, plus pid reuse.
- **A C library's arc4random is trusted once chosen.** FreeBSD's is the default but hasn't been run yet. NetBSD's and Cygwin's have not been checked for allocating or for fork safety, so the embedded generator stays the default there until they have.
- **The fuzzer covers the API, not the option parser or start-up.** Those are covered by unit tests.
