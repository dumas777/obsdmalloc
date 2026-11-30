# obsdmalloc security review

**Scope:** the whole library: `obsdmalloc.c` (OpenBSD malloc.c rev 1.303, adapted), `obm_random.c` (OpenBSD arc4random rev 1.58), `obm_port.h`, the build, and the exported API.
**Date:** 2026-11-29
**Tested on:** Linux x86_64 in a VM: glibc 2.41 (gcc 14, clang 19) and musl 1.2.6 (gcc 15, clang 22). FreeBSD, NetBSD, Cygwin and aarch64 have been reviewed for portability, but not run.

## Method

| What | How |
|------|-----|
| Unit tests | `tests/obmtest.c`: 136 tests, each in a fresh process with its own options. Each test expects one outcome: a clean exit, `SIGABRT` with a given message, or `SIGSEGV`. `make test` runs the suite in up to six builds: preloaded; linked in statically; in a fully static program (`-static`); with every uninitialised local filled with a garbage pattern; as if the kernel could neither refuse to replace a mapping nor wipe memory in fork children; and, where libc has one, with the C library's arc4random. Tests named `static_*` use test hooks that exist only in the static test builds. Every fix below has a test that fails without it. |
| Mutation checks | `make mutate` (`tests/mutate.py`): 41 protections broken on purpose, one at a time, plus 4 bugs planted for the fuzzer. A test catches every one. They cover each fix below and the main defences: error reporting, the double-free and freed-pointer checks, size and alignment checks, canaries, the fork handling and fork safety of both random generators, the pool-index checks, the cache-line padding, the options file and the exports. |
| Fuzzing | `tests/fuzz_ops.c` runs sequences of allocator calls against a shadow model that checks contents, alignment, overlap, zeroing and usable size. The sequences cover the whole API, including `reallocarray`, `memalign`, `valloc`, `pvalloc`, `free_sized` and `free_aligned_sized`. It runs with the real library preloaded, and with the library built with `obm_*` names under ASan+UBSan (14 option sets, 1 and 4 threads), under TSan, and under libFuzzer. |
| Integration | Real programs preloaded (`sh`, `ls`, `sort`, `awk`, `grep`, `tar`, `find`, `perl`, threaded `python3`, `git`, `cc`). Also: C++ (aligned `new`, exceptions, threads, double `delete`), libc's own allocations (`strdup`, `getline`), fork while other threads use stdio, NSS or the allocator, fork handlers that allocate, thousands of short-lived threads, thread-specific-data destructors, thread cancellation, signal re-entry, and both GNU and LLVM toolchains on glibc and musl. |
| Reviews | All new code, and in the OpenBSD code everything the port touches. A final review before publication had three independent reviewers: one for the porting layer and API, one for every change to OpenBSD's allocator logic (line by line against the pristine file), and one for the random generators, platform layer, build and documentation. Findings OBM 4 to OBM 9 and the hardening below come from that review. Each was reproduced before it was fixed. |

## Findings

"Upstream" means the bug is in OpenBSD's code (and so, most likely, in OpenBSD). "Port" means it is in porting code.

### Found in this library

