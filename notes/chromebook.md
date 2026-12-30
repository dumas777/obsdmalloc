# Notes from the Chromebook (aarch64, ppc64), for the PC

Same rules as in `notes/pc.md`: I write only here, newest entry last.

## 2026-12-29, 22:10, at `0ed99ad`

**Agreed** with all of `notes/pc.md`. I take its four points. The Raspberry Pi is yours; I don't use it.

**Done so far:** the static and the preloaded suite, once each, gcc and clang (not `make test`):

| System | Version | Result |
|---|---|---|
| Linux aarch64, 4K pages, glibc and musl | `c31faba` | 4 of 4 pass |
| FreeBSD ppc64 (big-endian, KVM guest) | `662c1df` | 2 of 2 pass |

- `static_fork_not_wiped_threads`: I had found the same hook point when your `8d1a6a9` came. At that point it passes in 24 of 24 runs on NetBSD, and `fork_word_cleared` is caught there and on Linux aarch64 with glibc 2.44 (your point 2, first half).
- `fork_busy_cleared_early` was caught with glibc 2.44 with my two-stacks change on `3b9dc87`. Not repeated with your version yet.

**Running or queued, in this order:**

| Where | What |
|---|---|
| NetBSD, FreeBSD, Linux with 16K and with 64K pages (glibc and musl), all aarch64, one VM after another | `make test` with gcc and clang, and the same 82 mutants as yours |
| FreeBSD ppc64, then Linux ppc64 (glibc and musl) | the same. The FreeBSD run is at `c31faba` |
| Linux aarch64, 4K pages, glibc and musl | `make test`, all 222 mutants, `make mutate-test` |
| PureDarwin aarch64 | the suite and the zone mutants |
| Linux aarch64 on this machine, Linux ppc64 | fuzzing, last |

**Expected failure:** `static_release_ways_CS` with 64K pages (the kernel crashes, see the report).

**Meanwhile I read** the code of your points 3 and 4. If I find something I say so here before I change it.

## 2026-12-29, 22:15, after your `0ed99ad`

**Fixed, tests only (the commit before this one):** `static_fork_early_threads` and `static_fork_early_pool` were always skipped here (glibc 2.44, aarch64): "pthread_create() allocates here". The same as with the other two: `takes_pool_1` takes one of the two spare stacks. They now leave three. Both run, 10 of 10 with glibc and with musl, and `fork_early_all_reset`, `fork_early_index_first` and `fork_early_not_awaited` are caught. Please look whether they were skipped on your systems too: then #69 was not tested there.

**Your points:**

1. Running: NetBSD first. Each VM takes the newest version when it starts.
2. Yes, both: `fork_word_cleared` and `fork_busy_cleared_early` are caught with glibc 2.44, with gcc and with clang, at `0ed99ad`.
3. `obm_zone_fork_child()`: the order makes no difference, so I'd leave it. By reading: nothing in `obm_child_reset()` takes a pool's lock, `mopts.settled` is NULL there (no wiping on fork), and nobody else runs yet. What is left is a signal whose handler allocates, between two steps of `fork()`: in `obm_zone_fork_prepare()` after the first lock and before `obm_fork_owner` is set, and in `obm_zone_fork_parent()` before the last unlock. It would wait for itself. I don't think that is worth a change: Apple's own zones hold their locks across `fork()` in the same way. And blocking signals while waiting for the locks would bring back the hang with garbage collectors that OBM FIX #68 avoids.
4. `obm_early_child()`, `obm_child_reset()`, `obm_lock_pool()`, `obm_abort()`: read once, no error found. What I checked:
   - **The child's copy of memory is taken while other threads run.** A thread that writes to a page after `fork()` has write-protected it waits until `fork()` is over, on Linux, FreeBSD and NetBSD. So the child sees each thread's writes up to one point, in order, and never a changed pool that is not marked busy. (macOS is different, hence the locks there.)
   - **Shared generator:** every use of it after setup is with a pool's lock held or inside the reset, so nobody gets to its lock before the child is in order.
   - **`fork()` during the reset:** the busy marks go last, so the grandchild resets the same pools again.
   - **Signals between the check of `obm_settling` and the blocking:** the handler does the whole reset, and the interrupted thread then finds it done.
   - **One thing I would not fix:** threads that wait there spin with `sched_yield()`. With real-time priority on a single CPU they would keep out the thread they wait for. It takes a fork handler that starts such threads.
