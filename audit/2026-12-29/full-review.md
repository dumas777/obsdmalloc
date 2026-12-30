# Security review of all of obsdmalloc, 2026-12-29

**Reviewed:** all of `obsdmalloc.c`, `obm_random.c`, `obm_port.h` and the build, at commit `1bc79ea` (OBM 1 to OBM 50), not just the latest changes.
**By:** Claude (Opus 5.6), at the owner's request, in four instances that worked apart from each other, each on one area, and that saw only the code. Claude also wrote much of the code, so this is not an outside review.
**Why:** a flaw in the code of the same day (OBM 49) was found only when the fixes were carried over to a sister project. The question was how many more like it there are.
**Status:** 21 findings are fixed, as OBM 51 to OBM 71 in [SECURITY.md](../../SECURITY.md). One is documented there as a limitation, and the smaller notes below are documented or accepted. The fixes were then reviewed themselves, before anything was published: see "Review of the fixes". That led to OBM 72 and to a new version of OBM 68 and 69.

## Result

Nothing critical or high. No way was found to corrupt memory through the allocator from a correct program in normal use. Two findings can corrupt memory in a correct program, both in rare conditions: a lock that cannot be taken for lack of memory (OBM 70), and memory locked with `mlockall()` on NetBSD (see below). Most of the others weaken a protection that matters once the program has a memory bug of its own.

| Area | Medium | Low | Informational |
|---|---|---|---|
| A: the life of a block (`malloc`, `realloc`, `free`, canaries) | OBM 62 | OBM 63, 64, 65 | OBM 66, 67 |
| B: the memory below (mappings, caches, tables, placement) | | OBM 58, 59, 60 | OBM 61, cache limits |
| C: threads, `fork()`, signals, locks | OBM 52, 68 | OBM 59, 69, 70, 71, locked memory | setup window |
| D: startup, options, random numbers, messages, exports | OBM 51 | OBM 52, 53, 54, 55 | OBM 56, 57, early allocation |

OBM 52 and OBM 59 were each found by two of them.

## Not fixed

- **Locked memory in fork children (Low).** By reading, instance C expected that the BSDs copy locked pages at a `fork()` one after another, while other threads go on, so that a child can see a pool half-changed and take it for idle. Measured afterwards, with the allocator's own records locked and other threads allocating all the time:

  | System | Forks | Children with such a pool | Stopped by malloc |
  |---|---|---|---|
  | NetBSD 11.1, locked | 1,500 | 202 | 107 |
  | NetBSD 11.1, not locked | 1,500 | 0 | 0 |
  | FreeBSD 15.2, locked | 2,500 | 0 | 0 |
  | FreeBSD 15.2, not locked | 1,500 | 0 | 0 |

  The child cannot tell such a copy from a good one. Marking every pool that was used around the fork would make `realloc()` abort in children of ordinary programs, where nothing is wrong. See "Residual risks" in SECURITY.md.
- **The setup window (Informational).** A signal handler that allocates or forks in the few instructions of the first allocation between taking the setup's lock and noting that hangs.
- **Cache limits (Informational)** count pages, not bytes, and hold for each pool. README.md now says so.
- **An allocation from `.preinit_array` (Informational)** comes before the C library has set up the environment, so `OBSDMALLOC_OPTIONS` is not seen. README.md now says so.

## What was checked and found sound

- **A:** a model of the allocator (9 kinds of block, 22 sizes, up to two resizes and a release, with failing system calls) ran 30,000 to 69,000 sequences under each of 15 option sets, and fewer with 16 KiB and 64 KiB pages emulated: no difference. It noticed each of the six places that hide a canary when that was taken out.
- **B:** a second model followed every page through 24 option sets, five mixes of failing calls and four builds, and walked all pools after each operation: protections, contents and counts were always right, no page had two owners.
- **C:** by reading: lock order, all exits of the public functions, the order of the busy flag and the changes on weakly ordered CPUs, cancellation, nested forks.
- **D:** 12,155 option strings match a model written from README.md; 19 odd options files behave as documented; every memory limit from 1 to 1,499 pages either refuses to start or runs with full protection; the exports are exactly the 18 listed.

## Review of the fixes

New code can bring new flaws, so two more instances, which had not seen the first four at work, looked at the fixes for OBM 51 to 71 before they were published. They found no way to corrupt memory and nothing critical or high, but one of the fixes had made things worse for some programs. Severities are for the unpublished version; no released or pushed version had findings 1, 2, 3 and 5.

| # | Severity | Finding | What was done |
|---|---|---|---|
| 1 | Medium | The fix for OBM 68 blocked all signals during `fork()`. A program whose garbage collector stops threads with signals could then hang: a stopped thread held a lock of the C library, `fork()` waited for that lock with signals blocked, and the collector waited for its answer. Shown in 3 of 3 runs. | OBM 68 was redone: no lock is held across `fork()` any more, so no signal has to be blocked. |
| 2 | Low to Medium | For the same reason other libraries' fork handlers ran with all signals blocked, threads that they started kept that, and their own changes to the signal mask were undone. | Gone with 1, test `fork_handlers_signals` |
| 3 | Low to Medium | A fork handler that itself calls `fork()` stopped the program on systems whose locks notice a second lock by their owner (the BSDs, Solaris, illumos). On Linux it hung, as before the fix. | Works now, test `fork_in_fork_handler` |
| 4 | Low | OBM 69 was incomplete: two threads started by another library's fork handler in the child could both put the allocator in order, one while the other already worked with it. | One does it, the others wait: test `static_fork_early_threads` |
| 5 | Low | A program that hung as in 1 could only be ended with `SIGKILL`. | Gone with 1 |
| 6 | Low | OBM 69 was incomplete: a child made past the C library's `fork()` that calls `fork()` before it allocates could hang. | Works now, test `static_raw_fork_forks` |
| 7 | Low | An error in the random generator ended only the thread, not the program, if a cancellation request was pending for that thread. | Same ending as for all other errors, test `static_cancel_in_random` |
| 8 | Informational | OBM 54 did nothing on a system that cannot tell which programs are set-ID. | `S` is used there too, conf_test `conf_unknown_setid_uses_S` |
| 9 | Low | The fix for OBM 60 could turn random placement off without a word where addresses have only 38 or 39 bits and the limit on the stack is very large. | At most half of the range is kept free for the stack |
| 10 | Low | `freezero()` and `recallocarray()` left data in the part of a block that an earlier `realloc()` had given up. Older than the fixes, from OpenBSD's code. | OBM 72 |

Carrying the fixes over to [ottomalloc](https://github.com/dumas777/Malloc-Implementations-Ottomalloc) found two small things more: the fix for OBM 53 wrote to a value that was empty already, which crashes if that is a read-only string, and a test noticed its flaw only most of the time.

## Limits of this review

Only x86_64 Linux with glibc was run. The code for the BSDs, Solaris, illumos, GNU/Hurd and Darwin was only read, and in part. No set-user-ID test with root, no statistical test of the random numbers. `OBM_SYSTEM_ARC4RANDOM=1` was only read.