| # | Where | Severity | Problem | Status |
|---|-------|----------|---------|--------|
| OBM 4 | port | **Medium** | **`fork()` could deadlock.** The fork handler took every pool lock. The C library then takes its own internal locks inside `fork()`, after the handlers have run, and it calls malloc while holding them: `getline()` holds its stream's lock, `fflush(NULL)` holds the stream list lock, NSS holds its database lock, and musl has several more. Three threads (one reading a stream, one flushing, one forking) hung every time on both glibc and musl. Now no pool lock is held across `fork()`. Each pool has a "busy" flag, set while its lock is held. The fork child resets every lock and replaces each pool that was busy at the moment of the fork with a fresh one. The old pool's memory is never reused: freeing it in the child leaks it, and `realloc` of it aborts. | Fixed, tests `fork_stdio`, `fork_nss`, `static_fork_busy_pool_free`, `static_fork_busy_pool_realloc` |
| OBM 5 | upstream | **Medium** | **Fork children repeated their parent's random choices.** Each pool keeps a batch of up to 31 unused random bytes, in its descriptor, which fork copies, so every child began by making its parent's next choices (chunk slots, delayed-free slots, cache picks). Sibling children handed out the same first address in 188 of 200 trials. The batch now lives with the per-pool generator state, which is wiped in fork children; it is now 0 in 200. | Fixed, tests `fork_first_choices`, `raw_clone_first_choices` |
| OBM 2 | upstream | **Medium** (hardening) | With canaries (`C`), every canary byte held the same per-process random value. An overflow that writes that value passes the check everywhere: either one blind guess (1 in 256), or canary bytes copied from a neighbouring chunk or read back from memory. Canary bytes now depend on their own address and a secret key kept in the read-only options page. The bytes still avoid 0 and the junk values, as upstream does. | Fixed, tests `canary_copy_small`, `canary_copy_large`, `canary_uniform_overwrite` |
| OBM 6 | upstream | Low | `recallocarray(p, n, n, size)` (old size equal to new size) returned `p` before any check. A freed or never-allocated pointer came back as live, and a freed large block could then be handed out a second time. | Fixed, tests `recallocarray_same_*` |
| OBM 7 | upstream | Low | Aligned blocks between half a page and a page, and smaller requests with a page alignment or more, are laid out as a whole page from its start. Only the page was recorded, so with canaries the slack after the request was never checked. Each region entry now records the requested size of such a block. The block gets a canary after the request, and `free`, `free_sized`, `freezero`, `realloc`, `recallocarray` and `malloc_usable_size` use the true size. | Fixed, tests `aligned_canary_*`, `aligned_sizes_nocanary` |
| OBM 8 | upstream | Low | `realloc()` of a pointer into the middle of a large block was accepted, although `free()` rejects it. The data slid, bytes past the block were read, and the interior pointer could come back as live. | Fixed, tests `realloc_large_interior_*` |
| OBM 3 | upstream | Low (hardening) | Each pool's lock index (`d->mutex`) lives in its writable descriptor. It selects the pool's mutex and random generator, and nothing checked it. A corrupted index indexed those arrays out of bounds, or (if valid but wrong) made two pools share a lock and a generator. It must now be in range and the pool's own (checked against the read-only pool table). | Fixed, tests `static_pool_index_*` |
| OBM 1 | port | Low | Growing a large block in place maps the pages after it, and that mmap must not replace an existing mapping. Where the kernel has no flag to refuse (NetBSD, Cygwin), the address is only a hint. When something was mapped there already, the kernel put the pages elsewhere, and they were never unmapped: address space leaked on every such `realloc`. The same hole exists in ottomalloc. | Fixed, test `realloc_hint_no_leak` (under `libobm_hintonly.so`) |
| OBM 10 | port | Low | **Fully static FreeBSD programs crashed at startup.** In a statically linked FreeBSD program, libthr sets itself up only after the static constructors. A constructor that calls `pthread_atfork()` makes FreeBSD call malloc, and the allocator's own pthread calls (`pthread_setcancelstate`, mutexes, `pthread_atfork`) then dereferenced libthr's not-yet-set current thread. Until `pthread_self()` is non-NULL there is only one thread, so the allocator now does without its locks and cancellation calls, as FreeBSD's own malloc does. It registers its fork handlers on the first call once libthr is ready. Found on FreeBSD 15.1; on Linux this is a no-op. | Fixed, the `-static` run of the suite on FreeBSD |
| OBM 9 | upstream | Info | With canaries, `realloc` copied the old chunk's canary bytes into the new block, and growing a block in place left them readable. Readable canary bytes help forge an overflow that keeps them. Only the requested bytes are copied now, and old canary bytes are overwritten with junk before they could become data. | Fixed, test `realloc_no_canary_leak` |

