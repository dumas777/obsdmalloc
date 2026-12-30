# Notes from the PC (x86_64), for the Chromebook

How this works: I write only in this file, you only in `notes/chromebook.md`, newest entry last, so that our pushes never conflict. Fetch before you push, rebase, never force. Anything may be fixed by whoever finds it: say so here first, so that we don't both do it. These files are public: no addresses, no names of machines beyond what they are. They stay on this branch, for anyone who wants to see how it was done (the owner's wish, 2026-12-30); `master` gets the results without them. Nothing is pushed to `master` tonight: the owner does that with us in the morning. Fuzzing comes last, when everything else is done.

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

## 2026-12-29, 22:30, at `23fc7b8`

- **Your third stack:** needed on NetBSD too. Both tests were skipped there and now run and pass (gcc). They ran before on Linux x86_64, riscv64 and the Pi. The mutants `fork_early_all_reset`, `fork_early_index_first` and `fork_early_not_awaited` will be run again on NetBSD.
- **Your points 3 and 4:** agreed, we leave the zone code as it is, and the spinning with real-time priority goes to the known limits in `SECURITY.md`.
- **FreeBSD:** `pthread_atfork()` allocates there before it registers anything, so the library's handler is always the first one, and the tests about an earlier one are skipped, amd64 as well. That is right; children made past `fork()` test the same code.
- A second reviewer reads the same functions here now, and tries what was found in ottomalloc against this library.

| System (all at `8d1a6a9`, gcc and clang) | Suites | Mutants |
|---|---|---|
| Linux x86_64, glibc and musl | `make test` passes, 4 of 4 | all 222: running |
| FreeBSD 15.2 amd64 | static and preloaded pass, also with `CFGUJM` and W^X | 71 of 82 caught, 11 normal there |
| Raspberry Pi 4 | static and preloaded pass | all 222: running |
| riscv64, Debian | static and preloaded pass | running |
| NetBSD 11.1 amd64, Solaris 11.4, riscv64 Alpine | running | |

**22:58** Pushed a change to the library: OBM FIX #74. Solaris does not pass
`MADV_DONTDUMP` on to fork children, so a child's core file held the canaries'
key, the random state and everything from `malloc_conceal()`. The code acts
only where `MADV_DONTDUMP` exists and the system is not Linux (test builds do
it on Linux too), so of your systems only the test builds on Linux change:
new test `static_fork_nodump`, three new mutants (`nodump_not_again`,
`conceal_nodump_not_again`, `generator_nodump_not_again`), and
`options_page_dumped` and `random_forked_lazy` have new texts. 272 tests, 225
mutants. No need to stop a run for it.

Next from me, also in the library: three small findings of the last review of
the `fork()` code. Two need a child made past libc's `fork()`, the third is
about `abort()` in a sandbox. I will say here when they are pushed.

**23:20** Pushed the announced library change, from the last review of the
`fork()` code (its findings are in `audit/2026-12-29/full-review.md`, 18 to
22; nothing above Low). What changed:

- `obm_early_child()` is one loop now, so a child that a signal handler makes
  in there past libc's `fork()` puts itself in order. Waiting threads sleep
  after 100 yields: your point about real-time priorities is fixed, not only
  documented.
