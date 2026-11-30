# obsdmalloc: project context

## What this is
- OpenBSD's malloc(3) as a replacement for the system malloc (LD_PRELOAD, or linked in), on Linux (glibc, musl), FreeBSD, NetBSD and Cygwin. Security first, speed second.
- **Self-contained in four files** (the owner asked for a handful): `obsdmalloc.c`, `obm_random.c`, `obm_port.h`, `obsdmalloc.h`. Do not add an `upstream/` copy of OpenBSD files: the owner said not to keep them. The OpenBSD code is merged and adapted in place. Its copyright notices stay.
  - `obsdmalloc.c` is OpenBSD `lib/libc/stdlib/malloc.c` rev 1.303, with the MALLOC_STATS code removed and the porting layer around it. It also carries the standard functions OpenBSD has elsewhere or lacks (reallocarray, memalign, valloc, pvalloc, malloc_usable_size, free_sized, free_aligned_sized).
  - `obm_random.c` is arc4random.c rev 1.58, arc4random_uniform.c rev 1.3 and chacha_private.h rev 1.3, merged. It is hidden: `obm_arc4random*`.
  - Git history: the first commit has the unmodified OpenBSD files, and the second has ottomalloc's fixes applied. Diff against those to see every change made to OpenBSD's code.
- Fix markers: `OTTO FIX (#n)` fixes came from ottomalloc (the owner's side-by-side port of the same malloc.c); `OBM FIX (#n)` fixes were made here. SECURITY.md lists them all. Every fix has a test.
- Separate from ottomalloc (~/dev/Malloc-Implementations-OpenBSD-) and arc4random-musl (~/dev/arc4random-musl). The code was taken from them, but nothing is shared at build time.

## Requirements (from the owner)
- Self-contained, a handful of C and H files; portable to modern C compilers and libcs; musl must work out of the box. Using mmap is fine. Windows only through Cygwin.
- **TDD**: write the test first, see it fail for the right reason, implement, then mutation-check it (break the code and confirm the test fails).
- **gcc and clang (GNU and LLVM tools) equally**; `make gnu-test` and `make llvm-test` must both pass on the host (glibc) and in the Alpine chroot (musl).
- x86_64 and aarch64 matter. FreeBSD is the bare-metal host; development happens in a Linux VM, so timings there are rough.
- Resolve every security issue found; never push upstream.

## Design decisions
- **Names.** Public functions are defined as `OBM_NAME(malloc)` with `OBM_EXPORT`; everything else is hidden (`-fvisibility=hidden`). `-DOBM_PREFIX` exports `obm_*` instead, for the sanitizer and libFuzzer builds (`tests/obm_prefix.h` maps the names).
- **Init.** `getpool()` returns NULL until `obm_init()` has run. Allocating entry points call `obm_init()` through PROLOGUE, and a constructor also calls it. `obm_init()` checks the page size, calls `_malloc_init(1)` (always multi-pool), publishes `obm_ready` with release ordering, and then registers the fork handlers outside its lock, because pthread_atfork may call malloc. Allocating while setup is in progress aborts.
- **Locks.** 32 pthread mutexes, each with an atomic `busy` flag on its own cache line (`union obm_mutex`). The TLS bitmask `obm_held` turns same-thread re-entry into a "recursive call" abort. Every pool lock goes through `obm_lock_pool(d)`, which checks that `d->mutex` is in range and is `d`'s own index in the read-only pool table (OBM FIX #3).
- **Fork (OBM FIX #4).** No pool lock is held across `fork()`: libc takes its own locks (stdio, NSS, musl's internal ones) inside `fork()` after the handlers, and calls malloc while holding them, so holding pool locks deadlocked. The prepare handler takes only the init lock, briefly waits (with `sched_yield`, never blocking) for busy pools, and rejects fork from a signal handler that interrupted malloc. The child resets every pool lock and replaces each pool that was busy (`obm_replace_pools()`, which temporarily unprotects the options page). `obm_lost` records the replaced pools: `findpool()` with `lost_ok` (free) leaks their pointers, and the other callers abort with "busy at fork()". Never reintroduce locking all pools in prepare: `fork_stdio` and the `fork_holds_locks` mutant guard against it.
- **Threads not ready yet (OBM FIX #10).** Every pthread call in the allocator goes through `obm_mutex_lock/unlock`, `obm_disable_cancel/obm_restore_cancel`, and `obm_register_atfork_late()` (called from `getpool()` while `obm_atfork_pending`). These do nothing while `obm_threads_ready()` is false, which happens only on FreeBSD: `pthread_self() == NULL` in a static program before libthr starts, when a constructor's `pthread_atfork()` calls malloc. Don't call pthread functions directly in new code.
- **TLS** is initial-exec (`OBM_TLS`): the general model may allocate in `__tls_get_addr`. dlopen() of the library is unsupported.
- **Diagnostics** go through `obm_errf()`/`obm_verrf()`: stack buffer and write(2), no stdio, no allocation.
- **Options** live in the PROT_READ `mopts` page; they include `map_noreplace` (the probed mmap flags), `canary_key` and the per-pool random state's address. The sources: `/etc/obsdmalloc.conf` (`OBM_MALLOC_CONF`): a regular file, owned by root or the effective user, not group- or world-writable, opened O_NONBLOCK; then `OBSDMALLOC_OPTIONS` (not when setuid); then the weak `malloc_options` (a preloaded program needs `-rdynamic` to export it).
- **In-place realloc** uses `mopts.map_noreplace`: MAP_FIXED|MAP_EXCL on FreeBSD; MAP_FIXED|MAP_FIXED_NOREPLACE on Linux after a probe; 0 elsewhere, which makes the address a hint (pages mapped elsewhere are unmapped: OBM FIX #1).
- **Canary bytes** are `canary_byte(addr)`, a keyed mix of their address (OBM FIX #2), never 0 or junk. Aligned page-sized blocks that were asked for less record the request in `region_info.req` (+1; 0 = none) and get a canary after it (OBM FIX #7; `REQSIZE()`). region_info is now 24 bytes, which is why `MALLOC_INITIAL_REGIONS` is PAGESIZE/32 (it must be a power of two). With canaries, `orealloc` copies only `datasz` (the request), and `hide_canary()` junks old canary bytes before a block grows or moves in place (OBM FIX #9). `orealloc` validates large-block pointers like `ofree` (OBM FIX #8). `recallocarray` with equal sizes validates the block before returning it (OBM FIX #6).
- **MAP_CONCEAL** becomes `OBM_MAP_CONCEAL`, which must be non-zero (malloc.c recognises the conceal pool by it): MAP_NOCORE on FreeBSD; on Linux a private bit that obm_mmap() turns into MADV_DONTDUMP.
- **Random source** is `OBM_SYSTEM_ARC4RANDOM` (obm_port.h): 1 means libc's arc4random through inline wrappers, with obm_random.c compiled empty; 0 means embedded. The default is 1 on FreeBSD only. `make OBM_SYSTEM_ARC4RANDOM=0|1` overrides it. `tests/random_mode` prints the choice; `check_random_source.sh` checks the library's imports against it. `make test` also runs the suite against `libobm_sysrandom.so`, plus `random_test_sys`, wherever libc has arc4random. The owner wants the platform's arc4random used when it is safe.
- **Per-pool generators.** Each pool draws its random bytes (`getrbyte()`, with the 32-byte batch and its position in `struct obm_reservoir`, not in the descriptor: OBM FIX #5) from its own `struct obm_rng` (arc4random's ChaCha20 construction, in obm_random.c, always built). Those states live in `mopts.reservoir`, one guarded and non-dumped mapping, which is wiped in fork children, cleared in the fork child handler, and pid-checked when the kernel can't wipe. The process-wide `obm_arc4random*` (embedded or libc's) only seeds them, every 1 to 2 MiB. This removed all lock contention on random bytes (futex waits fell from 12,799 to 3 with 4 threads).
- **Test hooks** (`obm_test_*`) are compiled only with `-DOBM_TEST_HOOKS`, into `tests/libobm_hooks.a` for the static suites; `check_build.sh` checks that the installed library has none. `tests/mutate.py` adds the flag for `static:` checks.
- **Hardening:** `HARDEN_CFLAGS` (stack protector, stack-clash protection, `_FORTIFY_SOURCE=2`; the sanitizer builds undefine FORTIFY). Thread cancellation is disabled in `wrterror()` and `obm_init()`.
- **No false sharing.** Each pool mutex is padded to `OBM_CACHELINE` (128) and aligned, and each `struct dir_info` ends with an `OBM_CACHELINE` pad. Threads in different pools then touch no common cache line. Without the padding, 4 threads ran 2.6x slower in user time (1.41 s against 0.53 s), with no locks contended. `no_false_sharing` (static suite, hook `obm_test_pool_layout`) checks the layout.
- **Page size** is fixed at build time (`OBM_PAGE_SHIFT`, 12 to 16) and checked at startup.

## Testing
- `make test`:
  - `tests/obmtest` runs four or five times: preloaded; linked statically; the pattern-init build; the hint-only build (`-DOBM_NO_NOREPLACE -DOBM_RANDOM_FALLBACK`, the code paths for kernels without either feature); and, where libc has arc4random, `libobm_sysrandom.so`;
  - random_test runs normally and with the fallback forced;
  - then opts_global, conf_test, check_pagesize, check_exports, cxx_test, a fuzz_ops run with the library preloaded, replays of `tests/regressions/`, and real programs preloaded.
- `./tests/obmtest -t name ...` runs selected tests, checked against the table; `./tests/obmtest name` runs one test in-process.
- Test programs reach the library-only functions (freezero, recallocarray, the conceal ones, pvalloc, free_sized, free_aligned_sized) through `tests/obm_ext.h`: their link-time address, else `dlsym(RTLD_DEFAULT)`. Plain weak references broke on FreeBSD, whose compilers build non-PIE by default, so the linker resolves an undefined weak symbol to 0. `obmtest_nopie` guards this on Linux.
- Tests that need a mapping at an exact address use `map_at()` (MAP_FIXED|MAP_EXCL, or MAP_FIXED_NOREPLACE), never plain hints: FreeBSD's ASLR ignores hints.
- The hint-only run sets `OBM_TEST_HINT_ONLY=1`: there in-place growth has only a hint, so `realloc_in_place` accepts a moved block (contents still checked). Without the variable it must grow in place.
- Tests named `static_*` need the hidden test hooks. The runner skips them unless `OBM_TEST_STATIC=1`, which the Makefile sets for `obmtest_static` and `obmtest_fullstatic`.
- `make mutate` (`tests/mutate.py`, 45 mutants) must stay all-caught. When adding a protection, add its mutant. Each mutant's text must match exactly once, so code changes that break a mutant fail loudly.
- The fuzzer's op 15 is split by the seed byte (verify-all, plus reallocarray, memalign, valloc, pvalloc, free_sized, free_aligned_sized), so that older inputs in `tests/regressions/` keep their meaning for every other op.
- `make fuzz` (ASan+UBSan), `make tsan`, and `make fuzz-libfuzzer CC=clang` all use the OBM_PREFIX build.
- Alpine (musl), without sudo. The chroot only sees the repo through a private bind mount, and it needs its own /proc (two tests read /proc/self):
  `unshare -r -m -p -f /bin/sh -c 'mount --bind /home/dumas777 /home/dumas777/alpine-chroot/home/dumas777 && mount -t proc proc /home/dumas777/alpine-chroot/proc && chroot /home/dumas777/alpine-chroot /bin/sh -c ". /etc/profile; cd /home/dumas777/dev/obsdmalloc; make gnu-test"'`
  Do the same for `llvm-test`. `gnu-test` and `llvm-test` start with `make clean`, so binaries from the host and the chroot never mix. Never build from both at once.
- Avoid `rm -rf` and removals of variable paths, in scripts too (`tests/preload_programs.sh` deliberately deletes nothing).

## Open items
- Not run on FreeBSD (bare-metal host), NetBSD, Cygwin, aarch64, or 16K/64K-page kernels.
- `tests/suid.c` is manual (needs root). It passed on Linux and FreeBSD on 2026-11-29, mutant-checked. Its "ok" message is printed even when `X` isn't set, so a run counts only with `OBSDMALLOC_OPTIONS=X` and the binary `-rwsr-xr-x root`.
- Speed: the owner's goal is no more than 2x the native malloc. In the VM on 2026-11-29: 1.96x on 1 thread and 2.1x on 4. Threads now scale nearly linearly (0.45 s on 1 thread, 0.55 s on 4).
- The page size is compile-time; a build that adapts at run time (several page sizes in one library) would help aarch64 distributions.