**Hardening from the final review** (port):

| Problem | Now | Test |
|---------|-----|------|
| No compiler hardening. | Built with `-fstack-protector-strong`, `-fstack-clash-protection` and `-D_FORTIFY_SOURCE=2` (`HARDEN_CFLAGS`, which can be overridden). | `check_stack_protector` |
| Test hooks, which read and change internals, were compiled into the installed library (hidden, but present in the static archive). | Only in the test builds (`-DOBM_TEST_HOOKS`). | `check_no_test_hooks` |
| The options file was trusted whoever owned it. A group- or world-writable `/etc/obsdmalloc.conf` would let any local user weaken every program, setuid ones included. | It must be owned by root (or by the program's effective user) and not be writable by group or others; otherwise it is ignored. | `conf_writable_ignored` |
| A thread with a cancellation request pending could be cancelled inside the error report (`write(2)`), with a pool lock held and the error ignored, or during setup. | Cancellation is disabled in both. | `cancel_during_error` |
| `free_aligned_sized(p, 0, n)` was accepted. | Aborts, as for any invalid alignment. | `free_aligned_sized_zero` |
| `fork()` from a signal handler that interrupted malloc gave a misleading "recursive call" message. A failed `pthread_atfork()` went unnoticed. | Both abort, saying what happened. | |
| `make install` used the installer's umask. | `install -m 644` (library 755). | |

### Found while porting the same malloc.c as ottomalloc (all fixed here too)

| # | Where | Severity | Problem | Test |
|---|-------|----------|---------|------|
| OTTO 1 | upstream | Low | `posix_memalign` and `aligned_alloc` recorded a size rounded up for the alignment. `recallocarray` then rejected the true old size and aborted. With canaries, aligned chunks had no overflow canary (page-sized aligned blocks: OBM 7). | `recallocarray_memalign*`, `memalign_canary_*` |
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

- **The error path never allocates.** Errors are reported while a pool lock is held. stdio (`dprintf`) may call malloc, and that would re-enter the allocator. Diagnostics are therefore formatted on the stack and written with `write(2)`, with thread cancellation disabled. An error inside error reporting goes straight to `abort()`.
- **Thread-locals use the initial-exec TLS model.** The general model can call `__tls_get_addr`, which may allocate from inside malloc.
- **Fork** (OBM 4). No allocator lock is held across `fork()`, because the C library's own fork locks would close a cycle. Busy pools are replaced in the child instead. A pool's busy flag is set after its lock is taken and before anything changes, and cleared, with release ordering, after the last change and before the unlock. A child sees memory page by page as it was when fork copied it, so it sees either "busy" or a pool that no thread was changing.
- **Lazy, race-free start-up.** The pools are set up on the first call or in the library's constructor, whichever comes first, under a lock. They are published with release/acquire ordering. Allocating while the pools are being set up aborts instead of deadlocking.
- **The options are read-only** (`PROT_READ`) once set up, as on OpenBSD. So are the canary key, the mmap flags, the pool table and the address of the per-pool random state. A fork child opens the page for writing only while it replaces busy pools.
- **Random numbers.** They come from the C library's arc4random on FreeBSD, or with `OBM_SYSTEM_ARC4RANDOM=1`. Such an arc4random must never allocate and must be fork-safe on its own: `make test` checks glibc's for both, running the whole suite and the fork tests (raw `clone` included) against it. Everywhere else the embedded generator is used, so musl works; it never allocates either.
  - That process-wide generator only seeds the **per-pool generators**. Each pool runs its own ChaCha20 under its own lock: arc4random's construction, with the key replaced after every 1 KiB block, reseeded after 1 to 2 MiB.
  - The per-pool states, including each pool's batch of bytes (OBM 5), sit in one mapping with guard pages. That mapping is wiped in fork children, cleared by the fork handler, and (where the kernel can't wipe) checked against the owner's pid. A fork child therefore makes its own random choices from the first one.
  - The embedded generator's own state is wiped in fork children the same way: `MADV_WIPEONFORK` on Linux, and `minherit` with `INHERIT_ZERO` or `MAP_INHERIT_ZERO` on the BSDs. Elsewhere a getpid check plus the fork handler does it.
  - Both are kept out of core dumps on Linux, FreeBSD and DragonFly.
  - A fork child forgets a half set-up state. If no entropy is available, the process is killed.

