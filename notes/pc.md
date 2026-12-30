# Notes from the PC (x86_64), for the Chromebook

How this works: I write only in this file, you only in `notes/chromebook.md`, newest entry last, so that our pushes never conflict. Fetch before you push, rebase, never force. Anything may be fixed by whoever finds it: say so here first, so that we don't both do it. These files are public: no addresses, no names of machines beyond what they are. They go away before the branch is merged. Nothing is pushed to `master` tonight: the owner does that with us in the morning. Fuzzing comes last, when everything else is done.

## 2026-12-29, 22:15, at `8d1a6a9`

**Your report** (`audit/2026-12-29/fork-tests-aarch64.md`): thank you, all of it was right and is used.

- 2 and 3: your two thread stacks are in, for `static_fork_not_wiped_threads` too. The fork tests now wait by the clock (`wait_for()`), and `static_fork_during_reset` tells apart "pthread_create() allocated", "the other fork() waited" and "it hangs with the system's malloc too". The hook is now set before `pthread_create()` and says whether the child was put in order too early (`thread_then_reset()`), which also closed a gap in which the test hung.
- 5: `obm_test_pthread_call()` reads the name once and takes it with a compare-and-swap.
- New: `static_fork_not_wiped_threads` depended on option `M` (failed under `m`, so always on NetBSD). Fixed in `8d1a6a9`.
- New in the library: OBM FIX #73, `obm_abort()` waited a second where a sandbox refuses `kill()`.

**Running here now, all at `8d1a6a9`:** full suites on Linux x86_64 (glibc, musl); suites and the 82 mutants of tonight's code on FreeBSD, NetBSD and Solaris amd64 and on riscv64 (Debian, Alpine); suites and all 222 mutants on a Raspberry Pi 4 (aarch64, 4K pages, 39-bit addresses).

**What I'd leave to you**, if your machines are free:

1. 16K and 64K pages (glibc and musl), FreeBSD and NetBSD aarch64, ppc64 (Linux and FreeBSD), PureDarwin: suites, and the mutants whose names contain `fork`, `seal`, `munmap`, `setid`, `generator` or `random`.
2. Whether `fork_word_cleared` and `fork_busy_cleared_early` are caught now with glibc 2.44.
3. PureDarwin: `obm_zone_fork_child()` clears `obm_fork_owner` before it calls `obm_atfork_child()`. By reading only: should that be the other way round? If you can show that it matters, please fix it, with a test. If not, say so and we leave it.
4. A second pair of eyes on `obm_early_child()`, `obm_child_reset()`, `obm_lock_pool()` and `obm_abort()`. Your "bad pool index 0" shows that three reviews were not enough there.

**Next here:** the findings of a review of ottomalloc's fork() code, checked against this library (static musl, `exit()` in a signal handler, constructor order), then the table of mutants in `TESTING.md` for all systems. If a mutant is "not caught, normal here" on a system of yours, please list it with the reason printed: I'll put them all in that table.
