# Security review of all of obsdmalloc, 2026-12-29

**Reviewed:** all of `obsdmalloc.c`, `obm_random.c`, `obm_port.h` and the build, at commit `1bc79ea` (OBM 1 to OBM 50), not just the latest changes.
**By:** Claude (Opus 5.6), at the owner's request, in four instances that worked apart from each other, each on one area, and that saw only the code. Claude also wrote much of the code, so this is not an outside review.
**Why:** a flaw in the code of the same day (OBM 49) was found only when the fixes were carried over to a sister project. The question was how many more like it there are.
**Status:** 21 findings are fixed, as OBM 51 to OBM 71 in [SECURITY.md](../../SECURITY.md). One is documented there as a limitation, and the smaller notes below are documented or accepted. The fixes were then reviewed themselves, before anything was published: see "Review of the fixes". That led to OBM 72 and to a new version of OBM 68 and 69.
**Step by step:** every version of the fixes, and the notes that the two instances of Claude who wrote and tested them left for each other, are on the branch [`fork-rework-test`](https://github.com/dumas777/obsdmalloc/tree/fork-rework-test/notes). `master` has the result.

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

New code can bring new flaws, so two more instances, which had not seen the first four at work, looked at the fixes for OBM 51 to 71 before they were published. They found no way to corrupt memory and nothing critical or high, but one of the fixes had made things worse for some programs. Severities are for the unpublished version: no release and no version on the main branch had findings 1, 2, 3 and 5.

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

### The new version of OBM 68 and 69

A third instance, new to all of this, reviewed only the new `fork()` code. It found two more flaws, both proven with ordinary programs. No release and no version on the main branch had them; an earlier state of the branch `fork-rework-test` did, for less than an hour.

| # | Severity | Finding | What was done |
|---|---|---|---|
| 11 | Medium | In a new child, another library's fork handler starts a thread, and that thread calls `fork()` while the main thread puts the allocator in order. The grandchild then used pools that were half-way through a change, as if they were good. It was stopped with an error in 45 of 600 cases; damaged memory without an error was possible. | A pool counts as in use until it is set up anew, so such a grandchild starts over: test `static_fork_during_reset`. 0 of 2,000 since |
| 12 | Medium | A signal that reached a new child while the allocator was put in order ended it with "recursive call" if its handler allocated. This hit programs with one thread too, in 7 of 20,000 cases. | Signals wait for that moment, in the child only: tests `static_fork_reset_signal`, `static_fork_mask_fails`. 0 of 40,000 since |
| 13 | Low | In a static program on FreeBSD, a child made before the threads library had started used that library too early. Shown with a stand-in only. | It does not any more, test `static_fork_threads_late` |
| 14 | Informational | On emulators that promise to clear memory in fork children and do not, a second thread could put the child in order once more, under the first one's hands. | The word that tells is not cleared any more, test `static_fork_not_wiped_threads` |

The same instance then checked these four fixes, and found that the one for finding 12 blocked too much:

| # | Severity | Finding | What was done |
|---|---|---|---|
| 15 | Low | `SIGSYS` was blocked as well. A sandbox may do system calls for its program in a handler for that signal, and the kernel ends a process at once when a blocked `SIGSYS` is raised by a system call: 198 of 200 children of such a program died. | The signals that a fault or a system call raises stay open, test `static_fork_reset_fault`. 0 of 500 since |
| 16 | Low | In a new child, a thread that wanted the very pool that another thread was just setting up anew read that pool's number before it looked whether it had to wait. The number is 0 for a moment, and the library ended the child with "bad pool index 0". Not found by the review, but by running its tests on NetBSD again and again (1 to 3 of 80 runs). It takes another library's fork handler that starts threads in the child. Fixed: it waits first. Test `static_fork_early_pool`, mutant `fork_early_index_first`. |

After that it had nothing left against this code.

Another flaw turned up in the evening, because a test's reason for being skipped was untrue. The review had only read the code for Solaris:

| # | Severity | Finding | What was done |
|---|---|---|---|
| 17 | Low | On Solaris, all that the library keeps out of core dumps was in the core file of a `fork()` child: memory from `malloc_conceal()`, the random state, the canaries' key. That system does not pass on to a child what `madvise(MADV_DONTDUMP)` asked for. In v0.1.0 too. | OBM 74: the child asks again. Shown with a small program without obsdmalloc on Solaris 11.4; Linux and FreeBSD do pass it on |

### The last look at it

Another new instance then reviewed the finished `fork()` code: what each thread can see of a child that is not in order yet, with 56,700 forks under signals, threads and other libraries' handlers at once, with every pool's records closed until they were set up anew, and with all that the review of [ottomalloc](https://github.com/dumas777/Malloc-Implementations-Ottomalloc)'s version had found. No way to use a pool before it is in order, and nothing critical, high or medium. Five small things:

| # | Severity | Finding | What was done |
|---|---|---|---|
| 18 | Low | A signal that waited until a new child was put in order, and whose handler makes another child past the C library's `fork()` and returns in it: that one waited for ever, 3 times in 6,000. Not in v0.1.0. | It does the work itself, test `static_raw_fork_again` |
| 19 | Low | Such a child, made while malloc took a new seed, could draw the same random bytes as its parent. In v0.1.0 too, by reading. | OBM 75, test `static_raw_fork_random` |
| 20 | Low | The fix OBM 73 did not cover a sandbox that refuses signals to threads only, if the program catches, ignores or blocks `SIGABRT`. | OBM 73 extended, test `static_abort_at_once` |
| 21 | Informational | A child made with a bare `clone(2)` needs one more system call at its first allocation, which a sandbox may not allow. | Documented |
| 22 | Informational | With musl, an error in a child made with a bare `clone(2)` ends the parent too, as any `abort()` there does. In v0.1.0 too. | Documented at first. Solved with OBM 76, test `raw_fork_error_spares_parent` |

It also noted that threads which wait for a new child to be put in order only yielded the CPU. With a higher real-time priority than the thread that does the work, on the same CPU, they would never have let it go on. They now sleep after a moment.

The review before this one also listed four limits that remain. A child made past the C library's `fork()` in a signal handler that then returns into malloc can hang (see "Residual risks" in SECURITY.md). So can a child of a `fork()` that comes while another thread is still setting the allocator up, which needs a thread that exists before the first allocation. On Darwin, a signal handler that allocates can hang in the few instructions between the release of the fork lock's mark and the new code (by reading only, not tried there). And a kernel that cleared memory at one `fork()` and not at the next would not be noticed; none is known.

### The check of the last changes

A new instance read the changes that came out of this last look, and OBM 74. It sent a signal at every single instruction of a new child's first allocations, with a handler that makes one more child there: about 49,000 of them, and all went on correctly. It found nothing of high or medium severity.

| # | Severity | Finding | What was done |
|---|---|---|---|
| 23 | Low | On Solaris, more children than documented have memory from `malloc_conceal()` in their core file: `free()` and `realloc()` that look for a block of another thread pass through that pool too. | Documented |
| 24 | Low | Also on Solaris, a child made by `fork()` in a signal handler, which runs no fork handlers there, asked for nothing again. | It does at its first allocation, for the keys and the random state, test `static_raw_fork_nodump`. The rest is documented |
| 25 | Low | Where the kernel cannot clear memory in fork children, another library's fork handler that starts threads can do more harm than hang the child. In v0.1.0 too. | Documented |
| 26 | Informational | The pages for new records about `malloc_conceal()` memory were not marked again (addresses and sizes, no contents). | OBM 74 extended, test `static_fork_nodump` |
| 27 | Informational | Threads that wait for a new child to be put in order went round without a pause where a sandbox refuses `nanosleep()`. | They yield then, test `static_fork_wait_no_sleep` |
| 28 | Informational | With signals to a thread refused, but not those to the process, an error ended the program with `SIGSEGV` instead of `SIGABRT`. | Both are tried, test `static_abort_refused` |
| 29 | Informational | OBM 74 went through the records of `malloc_conceal()`'s pool without the check for damage that every other use makes. | It checks first, test `static_fork_corrupt_pool` |

### Found while the fixes were tested in ottomalloc

Neither review had looked at what the C library's `abort()` does before it ends a program. Tests of [ottomalloc](https://github.com/dumas777/Malloc-Implementations-Ottomalloc) on Solaris hung there:

| # | Severity | Finding | What was done |
|---|---|---|---|
| 30 | Low | On FreeBSD, NetBSD and Solaris, `abort()` first writes out what the program's streams hold. With data for a full pipe the program did not end after a detected error, and its other threads went on. With `stderr` itself a full pipe, that happened on every system. In v0.1.0 too. | OBM 76: the library ends the program itself, test `error_ends_program` |

The first version of this fix had a mistake of its own, found by one more test before it was published: if the program's handler for `SIGABRT` ran into an error itself, it was called again and again until the stack was used up. It is called once now.

### The review of that fix

One more independent review read only the code that ends the program, and tried it with 14 small programs. Its main finding was a mistake that the fix itself had brought in (31). None of this is in a release.

| # | Severity | Finding | What was done |
|---|---|---|---|
| 31 | Medium | A crash handler of the program that takes a lock of its own and then runs into an error in malloc was called a second time and waited for its own lock for good. The program did not end. | The handler has a turn only if the program did not have `SIGABRT` blocked, as such a handler has. `SIGABRT` is only opened by force once the default action is set |
| 32 | Low | While the library waited for room in a full `stderr`, other signals got through. Their handlers cut the wait short, so the message was lost, or jumped out of the library, and the program went on. | Signals are held back until the message is out |
| 33 | Low | If the reader of `stderr` was gone, `SIGPIPE` came first. With a handler that jumps out, the program went on. | Nothing is written if nobody can read it, and `SIGABRT` is sent before other signals are let through |
| 34 | Low | The message went out in several pieces. In a pipe in packet mode with room for one piece, the second waited for good. | One `write()` |
| 35 | Informational | Linux and Solaris say of a socket in part full that it takes nothing, so the message was lost although there was room. | `send()` without waiting is tried last |
| 36 | Informational | Three cases stay: the last room in a pipe taken by somebody else, a sandbox that ends single threads, and a handler that waits for a thread with an error of its own. | Listed in `SECURITY.md` under the known limits |

The tests are new cases in `error_ends_program` and the new `error_message_arrives`. Running them on the other systems showed one more: in a child made past the C library's `fork()`, FreeBSD's `pthread_kill()` does nothing and reports success, and NetBSD's finds no such thread. An error there would have ended the child only through `SIGKILL`. The library uses `raise()` there now (test `raw_fork_error_spares_parent`).

### The review of the rewritten fix

The changes for 31 to 35 were read once more by another new instance, with 15 small programs. It found nothing of high or medium severity. One finding (38) was new in the rewritten code; the others were there before.

| # | Severity | Finding | What was done |
|---|---|---|---|
| 37 | Low | A crash handler installed with plain `signal()` has only the signal of the crash blocked, not `SIGABRT`. After an error in malloc it was still called a second time, and waited for its own lock. With glibc's own malloc that happens too. | The handler has no turn either if the signal of a fault is blocked |
| 38 | Low | The library called `poll()` and `send()` by name. A program may have functions of its own with these names, and then got the library's call: if its `poll()` was its event loop, the program did not end after an error. | By number, where the system has one (all systems tested), test `own_names` |
| 39 | Low | An error of the random generator and one of the allocator each counted for themselves whether the program's `SIGABRT` handler had run, so it could run twice. | One flag for both. `static_random_error_ends` counts the runs: it had passed before |
| 40 | Low | Signals that came while the message waited were let through together with `SIGABRT`, even if the program ignores that one. A handler that jumps out of the library kept the program going. | Such signals are thrown away before the program's own handler runs, and without one nothing but `SIGABRT` is let through |
| 41 | Low | Without random bytes from the system, the library ended the program with `raise(SIGKILL)`. With musl, in a child made by a bare `clone(2)`, that ended the healthy parent. | The same way out as after any other error, with a message, test `static_no_entropy` |
| 42 | Informational | In glibc before 2.41, `abort()` ends in a trap, over and over. If the program is process 1 of a container, and its handler for the trap's signal returns, it did not end. By reading, and with a stand-in for that `abort()`. | The signals of faults get their default action first, test `static_old_abort_ends_pid1` |
| 43 | Informational | The known limit about threads that a handler waits for was described too narrowly. | `SECURITY.md` says it in full |

`error_message_arrives` now also looks at a terminal and at a file.

### The third review

The changes for 37 to 43 were read once more, with 16 small programs. All of them are closed, but the new code had four flaws of its own (44 to 47). Trying the test for 45 on the other systems showed 48.

| # | Severity | Finding | What was done |
|---|---|---|---|
| 44 | Low | Signals that waited were thrown away by ignoring them for a moment. Linux does not start an interval timer again after that, so a timer that ends a program when its crash handler hangs did not come any more. And a child that another thread made in that moment went on ignoring the signal (14 of 291,641 children, in a program that did nothing but fork). | `sigtimedwait()` takes them, where there is one |
| 45 | Low | `poll()` can report an error for a full socket, not that it has room (Linux, with something in the socket's error queue). The message was written then, and waited for good. | `send()` without waiting comes first in that case |
| 46 | Low | Where a sandbox refuses a signal to one thread, the error of a second thread sent `SIGABRT` to the process, and `SIGKILL` at once: 95 of 100 programs ended by the second, without a core file. | It waits up to a second for the first to work, if that is the last one and was sent. Test `static_abort_refused_thread`; the first version waited 10 ms, which was not enough on a busy machine |
| 47 | Low | On NetBSD, the `SIGPIPE` of a write to a pipe that nobody reads goes to the whole process. In a program with threads another one took it, and the program ended by `SIGPIPE`, without its handler for `SIGABRT`. Suspected by the review, seen in the test. | Nothing is written if `poll()` says that nobody reads |
| 48 | Low | `send()` with `MSG_DONTWAIT` waits for room in a full local socket on NetBSD and Solaris, so an error did not end a program with such a `stderr`. | NetBSD has a second flag for it (`MSG_NBIO`). On Solaris the library does without `send()` |
| 49 | Low | The wait of 46 was a second long also where that signal can end nothing: in process 1 of a container, or where the sandbox refuses `sigaction()` as well and the program catches `SIGABRT`. The other threads went on meanwhile. | It does not wait there |
| 50 | Low | If the program catches `SIGABRT`, two more system calls came after an error (`sigpending()`, `sigtimedwait()`), which a sandbox that ends a thread for an unexpected call could answer with the end of that thread alone. | They are made only if the message took its time (52), or could not be written |
| 51 | Informational | If somebody else sent `SIGABRT` while the message waited, the program's handler for it ran twice. | That one is taken away like the others, where there is `sigtimedwait()` |
| 52 | Low | The fix of 50 counted only the wait for room. `poll()` may say at once that there is room and the `write()` take long all the same (a log file opened with `O_SYNC`, a busy disk). What arrived meanwhile was then not thrown away, and a handler that jumps out kept the program going: 113 of 200 runs with such a file and a 1 ms timer, 7 of 200 before that fix. | The library looks at the clock: more than 0.1 ms counts as a wait, and so does no time at all: then the clock is too coarse to tell, as GNU/Hurd's, whose steps are 10 ms |
| 53 | Low | GNU/Hurd only, found by its first run with these tests: signals that arrived while the message waited were not thrown away, so a handler that jumps out kept the program going. Its `sigtimedwait()` returns a signal and leaves it waiting (glibc 2.44), and an ignored signal is thrown away only when it is let in. | The library ignores each such signal, lets it in for a moment, and blocks it again |
| 54 | Low | Darwin only, found by its first run with these tests: `send()` with `MSG_DONTWAIT` waits in a full local socket, so an error held the program up for good if `stderr` was one. | The library goes by `poll()` alone there, as on Solaris |

The tests are new cases in `error_ends_program`: a timer that ends a hanging program, a full socket, and a second thread while nobody reads. `static_error_no_sigtimedwait` runs the other way of 44. For 49 to 51: `static_abort_refused_pid1`, `static_abort_at_once`, `static_error_asks_little`, and one more case in `error_ends_program`.

49 to 51 come from the same reviewer's last look at the fixes of 44 to 48, which are otherwise closed, in obsdmalloc and in ottomalloc. 52 comes from the check of those three fixes, 53 and 54 from running the tests on GNU/Hurd and on Darwin (PureDarwin). Their tests are `static_error_slow_write`, `static_error_coarse_clock`, `static_error_no_sigtimedwait` and `error_ends_program`.

## Limits of this review

Only x86_64 Linux with glibc was run. The code for the BSDs, Solaris, illumos, GNU/Hurd and Darwin was only read, and in part. No set-user-ID test with root, no statistical test of the random numbers. `OBM_SYSTEM_ARC4RANDOM=1` was only read.