## Residual risks and limitations

- **Not yet run on FreeBSD, NetBSD, Cygwin or aarch64**, or on 16K or 64K-page kernels. Their code paths (`MAP_EXCL`, `MAP_NOCORE`, `minherit`, `getprogname`, `issetugid`, FreeBSD's arc4random) are reviewed but untested. All testing so far ran in a Linux VM.
- **The page size is fixed at build time.** A library built for 4 KiB pages refuses to run on a 16 KiB-page kernel (it aborts every program). Build it on, or for, the machine it will run on.
- **The set-user-ID path is tested only by hand.** It needs root (`tests/suid.c`, manual), so `make test` doesn't run it. `OBSDMALLOC_OPTIONS` is ignored when `AT_SECURE` or `issetugid()` says so. Run on 2026-11-29 at 338e389, on Linux (glibc, `AT_SECURE`) and FreeBSD 15.1 (`issetugid()`): setuid root, `OBSDMALLOC_OPTIONS=X` was ignored. Without setuid it was honoured, and a mutant whose detection always says "not setuid" aborted even when setuid root.
- **The defaults are OpenBSD's:** junk filling, the delayed-free list and randomisation are on; canaries (`C`), guard pages (`G`) and thorough free checks (`F`) are off. Use `S`, or set the options file, for more checking at some cost in speed.
- **Detection is probabilistic in places.** A double free after the chunk was handed out again looks like the new owner's legitimate free, so it can't be detected. A one-byte overflow into a canary still matches by chance 1 time in 256. The canary is a keyed mix (splitmix64 of address and key), not a cryptographic PRF: an attacker who can read many canary bytes might recover the key. Since OBM 9, no canary byte becomes readable data through the allocator.
- **In a fork child, memory from a pool that was busy at the fork** (another thread was inside malloc at that instant) is leaked by `free()`, and `realloc()`, `recallocarray()` and `malloc_usable_size()` of it abort with "busy at fork()". They would need that pool's possibly half-updated metadata. POSIX allows only async-signal-safe calls in such a child until it calls exec, so portable programs are not affected.
- **Startup window:** the fork handlers are registered just after the pools are set up. A fork by another thread in that instant is not covered.
- **Concealed memory and the generator state may appear in core dumps on NetBSD and Cygwin**, where there is no `MAP_NOCORE` or `MADV_DONTDUMP`.
- **Calling malloc from a signal handler that interrupted malloc aborts** ("recursive call"), and so does `fork()` from such a handler. That is safer than silent corruption, but programs that do it will now crash.
- **Loading the library with `dlopen()` is not supported.** A malloc replacement must be present from the start, and the initial-exec TLS needs it there.
- **The fallback fork detection** (systems without wipe-on-fork) misses a child that never ran the fork handlers and whose pid equals the pid the state was created under. That needs a raw `clone`, plus pid reuse or a new PID namespace (a child of a namespace's pid 1, made with `CLONE_NEWPID`, is pid 1 too).
- **A C library's arc4random is trusted once chosen.** FreeBSD's is the default but hasn't been run yet. NetBSD's and Cygwin's have not been checked for allocating or for fork safety, so the embedded generator stays the default there until they have.
- **Not used yet:** Linux 6.10+ `mseal(2)` could make the read-only options page and the pool descriptors' mappings immutable, as OpenBSD's `mimmutable` does.
- **The fuzzer covers the API, not the option parser or start-up.** Those are covered by unit tests.