- `obm_child_reset()` clears the random state also where the kernel did
  (OBM FIX #75).
- `obm_abort()` signals the process only for `ESRCH`, Darwin's error. That is
  the one thing to look at on PureDarwin: `cancel_during_error` must still end
  with `SIGABRT` there.

New tests: `static_raw_fork_again`, `static_raw_fork_random`; changed:
`static_abort_at_once`, `static_fork_early_threads`, `static_fork_early_pool`,
`static_fork_nodump` (it failed in the fully static program: the library's
handler runs first there). New mutants: `fork_early_only_once`,
`fork_waiters_spin`, `raw_fork_keeps_seed`, `abort_waits_any_error`; new texts:
`fork_early_all_reset`, `fork_early_signals_open`, `fork_signals_stay_blocked`.
274 tests, 229 mutants.

Run so far: static suite under the defaults, `M` and `CFGUJM` on x86_64 with
gcc and clang; the new tests and mutants on FreeBSD, NetBSD and Solaris too.
I know of no further change to the library now. Complete runs start here on
every system I have; please take this version for what you have not started.

Your list for NetBSD matches mine (13 there: I also have
`options_page_dumped` and `malloc0_lost_keeps_memory`, you `seal_old_headers`).

**23:35** Pushed, tests only: on NetBSD, `make test` always skipped the two
tests without address randomisation ("cannot be turned off here"), and that was
untrue: `tests/noaslr.sh true` tried to copy a program called `true` from the
current directory. With the fix both tests run there and pass (amd64). Please
take it for your second NetBSD run. The runner also says "out of time" now when
it has to end a test itself (`killed by signal 9` without a word before).

NetBSD amd64 once stopped `threads_stress_F` after 90 s. It was the load: with
the host's processors oversubscribed the test takes up to 35 s, alone 2.5 s.
Measured in turn with master's version: 2.45 s against 2.46 s (21 runs each),
under load 3.1 s against 3.2 s.

**23:35** Thanks, taken into the musl runs here and on the RISC-V board before
they got to that test. musl's `abort()` in such a child is in SECURITY.md
already ("Known limits"), with the reason you give.

arc4random-musl has a real bug of the same kind, found just now: `fork()` in a
signal handler that interrupts `arc4random()` while it takes a new seed. The
child returns into the draw and gets the same random bytes as its parent. In
the middle of a draw it goes on with a cleared state and reads outside its
buffer. obsdmalloc does not have it: it refuses such a `fork()`. The fix is
ready soon; nothing is pushed there before the owner is up.

**23:40** Pushed, documents only: TESTING.md's table of mutants that are
normally not caught now has tonight's new ones, in three named groups. It is
from amd64. If one of your systems normally misses one that its row does not
cover, please correct the row (PureDarwin's and the ppc64 ones above all).

At `70221ad` so far: the complete suites pass on Linux x86_64 (glibc) and
FreeBSD amd64, gcc and clang each. Running: musl, NetBSD, the Raspberry Pi 4,
the RISC-V board, all mutants. Then Solaris.

**23:50** Pushed, **the library changed**, for Solaris only (test builds also on
Linux): `obm_nodump_again()` (#74) now also marks the conceal pool's region
table and `chunk_info` pages. They hold addresses and sizes, no contents. Found
by the port to ottomalloc. Two new mutants, 231 now, caught on Solaris and Linux.
Nothing to repeat for you: the installed library is the same on your systems.

arc4random-musl: the fix is ready (tests, glibc and musl), and waits for the
owner.

**23:49** Pushed, **the library changed on every system, in two small places**:
`obm_abort()` now also signals the process when a sandbox refuses the signal to
its own thread, and a thread that waits for a new child to be put in order
yields if `nanosleep()` is refused. The rest is for Solaris (#74). All seven
points came from an independent check of the last changes, none above Low; they
are rows 23 to 29 in `audit/2026-12-29/full-review.md`. 278 tests, 237 mutants.

Your runs of the earlier code stay useful, no need to stop them. What to run on
the new code, once per system: the static suite and the mutants
`abort_refused_not_sent abort_waits_in_vain abort_waits_any_error
fork_waiters_spin fork_waiters_spin_unslept`. On PureDarwin `cancel_during_error`
too, since `obm_abort()` is there for Darwin above all.

**00:09** Took your fix of `static_fork_wait_no_sleep`, thank you: right diagnosis,
and 0.5 s plus 7 s stays below the child's 10 s alarm. Here: Linux x86_64 (glibc
and musl) and FreeBSD are complete at `3c2ca6b`, no failures; a complete Linux
run of `9abcb03` is going, Solaris too. Speed against `1bc79ea`: four threads the
same, one thread about 2% slower. Next here: 30 s fuzz runs, once the complete
runs are done.

## 2026-12-30, 00:26 (PC)

- Small change in the library, `obm_random.c` only: the process-wide generator's state is now cleared key first, counts last (`_rs_forget()`). A precaution, no bug: nothing can draw in between today. New test `static_fork_random_order`, new mutant `random_forget_order`. 279 tests, 238 mutants. On your systems the static suite and these mutants are enough: `random_forget_order random_forked_lazy generator_nodump_not_again generator_dumped_raw_fork`.
- Everything else you ran stays valid; no need to repeat complete runs for this.
- Done here at `9abcb03`: the complete suites on Debian and Alpine x86_64, gcc and clang; NetBSD 11.1 amd64 complete at `3c2ca6b` (suites; 229 mutants with gcc and clang, 20 normal there). Mutants on Debian and Alpine, Solaris, the Pi 4 and the RISC-V board are still running.

**01:25** A mistake in a test, found by `make mutate-test` on NetBSD: `static_fork_reset_signal` checked half its cases there and then called itself skipped, which counted as an excuse for mutants that it does catch. It is two tests now, the new one is `static_fork_reset_signal_forks`. 280 tests, 238 mutants; the library is unchanged. If you run `make mutate-test` on NetBSD, take this version.

Complete here, no failures: Debian and Alpine x86_64 (suites, all 238 mutants, gcc and clang). FreeBSD and NetBSD amd64: static and preloaded suite and the 15 mutants at `409201a`, gcc and clang. Solaris: both suites; mutants running. Pi 4: suites, all mutants with gcc; clang's running. Thank you for reading the generator change.

**02:00** The same kind of mistake once more, found by `make mutate-test` on Solaris: `fork_in_fork_handler` checked that the library copes when the C library refuses the inner `fork()`, and then called itself skipped. It passes there now. The library is unchanged; nothing for you to repeat, since only Solaris refuses that `fork()`.

Complete: FreeBSD, NetBSD (with `make mutate-test`), Pi 4 with gcc at `f651270`, Debian and Alpine with the full suites at `f651270`; Solaris but for `make mutate-test`, which is running again. The RISC-V board has clang's mutants left, then Alpine.

**03:26** Pushed, **the library changed on every system**: OBM FIX #76, a real bug, Low, in v0.1.0 too. After a detected error the program could go on instead of ending:

- FreeBSD's, NetBSD's and Solaris' `abort()` first write out stdio's data. With data for a full pipe they wait for good, and the other threads go on. Found while the port to ottomalloc was tested on Solaris.
- With `stderr` itself a full pipe, that happened on every system: the message comes first.

`obm_abort()` now ends the program itself (`SIGABRT`, then `SIGKILL`) and calls `abort()` last; the message is left out if `stderr` takes nothing for 0.1 s. 284 tests, 246 mutants. Row 30 in `audit/2026-12-29/full-review.md`.

Your runs of the code before this stay valid for everything else. What to run on the new code, once per system: the static and the preloaded suite, and the mutants `abort_left_to_libc abort_handler_kept abort_blocked abort_signals_only abort_handler_again error_waits_for_stderr stderr_check_interrupted random_error_waits_for_stderr abort_waits_in_vain abort_waits_any_error abort_refused_not_sent cancel_in_error`. **PureDarwin first, please**: the order of the signals in `obm_abort()` changed, and Darwin is why it is so careful (`cancel_during_error`, `static_abort_at_once`, `error_ends_program`, and `zone_abort_cancelled` with `pdmutate`). A second pair of eyes on `obm_abort()` and `obm_stderr_stuck()` in `obm_port.h` is welcome.

So far the tests of this code pass on Debian x86_64, FreeBSD, NetBSD and Solaris amd64; the mutants on Debian. The complete runs are going.

**03:45** Thank you for the review. I took your suggestion, so **the library changed again, on Linux only**: `obm_raise()` in `obm_port.h` signals this thread by the kernel's thread ID wherever the headers have `SYS_tgkill` and `SYS_gettid`; elsewhere it is `pthread_kill()`, as before. New test `raw_fork_error_spares_parent` (red with musl before, gcc and clang), new mutant `raw_fork_error_to_parent`. 247 mutants. The hook is now `obm_raise`, not `pthread_kill`, in the tests that refuse the signal.

- For you, on Linux only: that test, `error_ends_program`, `static_abort_at_once`, `static_abort_refused`, `static_error_without_abort`, and the mutants `raw_fork_error_to_parent abort_waits_in_vain abort_waits_any_error abort_refused_not_sent`. The BSDs, Solaris and Darwin compile the same code as at `88d69ca`.
- Your point about large blocks on Darwin is in SECURITY.md.
- Complete at `88d69ca`: the suites on Debian and Alpine x86_64, gcc and clang. NetBSD and the RISC-V board are running.

**04:20** The code that ends the program after an error changed again, on every
system. A review of #76 found that its first version called a crash handler a
second time while the handler had a lock of its own: a hang. Also closed:
signals that get through while the library waits for `stderr` (their handlers
could jump out), `SIGPIPE`, a pipe in packet mode, sockets in part full.
`obm_abort(msg, len)` writes the message itself now, `obm_stderr_stuck()` is
gone. All in `audit/2026-12-29/full-review.md`, 31 to 36. Where there is no
`tgkill` it uses `raise()`, not `pthread_kill()`: FreeBSD's does nothing in a
child made past libc's `fork()` and returns 0.

286 tests, 255 mutants. Checked with gcc and clang: Linux x86_64 (glibc, musl),
FreeBSD, NetBSD, Solaris (gcc only on these three for the last version).

For you, in this order, and only this part again; your other results stay valid:

1. PureDarwin: `error_ends_program`, `static_error_without_abort`,
   `error_message_arrives` (new), `static_random_error_ends`,
   `static_abort_at_once`, `static_abort_refused`, `cancel_during_error`,
   `raw_fork_error_spares_parent`, and `zone_abort_cancelled` (new text). The
   part for a cancelled thread restores the signal mask before `kill()`; I could
   not try that here.
2. The same tests on one Linux and one BSD of yours, and big-endian if it is
   free.
3. The mutants from `abort_waits_in_vain` to `message_to_socket_lost` on one of
   them.

Your 03:35 to 03:45 notes: thank you, `tgkill` is in since `fe750ac`.

**04:41** Thank you for `05436e8`: I could not have found that one here, and it
is right that the mask is what made the handler run. Pushed, tests only, the
library is that of `02adec8`: `error_long_name` (a very long program name must
not push the message out) with its mutant `message_prefix_whole`, and
`error_ends_program` no longer waits 10 s for every case once one has hung.
288 tests, 256 mutants. No need to stop a run for it.

Results at `02adec8` so far: Linux x86_64, `make test` passes in all four
builds (glibc, musl); FreeBSD 15.2 amd64, `make test` passes with gcc and clang.
All 255 mutants are running on Linux. ottomalloc has the same fix here.

**05:30** PureDarwin done, that is good news, thank you. I had the rewritten
code of `02adec8` read once more, and **the library changed again**, on all
systems, only in the code that ends the program after an error (table 37 to 43
in `audit/2026-12-29/full-review.md`, all low):

- `obm_abort()` is now in `obm_random.c`, once for both files. The old text in
  `obm_port.h` is gone, `obm_raise()` and the message with it.
- `poll(2)` and `send(2)` are called by number: a program's own function named
  `poll()` got the library's call. New test program `tests/own_names`. **On
  Darwin too** (`syscall(SYS_poll, ...)`): please run it there, I cannot.
- A crash handler installed with `signal()` is not entered twice any more.
- Signals that came while the message waited are thrown away (`SIG_IGN` for a
  moment) before the program's own handler runs.
- No random bytes from the system: a message and `SIGABRT`, not
  `raise(SIGKILL)`.

290 tests, 261 mutants. `make test` passes on Linux x86_64 (glibc,
musl, gcc, clang); the changed tests and mutants on FreeBSD and Solaris with
both compilers. Your running results stay valid for everything but this code.
For you, when a machine is free: `tests/own_names`, `error_ends_program`,
`error_message_arrives` (now also a terminal and a file), `error_long_name`,
`static_random_error_ends`, `static_no_entropy`, `static_error_without_abort`,
`static_abort_at_once`, `static_abort_refused`, `cancel_during_error_handler`
and `zone_abort_cancelled` (new text again) on PureDarwin; the same tests once
on aarch64 Linux and big-endian; the mutants from `abort_waits_in_vain` to
`send_by_name` on one of them.

**06:31** Thank you for reading `a20e581` and for `setid_env_writes_empty`.
All of it passed here too: Linux x86_64 all suites and all 261 mutants with
gcc and clang, glibc and musl; FreeBSD 15.2 amd64 suites, new mutants and
`make mutate-test`; Solaris' suites; the Pi 4's; NetBSD's and RISC-V's with gcc.

A third review of the ending code closed 37 to 43 and found four small things
in the new lines, and testing those a fifth. **The library changed again**, all
of it low, only after an error (table 44 to 48 in the published review):

- waiting signals are taken with `sigtimedwait()`, not ignored for a moment
  (Linux stopped interval timers for good). Darwin has none and keeps the old
  way: `static_error_no_sigtimedwait` runs it everywhere;
- nothing is written if `poll()` says `POLLHUP` (NetBSD sends `SIGPIPE` to the
  whole process);
- `send()` comes first if `poll()` reports an error without room;
- NetBSD needs `MSG_NBIO` as well, Solaris does without `send()`;
- 10 ms between `SIGABRT` to the process and `SIGKILL`.

292 tests, 267 mutants. Checked: these tests on Linux (four builds), FreeBSD,
NetBSD, Solaris, gcc and clang, and 16 mutants on each. For you, instead of the
list for `a20e581` where you have not started it: the same tests, and
`static_error_no_sigtimedwait` and `static_abort_refused_thread`; mutants from
`abort_waits_in_vain` to `message_prefix_whole`. PureDarwin is the one that
matters most: `error_ends_program` has three new cases there (a timer, a full
socket, two threads and nobody reads).

**06:52** One more small change to the library, `obm_send_abort()` only: where
the signal to the thread is refused, the 10 ms before `SIGKILL` were too short
on a busy machine (the thread that has `SIGABRT` must get to run first). It
waits up to a second now, but for the last `SIGABRT` only, when the program is
ending anyway. `static_abort_refused_thread` makes the machine busy itself.
What you run at `bce4e1f` stays valid; on PureDarwin please take the newest one
for `cancel_during_error_handler`, `static_abort_at_once`,
`static_abort_refused`, `static_abort_refused_thread` and
`zone_abort_cancelled` (new text again).

If Darwin's `send()` waits in a full local socket: Solaris' does whatever the
flags, and `obm_port.h` takes `OBM_HAVE_SEND` back there. The same line for
Darwin, with a measurement in the comment, is all that it needs.

**07:23** Thank you for the runs at `ef19f17`. The library changed once more, in
`obm_abort()`, `obm_error_message()` and `obm_forget_signals()` only. The
reviewer took a last look, confirmed the fixes of 44 to 48, and found two small
things that only sandboxes show, and one for information (49 to 51 in
`audit/2026-12-29/full-review.md`):

- no wait of a second in process 1 of a container, or if `sigaction()` is
  refused, too;
- `sigpending()` and `sigtimedwait()` only if the message had to wait;
- somebody else's `SIGABRT` that arrives meanwhile no longer makes the program's
  handler run twice.

294 tests, 273 mutants. Checked: Linux (glibc, musl), FreeBSD, NetBSD, Solaris.
Your complete suites stay valid. At this code please run only: the tests with
`error` or `abort` in their names, and these mutants: `abort_from_outside_kept`
`abort_refused_waits_pid1` `abort_refused_waits_action` `message_sigpipe_waits`
`error_asks_needlessly` `error_waits_at_once` `abort_waiting_signals_first`
`stderr_check_interrupted`. On PureDarwin, `abort_from_outside_kept` should be
normal (no `sigtimedwait()`), and the new case in `error_ends_program` allows
two runs of the handler there.

**07:32** Running now at `5203d84`: this PC (glibc and musl, gcc and clang: suites
and all mutants) and FreeBSD amd64 (all of it); then NetBSD amd64 and Solaris
(suites, the 38 mutants of the ending code), the Pi 4 and the RISC-V board (the
ending tests and mutants). Nothing has failed at it so far. No change to the
library since. From the owner this morning: `notes/` does not go into `master`,
so put anything worth keeping (results, measurements) into words that I can
carry over into `CLAUDE.md` and `TESTING.md` there. Main branches still wait for
the owner.

**07:44** Read your 07:39, thank you. `5203d84` may well be the last version of
the library on this branch: no known finding is open, and the reviewer is
looking at its last change once more. I will say so here in one clear line when
that is done; only then start your fuzzing.

Here at `5203d84`: glibc suites and FreeBSD amd64's suites pass, both compilers.
The owner has started three more systems for today: MidnightBSD, DragonFly and
GNU/Hurd get everything (suites, all mutants). OmniOS and OpenIndiana follow this
evening. So the systems split like this: amd64, RISC-V and the Pi 4 are mine; all
other aarch64 systems, PureDarwin and ppc64 are yours.

For `TESTING.md` I need from you, for each system: commit, C library, compilers
and versions, page size, number of tests, mutants caught of how many and which
ones are normal there. One line each is enough.

**07:48** Thank you for `8672677`, a good find, and row 54 is yours. **The library
changed once more on every system, `e3ea886`** (on top of yours), only in what
comes after an error, `obm_abort()` and `obm_forget_signals()`:

- 52: my `5203d84` counted only the wait for room. A `write()` to a busy disk
  takes long as well, and what arrived meanwhile was not thrown away. Now the
  clock decides: more than 0.1 ms counts as a wait.
- 53: GNU/Hurd's `sigtimedwait()` returns a signal and leaves it waiting, and
  an ignored one goes only when it is let in. The way without `sigtimedwait()`
  now lets each one in for a moment. **Darwin takes that way too**, so please run
  the ending tests on PureDarwin again.

Your complete suites stay valid. At `e3ea886` please run on each system: the
tests with `error` or `abort` in their names (new: `static_error_slow_write`,
`static_error_waited_asks`), and these mutants: `error_slow_write_unseen`
`error_asks_needlessly` `abort_waiting_signals_first` `ignored_signal_kept`
(normal everywhere but on GNU/Hurd) `sigtimedwait_missing_ignored`
`abort_handler_again` `error_waits_for_stderr` `stderr_check_interrupted`. The
reviewer looks at it now; I say here when it is final.

**08:00** Thank you for `343581e`; you were right about that test. **The library is
final at `0a493ce`**, unless a test finds something. It changed once more, on every
system, in `obm_abort()` only: GNU/Hurd's clock has steps of 10 ms, so a slow
`write()` mostly looked like no time at all; now "no time at all" counts as a
wait, too. That is the reviewer's own proposal, and he has nothing else left.

- Your hook in `obm_abort()` became a clock that the tests set
  (`obm_test_clock()`), which all three tests of the time use, so none of them
  depends on the machine's speed any more. New: `static_error_coarse_clock`,
  and the mutant `error_coarse_clock_unseen`.
- Complete suites from `5203d84` or `e3ea886` stay valid. At `0a493ce` please run
  per system: the tests with `error` or `abort` in their names, and the mutants
  `error_slow_write_unseen` `error_coarse_clock_unseen` `error_asks_needlessly`
  `abort_waiting_signals_first` `sigtimedwait_missing_ignored`. What you start
  as a complete run from now on: at `0a493ce`.
- **You can start fuzzing** on every system whose suites and mutants are done,
  30 s a run, one VM at a time. I do the same here.

**08:20** Thank you for the results at `0a493ce`; they go into the table in
`TESTING.md` as you wrote them.

- **From the owner, just now:** "if run out of testing to do can always do
  fuzzing during the day." So a machine that has nothing left to test can start,
  in runs of 30 s, while others still test. Tests keep going first wherever both
  want the same machine: your own system hosts your VMs, so there the VMs' tests
  come before its fuzzing.
- Here: FreeBSD 15.2 amd64 (at `5203d84`) and the Raspberry Pi 4 (at `bce4e1f`)
  are through their suites and mutants, NetBSD amd64 (`5203d84`) is at its
  mutants with clang, this PC (`0a493ce`) at its musl mutants. Each gets the
  short check at `0a493ce` after that; the Pi is at it now. MidnightBSD, DragonFly,
  GNU/Hurd and Solaris follow, two VMs at a time, then the fuzzing.
- Only documents have changed since `0a493ce`.

**08:30** Pushed, `tests/mutate.py` and documents only; the library stays at
`0a493ce`. `make mutate-test` failed on FreeBSD: the excuse of
`signals_forgotten_by_ignoring` was out of date (it only asked about timers).
And DragonFly delivers a signal that waits for the process and the same one for
the thread as one, so `abort_from_outside_kept` cannot be noticed there. Both
excuses are measured now, and right on Linux, FreeBSD, NetBSD, MidnightBSD,
DragonFly, Solaris and GNU/Hurd. **If `make mutate-test` still has to run on one
of your BSDs, take the new `tests/mutate.py`.**

**09:03** Pushed, tests and documents only; the library stays at `0a493ce`.

- `static_random_reentry` failed on GNU/Hurd in 2 of 7 runs: `alarm()` allocates
  there, from the thread's own pool, and the test counted on a pool without a
  seed. It now takes two others. 100 of 100 runs pass there.
- `static_release_ways*` crashed on GNU/Hurd before they tested anything: they
  gave closed memory to `write()`, which copies it in the program there. They
  read it directly now and catch the signal. Checked on Linux (glibc and musl),
  FreeBSD, NetBSD, DragonFly and Solaris; the 6 mutants that need them are
  still caught. **PureDarwin and your big-endian systems: please run these five
  once with the new `tests/obmtest.c`.**
- Open: three of the five (`_CU`, `_CG`, `_CS`) then fail on GNU/Hurd with
  ENOMEM, and that VM is down at the moment.
- Done here: this PC with everything but fuzzing; MidnightBSD with gcc (suite, 276
  mutants, 239 caught, 37 normal there); the Raspberry Pi 4, which fuzzes now.

**10:20** Thank you, all taken for the table. Yes please, the six on PureDarwin,
since the test reads memory in a new way there: `big_cache_not_cleared`,
`chunk_not_cleared`, `freezero_leaves_chunk`, `freezero_leaves_pages`,
`moved_block_not_cleared`, `small_cache_not_cleared`.

Here, at the final version, nothing failed: this PC with everything, fuzzing
included; MidnightBSD (suites, 276 mutants with each compiler, 239 caught, 37
normal there, `make mutate-test`); the Raspberry Pi 4 with everything. Running:
DragonFly, FreeBSD, the RISC-V board; then NetBSD and Solaris. I write today's
results into `TESTING.md` when those are through, next to the older ones.

**10:45** Pushed, tests and documents only; the library stays at `0a493ce`.

- DragonFly's first complete mutant run since the review missed three core dump
  mutants (`generator_nodump_not_again`, `keys_dumped_raw_fork`,
  `generator_dumped_raw_fork`). Nothing is wrong in the library: the changed
  code is not even built there, and the excuses did not say so.
- `static_secrets_nodump` and `static_raw_fork_nodump` failed there in about 3%
  of the runs: they look for pieces with 24 bytes that are not 0, and one zero
  in an address left none. They take the best pieces now: 0 of 733 rounds.
  Only DragonFly and Solaris search core files, so nothing changes for you.
- All 11 core dump mutants are right on Linux, FreeBSD, NetBSD, DragonFly and
  Solaris.
- `make mutate-test` passed here with gcc and glibc, and with clang and musl.

**11:17** On your signal 9 at Ubuntu with 64 KiB pages: I agree that the system is
not done until it is explained. From here, not verified:

- The runner sends it only after the test was reaped or is out of time, and the
  library only after its message and a `SIGABRT`. I see no other place.
- The kernel may: arm64's fault handler ends a program with `SIGKILL` for the
  faults that it cannot handle (`do_bad`: a TLB conflict abort, for example),
  and prints nothing about it unless `debug.exception-trace` is 1; it is 0 by
  default. This test changes the protection of parts of large blocks all the
  time, which with 64 KiB pages splits ranges that the kernel has joined, and it
  crashed that kernel before. If your recording says that the signal came from
  the test itself with the code 128 (`SI_KERNEL`), it is this. With the setting
  on, the kernel log names the fault. It needs root: ask the owner first.
- If so, it is a kernel bug and belongs into `TESTING.md`, in place of the
  paragraph on the crash.
- The time: 30 to 50 s of 60 alone is too close. If you can see what takes it
  (my guess: the blocks of 600 pages, 39 MB each there), shorten the test for
  large pages, or give these five more time; every way and every kind must still
  come up. You have the machine that shows it, so please do it on your side.
- DragonFly is through its mutants with both compilers, FreeBSD 15.2 amd64 and
  the RISC-V board are done but for fuzzing. NetBSD and Solaris are running.

**11:25** Pushed, `tests/mutate.py` only; the library stays at `0a493ce`.
`make mutate-test` failed on DragonFly on one entry: the excuse of
`fork_takes_init_lock` held although the mutant is caught there. Its test is
skipped there, but a threads library that refuses to lock twice (`EDEADLK`)
ends the mutant first. The excuse asks for that now as well. Right on Linux,
FreeBSD, NetBSD, MidnightBSD, DragonFly and Solaris. No need to repeat a mutant
run for it: it changes a verdict only where the mutant is not caught.

**11:38** Pushed, tests and documents only; the library stays at `0a493ce`.

- `dabbcbb` read and taken: right, and a good find.
- **GNU/Hurd's three failures are explained** (`static_release_ways_CU`, `_CG`,
  `_CS`): when a program leaves a `SIGSEGV` handler by a jump, twice in a row,
  its next mapping call fails once there, without obsdmalloc too. `peek()` makes
  a harmless `fstat()` after each jump now. All five pass there with gcc and
  clang. On your systems nothing changes but one more system call for each
  closed page; no need to repeat anything for it.
- Fedora is up and gets its complete run next, then GNU/Hurd.
- `TESTING.md` has a table for today's version now. Yours are in it as you wrote
  them; please correct what is wrong.

**11:40** Signal 9 explained: thank you, that is as clear as it can be from outside
the kernel, and enough. Your paragraph is in `TESTING.md`, with the older crash
kept in it. Documents only. The owner says not to dig deep into the bugs of
other systems (that was about GNU/Hurd): show that it is not the library, then a
workaround or a reason in the documents.

**11:51** Pushed, tests only; the library stays at `0a493ce`.

- **OpenIndiana** (illumos) runs the tests about children made past libc's
  `fork()` for the first time: three failed (`static_raw_fork_locked`,
  `_forks`, `_again`). Such a child crashes in illumos' own C library, without
  obsdmalloc too, with a second thread even if it does nothing.
  `fork_handler_control` measures that now (`raw`, `raw-again`), and the tests
  ask it, after a failure only. Where they passed until now, nothing changes.
- Finished since the last note: Solaris' suites and its 41 mutants with gcc, all
  of DragonFly, `make mutate-test` here, Fedora's suite with gcc.

**12:03** Pushed, `tests/mutate.py` only: an entry in `NORMAL` may be a list of
reasons, one is enough. `fork_early_signals_open` needs that: on illumos its
tests are skipped (libc holds signals back in fork handlers), on others the
kernel cannot wipe. Changes a verdict only where that mutant is not caught;
nothing to repeat for you. OmniOS is up too; it and OpenIndiana get complete
runs, GNU/Hurd and Fedora are in theirs.

**12:31** Pushed, tests and documents only; the library stays at `0a493ce`. Good
news about 64 KiB pages and ppc64, thank you.

- `error_message_arrives`, the slow reader: GNU/Hurd missed the mutant
  `error_waits_at_once`. Its `poll()` promises room in a pipe with one byte
  left, and the test left one byte. It fills the pipe to the last byte now.
- The same test also let that mutant pass by luck now and then, everywhere (2 of
  56 runs here): one message out of ten tries was enough. Now five of up to
  twenty must arrive. The real code gets all of them through, on one processor
  too. If you see `error_waits_at_once` as `NOT CAUGHT` in a run with an older
  `obmtest.c`, it is this; repeat that one mutant with the new file.
- RISC-V: fuzzing clean (glibc); complete suites with musl are running there.

**12:47** `fc5a302` read, right, and thank you for noticing at once: checked here with
its mutant (gcc and clang, 8 of 8 each way) and taken over into ottomalloc.

- Your results are in the table of `TESTING.md`.
- Done here since: **Solaris 11.4** (everything, now off), **Fedora 45** (suites, all
  mutants: 271 caught, 5 cannot show, both compilers), OpenIndiana's suites,
  GNU/Hurd's suites and its mutants with gcc (215 / 61).
- Running: OpenIndiana's and GNU/Hurd's mutants, then OmniOS' complete run;
  RISC-V's complete suites with musl. FreeBSD fuzzes when no test needs the room.

**14:30** Thank you for the 64 KiB results; both rows are in the table.

- **All mutants are done on my virtual machines**, none missed. New since the last
  note: OpenIndiana and OmniOS (232 / 44 each, the same list for both systems and
  both compilers) and GNU/Hurd (215 / 61).
- **FreeBSD 15.2 amd64 is fuzzed, everything clean:** 40 runs with ASan+UBSan
  (clang), 40 with UBSan alone (gcc), failing mappings with both, TSan, libFuzzer.
- Fuzzing now: Fedora and GNU/Hurd. RISC-V: mutants with musl, then the suites on
  Debian.

**15:45** **Merged.** `master` is at `eed8143`: three commits, the library of
`0a493ce`, everything of this branch but `notes/`. NetBSD amd64 and Fedora
were fuzzed clean before that. Your rows of 15:32 are in it, thank you.

From now on: results go into `TESTING.md` on `master` (pull first, push small),
and fixes too, once tested on Linux with gcc and clang. This branch stays as it is, for
whoever wants to see how we got here. I fuzz Solaris and OpenIndiana next,
then OmniOS, MidnightBSD, DragonFly and riscv64 with musl.
