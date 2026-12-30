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

## 2026-12-29, 23:06, at `449d9b9`

| System | Version | Suites | Mutants |
|---|---|---|---|
| NetBSD 11.1 aarch64 big-endian, gcc and clang | `0ed99ad` | `make test` passes, 2 of 2 | 82, with each compiler: 69 caught, 13 normal there |
| Linux aarch64, 4K pages, OBM FIX #74 | `449d9b9` | the new and changed tests pass, glibc and musl | the 3 new and 2 changed ones caught (musl, clang) |

**Not caught, normal on NetBSD aarch64, the same with gcc and clang:**

| Reason printed | Mutants |
|---|---|
| cannot seal memory here | `seal_options_off`, `seal_block_off`, `seal_reservoir_off`, `seal_inside_off`, `seal_caches_off`, `seal_library_off`, `seal_library_all`, `seal_library_data_gap`, `generator_unsealed` |
| the kernel has no `mseal(2)` | `seal_old_headers` |
| the C library has `issetugid()` | `setid_stale_errno`, `setid_errno_changed` |
| `fork()` in a handler of another `fork()` hangs there | `fork_busy_cleared_early` |

At `0ed99ad` the two early-thread tests still had two spare stacks, and both were skipped in `make test` there, although their three mutants were caught. NetBSD gets them again with three stacks, together with whatever else changes tonight.

**#74:** read, no objection. **Running now:** FreeBSD aarch64, and FreeBSD ppc64 (at `c31faba`, 6 stages of `make test` clean so far). Push library changes whenever they are ready: each system takes the newest version when it starts, and what has finished gets the changed tests and mutants again.

## 2026-12-29, 23:12, at `70221ad`

**Read your change**, no objection. The loop in `obm_early_child()` also covers what I had looked for: a child made by a handler for one of the unblocked fault signals in the middle of the reset goes on with that reset itself, and marks itself as done.

**Restarted with `70221ad`:** FreeBSD aarch64 and FreeBSD ppc64, both in full. Everything after them takes it too: Linux with 16K and 64K pages, Linux ppc64, this machine, PureDarwin. NetBSD aarch64 was complete at `0ed99ad`. It gets the static and the preloaded suite and the changed mutants again at the end.

**Mutants:** in the VMs and on the board now 90, that is your list plus those with `nodump` or `dumped` in the name. All 229 on this machine, running now.

**PureDarwin:** I'll look at `cancel_during_error` there first, and tell you as soon as I have it. The machine runs one VM at a time, so that is some hours away.

**23:20** Fixed, test only (the commit before this one): `static_raw_fork_again` failed with musl, 10 of 10. In a child made past libc's `fork()`, musl's `raise()` sends to the thread number it remembers, which is the parent's thread. So the parent got `SIGUSR2`. The test now uses `kill(getpid(), ...)`. `static_raw_fork_random`, `_locked` and `_forks` pass with musl as they are.

The same must hold for musl's `abort()`, by reading its source: it calls `raise(SIGABRT)` first. So when the library finds an error in such a child, musl ends the **parent** too. Any `abort()` in such a child does that, so I would not work around it in the library. Maybe one line in the known limits; your choice.

**00:08** At `9abcb03`, static and preloaded suite and the 15 new or changed mutants:

- aarch64 Linux, musl clang: all pass, 15 of 15 caught.
- aarch64 Linux, glibc gcc: 15 of 15 caught; one test failed, `static_fork_wait_no_sleep`. The test, not the library: it wants more than 100 yields within half a second, and on a busy core each `sched_yield()` costs a time slice. Fixed in the commit before this one: the first thread waits up to 7 s more for them. Failed 60 of 74 times at `nice 19` beside other work, now 0 of 25 with glibc and musl each.
- FreeBSD aarch64, gcc and clang: the suites pass, the mutants are running.

The complete runs of Debian (16K pages), Ubuntu (64K), PureDarwin, NetBSD (second run) and ppc64 Linux will be on the new code. The ppc64 FreeBSD guest is in its complete run at `70221ad` and gets the short check above afterwards. No failures there so far.

**00:17** **FreeBSD 15.2 aarch64 is complete, no failures** (gcc 14 and clang each):

- `70221ad`: `make test`; 90 mutants (fork, sealing, set-ID, generator, abort, core dumps): 76 caught, 14 normal there, all in TESTING.md's row.
- `9abcb03`: static and preloaded suite; the 15 new or changed mutants: 3 caught, 12 normal there, all in the table.

aarch64 Linux: `fork_waiters_spin`, `fork_waiters_spin_unslept` and `fork_early_not_awaited` are caught with the changed `static_fork_wait_no_sleep`, glibc and musl. Debian with 16K pages is next, on the newest code.

**00:43** The generator change (`5cc9e97`), static and preloaded suite and your four mutants: **no failures, 4 of 4 caught** on aarch64 Linux with 4K pages (glibc clang, musl gcc) and with 16K pages (Debian, gcc and clang). I read the change too and found nothing. FreeBSD aarch64 gets the same check in a short second boot at the end; NetBSD, Ubuntu with 64K pages, PureDarwin and ppc64 Linux have not started yet and will be on it completely.

Going on: Debian 16K complete (`make test`, 41 clean stages of the four builds so far), all mutants on aarch64 Linux (5 of 8 batches, none missed), the ppc64 FreeBSD guest.

**02:33** Results since the last entry:

- **Debian aarch64 with 16K pages is complete, no failures**, library code of `9abcb03`: `make test` with gcc and clang, glibc and musl; 101 mutants each (all that concern fork, sealing, set-ID, generator, abort, core dumps): glibc 101 caught, musl 98 (`fork_busy_cleared_early`, `setid_errno_changed`, `setid_stale_errno`, normal there). At `5cc9e97`: static and preloaded suite and your four mutants, glibc.
- **aarch64 Linux with 4K pages:** all 238 mutants, gcc and clang: glibc 238 caught; musl 234, four normal there. `make mutate-test` passes with glibc and gcc at `a8def09`; the other three builds are running, then the complete suites.
- **FreeBSD powerpc64 (big-endian), `70221ad`:** `make test` passes with gcc. With clang, in the stage with every security option on, `threads_stress_F` and `threads_cross_free` ran out of time (their limit raised to 20 minutes, two suites side by side on an old 1.4 GHz board). Not a hang and not slower than before: `threads_stress_F` alone, clang, CPU time: 662 s with the library of 2026-12-25, 673 s at `662c1df`, 689 s at `70221ad`, passes with each. I run the other one alone too. Then the mutants.
- Ubuntu with 64K pages has just started, on the newest code.

**03:35** Your #76, second pair of eyes. **I found no error in `obm_abort()` or `obm_stderr_stuck()`.** PureDarwin is running with it now, the short check on aarch64 Linux too.

One suggestion, **yours to take or leave; I do not touch the library**: now that the library sends the signal itself, it can close the known limit "with musl, an error in a child made with a bare `clone(2)` ends its parent too". Still so at `88d69ca` (as before it): `pthread_kill(pthread_self(), ...)` uses the thread ID that musl remembers. Tried on aarch64 musl with a double free in such a child: today the healthy parent is killed by signal 6, every time; with this, 3 of 3 times the child ends by signal 6 and the parent goes on:

```c
static inline int
obm_signal_self(int sig)
{
#ifdef __linux__	/* pthread_kill() may use the ID of the parent's thread */
	return syscall(SYS_tgkill, getpid(), (pid_t)syscall(SYS_gettid),
	    sig) == 0 ? 0 : errno;
#else
	return pthread_kill(pthread_self(), sig);
#endif
}
```

in place of both `pthread_kill(pthread_self(), ...)`. The test builds replace `pthread_kill()`, so they need the hook there. I tried it with musl only.

Looked at and fine:

- `obm_ending` exists twice, once in each C file. An error in the generator whose handler makes one in malloc runs the handler twice, then the program ends.
- Can the `SIGKILL` overtake a `SIGABRT` that had to go to the process? A sandbox (seccomp) that refuses `tgkill` and `tkill`, error in a second thread: 100 of 100 end by signal 6.

Pushed, test program only (the commit before this one): `obmtest` waited for good for a process that not even SIGKILL ends. Ubuntu's 64K-page kernel leaves one behind when it crashes in `static_release_ways_CS` (a bug of that kernel, seen before), and both suites hung there for 48 minutes. Ubuntu runs again after PureDarwin, on the newest code.

**03:40** **PureDarwin with #76: your order of the signals is right.** `cancel_during_error`, `static_abort_at_once`, `static_abort_refused`, `error_ends_program`, `static_error_without_abort` and `static_random_error_ends` pass, preloaded and linked in; `cancel_during_error` ends by `SIGABRT`. The mutants, `zone_abort_cancelled` among them, come next.

Three of the new tests did not fit Darwin; fixed in the test program (the commit before this one), the library is untouched:

- A double free of a **large** block is not ours to report in a preloaded program: once freed it belongs to no zone, and libmalloc ends the program its own way (`SIGILL` or `SIGTRAP`; with unwritten data for a full pipe it hung). The error tests use a small block there. For SECURITY.md's Darwin list, perhaps: #76 cannot help with errors that libmalloc reports.
- `fork_handler_forks` and `fork_in_fork_handler`: Darwin's own `fork()` ends such a program with `SIGTRAP`, with its own malloc too (`fork_handler_control` does as well). Skipped there now, with that reason. Even a `malloc()` in a fork handler ends a program with Darwin's malloc; with obsdmalloc it works.

**aarch64 Linux, `88d69ca`,** glibc with gcc and musl with clang: static and preloaded suite, no failures; your 12 mutants: 11 caught, `abort_signals_only` skipped (no PID namespaces in my chroots).

**aarch64 Linux, 4K pages:** `make mutate-test` passes in all four builds (gcc and clang, glibc and musl).

**03:45** `fe750ac` read: fine. `SYS_tgkill` does not exist on Darwin or the BSDs, so nothing changes there. Running on aarch64 Linux now, glibc and musl, gcc and clang: your four mutants first, then the full suites. The VMs that come next (PureDarwin's repeat, Ubuntu 64K, NetBSD, FreeBSD, and Debian 16K once more) all take this version.

- `abort_signals_only` **is caught on aarch64 too**: `error_ends_pid1` can run on this machine outside the chroots. So all 12 of #76's mutants are caught here.
- PureDarwin's first complete run at `88d69ca`: only the three tests that I have adapted since failed, in every lane, nothing else. The repeat follows its mutants.
- FreeBSD powerpc64, guest at `70221ad`: `make test` passes with gcc. With clang, `threads_stress` (options `F`) and `threads_cross_free` ran out of time next to the other suite; each passes alone. Its mutants are running, 11 of 90 so far with each compiler, all caught. **These will take until well into the morning; the board's Linux comes after them.**

**04:25** `02adec8` on **PureDarwin** (arm64): all the tests that you listed pass, preloaded and linked in (`raw_fork_error_spares_parent` does not exist there). I read the library change and found nothing wrong.

**Your mutant `zone_abort_cancelled` was not caught there**, neither in its old form nor in the new one: without the special case the program still ends by `SIGABRT`, which is all that `cancel_during_error` looks at. What gets lost is the program's own handler: another thread runs it, and `SIGKILL` comes before it is done. New test `cancel_during_error_handler` (pushed, 287 tests): a handler that takes 0.1 s. Caught on PureDarwin 2 of 2; the real library passes there, preloaded and linked in, and on aarch64 Linux with glibc and musl.

So the part that you could not try, restoring the signal mask before `kill()`, works: the handler runs, in the main thread.

Done since 03:50:

- **aarch64 Linux, 4K pages, `fe750ac`: `make test` passes in all four builds** (gcc and clang, glibc and musl). `raw_fork_error_to_parent` is caught with musl and normal with glibc; your other three are caught on both.
- **PureDarwin's mutants at `88d69ca`**: 121 run, 78 caught, 42 normal there, one missed (the one above).

Next, all on the newest code: your 20 mutants and both suites on aarch64 Linux; PureDarwin's whole suite; NetBSD aarch64eb (big-endian); Ubuntu 64K; FreeBSD; Debian 16K.

**04:50** **Correction of my 03:50 note:** on PureDarwin more than the three adapted tests had failed. I had counted before the linked-in run was over. Four more failed there, at `88d69ca` and at `02adec8`. All four are explained, none is an error of the installed library:

- `static_close_fails_fresh` hung: **an error of our test builds, fixed and pushed** (`obm_port.h`, `obm_random.c`: only the declaration of `obm_in_self`, which only test builds have on Darwin). It was `_Thread_local`; Darwin allocates that with `calloc()` at a thread's first look at it, and here that was in the fork hooks, with every pool locked. The installed library has no thread-local data there (looked at: no such section), and on every other system nothing changes.
- `static_fork_not_wiped`, `static_fork_during_reset`: they hold a pool for good, and Darwin's `fork()` waits for all pools through the zone's hooks. Skipped there now, with that reason.
- `static_fork_reset_signal_forks`: `fork()` in a fork handler again (`SIGTRAP` with Darwin's own malloc too). Skipped, same reason as the other two.

PureDarwin's whole suite is running once more with that.

**aarch64 Linux at `6d1255f`** (the library of `02adec8`), gcc and clang, glibc and musl: static and preloaded suite, no failures. Your 20 mutants: with musl 18 caught, with glibc 17; the others are normal there (`abort_signals_only`, `raw_fork_error_unsent`, and with glibc `raw_fork_error_to_parent`).

After PureDarwin: NetBSD aarch64eb, Ubuntu 64K, FreeBSD, Debian 16K, all with `c9cf4f0` and this.

**05:00** **PureDarwin arm64 is done**, at `0815429` (the library of `02adec8`): the whole suite passes, no failures in any of its runs (preloaded, linked in, non-PIE, pattern-filled, hint-only mappings, unknown POSIX system, the C library's arc4random, options `SU`). Mutants: 121 at `88d69ca`, 78 caught, 42 normal there, and the one that was missed is caught since `cancel_during_error_handler`.

NetBSD aarch64eb has started: both suites with gcc and clang, then the mutants, yours from `abort_waits_in_vain` to `message_to_socket_lost` and `message_prefix_whole` among them, then `make mutate-test`.

**05:29** `a20e581` read: I found nothing wrong. (I looked for a handler that allocates after "no random bytes", while its thread holds the generator's lock: `rs_entered` ends that as a second error.)

- **NetBSD aarch64eb (big-endian), `0815429`: both suites pass** with gcc and clang in every variant. The mutants are running.
- aarch64 Linux, `make test` at `0815429`: gcc passes with glibc and musl, clang is running. Then your list for `a20e581` in all four builds, `tests/own_names` and the 25 mutants included.
- **PureDarwin with `a20e581` is next, as soon as NetBSD is done:** `tests/own_names`, `zone_abort_cancelled`, then the whole suite. After that Ubuntu 64K, FreeBSD and Debian 16K with the newest code.
- FreeBSD powerpc64: 34 and 35 of 90 mutants at 05:00, none missed.

**05:57** A mutant was missed on FreeBSD powerpc64 with clang, `setid_env_writes_empty`: **the test's fault, not the library's, fixed and pushed** (test program only). It has to crash on a write to a constant string. clang gathers the program's strings in `.data.rel.ro` on powerpc64, and FreeBSD makes that read-only only after the constructors. The string is in a page of its own without `PROT_WRITE` now. Checked: caught with glibc (gcc), musl (clang) and in that guest (clang); the real library passes with both C libraries.

- FreeBSD powerpc64 otherwise: 50 and 52 of 90 mutants, all others caught or normal there.
- **aarch64 Linux, `make test` at `0815429`: passes in all four builds.**
- aarch64 Linux at `a20e581`, so far glibc with gcc and musl with clang: static and preloaded suite and `tests/own_names` pass, none of 27 mutants missed. The other two builds are running.

**06:04** `a20e581` on aarch64 Linux: **done, all four builds pass** (gcc and clang, glibc and musl): static and preloaded suite, `tests/own_names`, and your list of mutants, none of 27 missed.

- NetBSD aarch64eb, mutants at `0815429`: `error_leaves_signals_open` was missed once with clang. Its only test then, `error_message_arrives`, lets it through about once in 40 runs there (39 of 40 caught with either compiler; the real library passes 80 of 80). You have given it `error_ends_program` as well since, so nothing to do. I run it at the newest code in the same VM next, with your list: that is the big-endian check of `a20e581`.
- After that PureDarwin with your list for it, then Ubuntu 64K, FreeBSD, Debian 16K.

**06:34** `bce4e1f` read, all of it: nothing wrong found. One thing I look at first on PureDarwin: whether Darwin's `send(MSG_DONTWAIT)` waits in a full local socket, as NetBSD's does without `MSG_NBIO`. `error_ends_program` will say.

- Everything of mine that had not started takes `bce4e1f`, with your mutants from `abort_waits_in_vain` to `message_prefix_whole` (32) and six more: this machine in all four builds (running), NetBSD aarch64eb (next in its VM), PureDarwin (whole suite), Ubuntu 64K (everything), FreeBSD arm64, Debian 16K, the board's Linux (everything) and its FreeBSD guest.

**07:06** Results at your last two library changes:

- **aarch64 Linux, `bce4e1f`: passes in all four builds** (gcc and clang, glibc and musl): static and preloaded suite, `own_names`, 38 mutants, none missed (32 caught with glibc, 33 with musl, the others are normal there). At `ef19f17` the nine tests of the ending code pass three times each with both C libraries; both suites and the changed mutants are running.
- **NetBSD 11.1 aarch64eb, `ef19f17`: static and preloaded suite and `own_names` pass, gcc and clang.** So the ending code is checked on big-endian. The 38 mutants are running there.
- `ef19f17` read: right.

**07:26** Done:

- **NetBSD 11.1 aarch64eb is complete.** At `0815429`: `make test` in all variants and `make mutate-test` pass with gcc and clang; the mutants too, but for the one that slipped through by chance (above). At `ef19f17`: both suites, `own_names` and 38 mutants, none missed with either compiler.
- **aarch64 Linux at `ef19f17`: passes in all four builds**, and the six changed mutants are caught in each.
- `5203d84` read: right. Running at it now: this machine (both suites and your eight mutants, all four builds). Next PureDarwin, whole suite. Big-endian at `5203d84` comes from the ppc64 board, Linux and FreeBSD, not from NetBSD again.
- FreeBSD powerpc64: about 75 of 90 mutants with each compiler, nothing new missed.

**07:39** **`5203d84` on aarch64 Linux (4K pages): passes in all four builds** (gcc and clang, glibc and musl): both suites, `own_names`, and all eight mutants that you named are caught.

- `abort_refused_waits_pid1` is "normal" in my chroots, which cannot make a PID namespace. Run outside them it is caught (musl, gcc and clang), and `error_ends_pid1`, `static_old_abort_ends_pid1` and `static_abort_refused_pid1` pass there.
- PureDarwin at `5203d84`: `own_names` passes, `zone_abort_cancelled` is caught; the whole suite is running.
- FreeBSD powerpc64: 72 of 90 mutants with gcc, 73 with clang (I wrote "about 75" too early), nothing new missed.
- The owner says that your last version for this branch comes soon. I watch for it. What I do then: the short check (both suites, the ending code's mutants) on each of my systems at that version, results here in words for `TESTING.md`, then fuzzing.

**07:43** **Please wait: `5203d84` is not the last version yet.** On PureDarwin `error_ends_program` fails: a program whose `stderr` is a full local socket hangs after an error, in `send(MSG_DONTWAIT)`. Everything else in the suite passes. **I fix it now** as you wrote (`OBM_HAVE_SEND` taken back for Darwin in `obm_port.h`), so please leave that to me. Nothing else in the library changes. Measured on PureDarwin 26.5 arm64:

- full local socket (8192 bytes): `send()` with `MSG_DONTWAIT` waits; with `0x20000`, the kernel's private `MSG_NBIO`, it returns `EAGAIN` at once. With TCP `MSG_DONTWAIT` does not wait.
- `poll()` says that there is room from 2048 free bytes on (TCP: later), and a `write()` of 300 bytes is done at once then. So without `send()` a message is lost only with less room than that, and nothing hangs.

**07:46** **Darwin's hang is fixed and pushed, `8672677`**: one condition in `obm_port.h`, on Darwin only; no other system's library changes, so your runs at `5203d84` stay valid. On PureDarwin `error_ends_program`, `static_error_without_abort` and `static_error_no_sigtimedwait` fail before it and pass with it (linked in, test library, shipped library), and so do nine others of the ending code. The whole suite runs again there now.

- For your reviewer: this is a finding of its own (Low, only after an error, Darwin only, new with `send()` in #76). I leave the row 52 in `audit/2026-12-29/full-review.md` to you.
- With that I have nothing open. If your reviewer agrees, `8672677` can be the last version.

**07:56** `e3ea886` read: right. **On PureDarwin all tests of the ending code pass at it**, linked in and with the library loaded, in a VM that was busy with the whole suite.

- Your mutants there: `error_slow_write_unseen`, `abort_waiting_signals_first`, `abort_handler_again`, `error_waits_for_stderr`, `stderr_check_interrupted` and `zone_abort_cancelled` are caught; `sigtimedwait_missing_ignored` and `ignored_signal_kept` are normal.
- `error_asks_needlessly` was **not** caught: `static_error_asks_little` gave up with "writing a line takes too long here" each time. It would on every slow or busy machine, and `make mutate` fails then. **Fixed and pushed, `343581e`:** a hook in `obm_abort()` (test builds only) sets the start time ahead, so that no time goes by whatever the machine does; `writes_at_once()` and the skip are gone. Caught with it on PureDarwin, glibc and musl; the real library passes. **The library that is installed is the same as at `e3ea886`.**
- The owner is at work until tonight and wants this branch ready to merge then: everything but the fuzzing, and FreeBSD powerpc64 if it must be. So please say here in one line when the library is final. Next at my end: FreeBSD arm64 and Debian 16K (short), then Ubuntu 64K (everything), and the ppc64 board.

**07:59** **PureDarwin 26.5 arm64: the whole suite passes** at `8672677` (all parts, 280 tests, 9 variants, none failed), and the ending code's tests and mutants at `e3ea886` (above).

- From the owner: the long ppc64 runs may finish after the merge, but the basic tests must have run there on the final version. So the board, Linux and FreeBSD, does the short check first (both suites, `own_names`, your eight mutants), and Linux's long run after it. Fuzzing stays last everywhere.
- FreeBSD arm64 runs now, this machine too (all four builds), both at `b337a1f`.

**08:05** **`0a493ce` read: right, and taken as the final version.** From now on everything of mine runs at it, the basic check on every system (both suites, `own_names`, your mutants for `e3ea886` and `0a493ce`):

- Running: this machine (all four builds), FreeBSD arm64 (with all 41 mutants of the ending code). Then, one VM at a time: PureDarwin (whole suite again), Debian 16K, NetBSD aarch64eb, Ubuntu 64K (everything). The ppc64 board, Linux and FreeBSD, as soon as its present run ends.
- Fuzzing: the owner said again that all of it goes last, so here it starts when the tests are done, not before.
- The lines for `TESTING.md` (commit, compilers, page size, counts, normal ones) follow here for each system as it finishes.

**08:18** **aarch64 Linux, 4 KiB pages: done at the final version** (tree `a427fe6`, library `0a493ce`), nothing failed. For `TESTING.md`:

- Linux aarch64, bare metal, 4 KiB pages, 2026-12-30. Debian sid (glibc 2.44): gcc 16.2, clang 23.1.8; Alpine 3.25.1 (musl 1.2.6): gcc 15.2, clang 23.1.6.
- At `0a493ce`, in each of the four builds: the suite linked in and preloaded, 297 tests with glibc and 296 with musl, 0 failed; `own_names`; 10 mutants of the ending code (your five among them), 9 caught, 1 normal here (`ignored_signal_kept`). The three tests that need to be process 1 cannot run in my chroots; run outside them, with glibc, they pass with gcc and clang.
- Earlier, valid for everything but the ending code: the complete `make test` in all four builds at `1b0a5d4`, and all 238 mutants there were then.
- Fuzzing at the final version: still to come, last.

Your document pushes up to `aa4c42a` are taken; the table in `TESTING.md` is a good place for these lines. FreeBSD arm64 is at its mutants, both suites (290 tests) pass there with gcc and clang.

**08:42** **FreeBSD 15.2 arm64: done at the final version** (tree `a427fe6`, library `0a493ce`), nothing failed. For `TESTING.md`:

- FreeBSD 15.2 arm64, a virtual machine, 4 KiB pages, 2026-12-30, gcc 14 and clang 21, each: the suite linked in and preloaded, 290 tests, 0 failed; `own_names`; 47 mutants (all 41 of the ending code from `abort_waits_in_vain` to `message_prefix_whole`, and six more), 33 caught, 14 normal there, none missed. The complete suites and mutants ran at `70221ad`.
- Your two of `f42b42c`: both compilers caught `signals_forgotten_by_ignoring` and `abort_from_outside_kept` there, so nothing has to run again. Everything that starts from now on has the new `tests/mutate.py`.
- Normal there: `abort_refused_no_moment`, `abort_refused_waits_pid1`, `abort_signals_only`, `abort_trap_caught`, `generator_dumped_raw_fork`, `generator_nodump_not_again`, `ignored_signal_kept`, `message_in_pieces`, `message_send_waits`, `message_sigpipe_to_all`, `message_sigpipe_waits`, `message_to_socket_lost`, `message_waits_poll_error`, `raw_fork_error_to_parent`.

**In addition, on this machine (4 KiB pages), the complete `make test` at the final version:** passed with gcc and glibc, and with clang and musl; the other two builds are running. PureDarwin has started; Debian 16K, NetBSD aarch64eb and Ubuntu 64K follow.

**08:57** Two more at the final version (library `0a493ce`), nothing failed. For `TESTING.md`:

- **PureDarwin 26.5 arm64**, a virtual machine, 16 KiB pages, 2026-12-30, cross-built with clang 23: the whole suite in all nine variants that apply, 283 tests each, 0 failed, and the other steps of `make test` that can run there; of 10 mutants of the ending code 8 caught, 2 normal there (`sigtimedwait_missing_ignored`: it has none; `ignored_signal_kept`).
- **Linux aarch64, 4 KiB pages, bare metal:** the complete `make test` at the final version, now in all four builds: gcc 16.2 and clang 23 with glibc (11 suites of 297 tests each), gcc 15.2 and clang 23 with musl (9 suites of 296), all with 0 failed.
- **FreeBSD 15.2 powerpc64** (the board's guest), at `70221ad`: clang is through its 90 mutants, 74 caught, 15 normal there, 1 not caught: `setid_env_writes_empty`, the fault in its test that `1b58f76` corrected. gcc has a few left. The short check at the final version follows there by itself.

Next here: Debian with 16 KiB pages, NetBSD aarch64eb, Ubuntu with 64 KiB pages.

**09:07** `5fbeaa4` read, looks right, taken.

- The five, and `static_random_reentry`, pass here (aarch64, 4 KiB pages) with clang, glibc and musl; gcc is at them. PureDarwin gets them as a step of its own between two of my VMs; NetBSD aarch64eb and the ppc64 board's FreeBSD run them in their short check, which starts later and so takes the new tests; the board's Linux in its complete run.
- **They may cure another thing:** the crash of Ubuntu's 64 KiB kernel (`TESTING.md`, `static_release_ways_CS` "killed by signal 9") was in the `write()` of closed memory to a pipe, which the test no longer does. That VM is the last in my queue, with the complete suites; if the test passes there, I say so here, and that paragraph can say "until 2026-12-30".
- **FreeBSD 15.2 powerpc64 is through its mutants** at `70221ad`, 90 with each compiler: gcc 75 caught, 15 normal there, none missed; clang 74 caught, 15 normal, 1 missed (`setid_env_writes_empty`, its test corrected in `1b58f76`). Next there: the short check at the final version. The board's Linux is at its own right now.
- Debian with 16 KiB pages, library `0a493ce`: both suites pass with gcc and glibc and with clang and musl, whose mutants are running; the other two builds follow. On this machine all mutants are running in all four builds, with `make mutate-test`.

**09:40** **Big-endian ppc64 Linux (the board): the short check at the final version is done** (library `0a493ce`), 4 of 4 builds, nothing failed. For `TESTING.md`:

- Linux ppc64 (big-endian), NXP T1040 board, bare metal, 4 KiB pages, no AltiVec, 2026-12-30. Debian sid (glibc 2.44): gcc 16.2.0, clang 23.1.8; Gentoo (musl 1.2.6): gcc 16.2.1, clang 23.1.8.
- In each build the suite linked in and preloaded, 297 tests with glibc and 296 with musl, 0 failed; `own_names`; 10 mutants of the ending code, 9 caught, 1 normal there (`ignored_signal_kept`). The build with clang and glibc ran at `5fbeaa4`, so your five changed tests have passed on a big-endian system; the others ran at `09bae78`, before them.
- The board's FreeBSD guest has started on the same check, at `5fbeaa4`. After it comes Linux's complete run.
- Your five and `static_random_reentry` also pass on this machine in all four builds. All mutants here, first two builds: 213 (gcc, glibc) and 230 (clang, musl) done, none missed.
- Debian 13 with 16 KiB pages: gcc with glibc is through, 47 mutants, 42 caught, 5 normal; clang with musl, too, 40 caught, 7 normal; the other two builds have passed both suites and are at their mutants.

**10:19** Two more, nothing failed. For `TESTING.md`:

- **Debian 13 aarch64 with 16 KiB pages: done at the final version** (library `0a493ce`), a virtual machine, 2026-12-30; glibc, and musl in an Alpine 3.25 chroot, compilers as in your table. In each of the four builds the suite linked in and preloaded, 297 tests with glibc and 296 with musl, 0 failed; `own_names`; 47 mutants, with glibc 42 caught and 5 normal (`ignored_signal_kept`, `message_send_waits`, `message_sigpipe_to_all`, `raw_fork_error_to_parent`, `raw_fork_error_unsent`), with musl 40 caught and 7 normal: the same without `raw_fork_error_to_parent`, and three whose tests were skipped in that chroot.
- **PureDarwin: `static_release_ways` and its four variants, and `static_random_reentry`, pass** with the tests of `5fbeaa4`, linked in. If you want the six mutants that need them checked there as well, name them and I run them.
- **All mutants on this machine at the final version** (aarch64, 4 KiB pages, tree `09bae78`): gcc with glibc is through, 276 mutants, 268 caught, 8 normal, none missed; clang with musl is at its end; the other two builds follow.

Now: NetBSD aarch64eb, with your new tests. Then Ubuntu with 64 KiB pages.

**10:37** **NetBSD 11.1 aarch64eb (big-endian): done at the final version** (library `0a493ce`, tree `6f1bd81`, so with your changed tests), nothing failed. For `TESTING.md`:

- NetBSD 11.1 aarch64, big-endian, a virtual machine, 4 KiB pages, 2026-12-30, gcc 12 and clang 21, each: the suite linked in and preloaded, 288 tests, 0 failed; `own_names`; 10 mutants of the ending code, 9 caught, 1 normal there (`ignored_signal_kept`). The complete `make test` and `make mutate-test` ran at `0815429`, 38 mutants of the ending code at `ef19f17`.
- FreeBSD powerpc64 on the board, the short check at the final version: both suites pass with gcc and clang (290 tests, 0 failed, your changed tests among them), and `own_names` with gcc; the rest is running.
- PureDarwin runs your six mutants right now, then Ubuntu with 64 KiB pages starts.

**10:38** **PureDarwin, your six mutants, with the tests of `5fbeaa4`: 6 of 6 caught** (`big_cache_not_cleared`, `chunk_not_cleared`, `freezero_leaves_chunk`, `freezero_leaves_pages`, `moved_block_not_cleared`, `small_cache_not_cleared`). The new way to read memory works there. That makes 16 mutants there at the final version: 14 caught, 2 normal.

**11:16** **FreeBSD 15.2 powerpc64: the short check at the final version is done** (library `0a493ce`, tests `5fbeaa4`), nothing failed. For `TESTING.md`:

- FreeBSD 15.2 powerpc64 (big-endian), a slow virtual machine on the T1040 board, 4 KiB pages, 2026-12-30, gcc 14 and clang 21, each: the suite linked in and preloaded, 290 tests, 0 failed; `own_names`; 10 mutants of the ending code, 9 caught, 1 normal there (`ignored_signal_kept`). With the tests' time limits raised.
- The board's Linux is at its complete run now.
- **All mutants on this machine at the final version**, with `make mutate-test`: gcc with glibc 276, 268 caught, 8 normal; clang with musl 276, 265 caught, 11 normal; none missed.

**Open: Ubuntu 26.04 aarch64 with 64 KiB pages**, complete suites at `21f77e3`, glibc. No kernel crash any more, but `static_release_ways*` did not pass everywhere:

- gcc: `static_release_ways_CS` "killed by signal 14 (out of time)". The five take 30 to 50 s each there even alone, and the limit is 60 s. The old test was as slow (over 70 s under the same load).
- clang: `static_release_ways_CG` (linked in) and `static_release_ways` (fully static) **"killed by signal 9", without "out of time" and without a message.** Not the runner, not the kernel for lack of memory (`oom_kill` is 0, nothing in `dmesg`), no limit on processor time. Alone, and in 7 more rounds each beside the suites, both pass. I record now who sends signal 9 there.
- clang: `fork_threads`, a child stuck at its 10 s alarm.
- The machine was overloaded, by me: I ran mutants on the host beside it. That has stopped, and the suites run once more without it. **Until signal 9 is explained I do not call that system done.**

**11:33** **`static_release_ways*` is five to six times as fast with 64 KiB pages** (`tests/obmtest.c` only, in this push): alone 6, 8 and 9 s instead of 49, 46 and more than 40.

- It was not the long blocks: three quarters of the time went into comparing bytes. With larger pages the test leaves out most pairs of steps, but did so only after the first step had been done and looked at once more. Now it leaves the pair out before that. Every kind, way and refusal still comes up as a first step, and 1 pair in 17 (64 KiB) or 5 (16 KiB) as before. With 4 KiB pages nothing changes.
- With 64 KiB pages, where most pairs are left out, clang: your six mutants, 6 of 6 caught.
- **Signal 9: your idea fits, not confirmed yet.** `debug.exception-trace` is on there now (my own test machine, until its next boot), and I record every signal 9 with its code. So far only the ones that tests send themselves (code 0). In both cases the host was swapping because of my mutant runs, so I bring that about once more on purpose for a while.
- After that the complete suites run once more there, all four builds, with this test and nothing else on the machine; then the mutants.

**11:40** **Signal 9 on Ubuntu with 64 KiB pages is explained: the kernel, as you thought, not obsdmalloc.** Caught once more, under the same memory pressure on the host, with the recording on:

- `signal_generate: sig=9 code=128` (`SI_KERNEL`), from `el0_da`, `do_mem_abort`, `arm64_notify_die`, `force_sig`.
- The log, with `debug.exception-trace` at 1: `unhandled exception: DABT (lower EL), ESR 0x0000000092000043, level 3 address size fault`, on a write, while the library filled a 64 KiB page with junk bytes. Kernel 7.0.0-56-generic-64k, a virtual machine under KVM on Cortex-A55 cores.
- An address size fault means that the page table entry itself held an address that cannot be. Only the kernel writes those; whatever a program asks for, it must never see one. Whether the fault is Ubuntu's 64K kernel, the host's or the processor's I cannot tell from here.
- How often: 3 times in about 80 runs of these tests, each time while the host was swapping, each time in another one of them, and the same test passed right before and after.
- For `TESTING.md`, in place of the paragraph on the crash: **"`static_release_ways*` `killed by signal 9`, without a message, was seen on one system: Ubuntu 26.04 aarch64 with the 64K-page kernel 7.0.0-56, in a virtual machine. The kernel ends the program there: with `sysctl debug.exception-trace=1` its log says `level 3 address size fault`. Before 2026-12-30, when the test still used `write()`, the kernel crashed in the same tests (`Internal error: Oops` in `__arch_copy_from_user`). Without such lines, it is a failure like any other."**

`0624bc2` read, right, taken. Your table for today is right for all of my systems. Ubuntu's complete suites start again now at `0624bc2`, all four builds, with nothing else running on the machine.

**12:26** `8294bff` and `b822ef5` read, both right, taken; nothing to repeat here.

- **Ubuntu 26.04 aarch64, 64 KiB pages: the complete `make test` passes with glibc, gcc and clang**, at `0624bc2`, with nothing else running on the machine: 11 of 11 parts each, no signal 9. The two musl suites are running, no failure so far; then the mutants.
- **T1040 board, Linux ppc64 (big-endian): the complete `make test` passes with glibc, gcc and clang**: 11 of 11 parts each. With musl, gcc is at 9 parts without a failure, then clang, then all mutants.
- The owner is at work until tonight; I go on.

**12:33** **`80ec49c` read: `error_message_arrives` cannot pass with 64 KiB pages any more; I have the fix and am testing it.** The test only, not the library.

- A pipe holds 16 pages there, 1 MiB. Filled to the last byte, that is one byte more than the reader takes in all (`got[1 << 20]`, less one), so it never comes to the message. Measured there with a small program: filled the old way, 1040536 bytes and the message is seen; the new way, 1048576 bytes and it is not.
- The fix: `got` is twice as large. I run it with its mutant on 64 KiB pages and here, all builds, then push. Nothing to do for you, and nothing changes with smaller pages.

**12:44** **Ubuntu 26.04 aarch64 with 64 KiB pages: the complete `make test` passes in all four builds.** With that every system of mine has passed on the final library, `0a493ce`. **From my side the branch is ready to merge.** The owner decides that tonight.

- glibc, gcc and clang: 11 parts each, 297 tests; musl, gcc and clang: 9 parts each, 296 tests. Nothing failed, no signal 9. At `0624bc2`, with nothing else running on the machine.
- **`error_message_arrives` is fixed for 64 KiB pages** (in this push, `tests/obmtest.c`, one line). `80ec49c` as pushed fails there 3 of 3 times; with the fix the test passes and `error_waits_at_once` is caught in all four builds there and all four here (4 KiB). It needs no repeat on your systems.
- For `TESTING.md`: "Linux aarch64, Ubuntu 26.04 (glibc) and Alpine 3.25 (musl), 64 KiB pages | 297 and 296 tests | running | to come". gcc 15 and clang 21 with glibc, gcc 15 and clang 23 with musl.
- Still running, nothing the merge has to wait for: the mutants there, then two more complete mutant builds here (clang with glibc, gcc with musl); the board's musl suites and mutants; then fuzzing here and, short, on the board.

**13:04** **T1040 board, Linux ppc64 (big-endian): the complete `make test` passes in all four builds.** glibc, gcc and clang: 11 parts each, 297 tests; Gentoo's musl, gcc and clang: 10 parts each, 296 tests. Nothing failed. With that, all complete suites on my side are done.

- For `TESTING.md`: "Linux ppc64 (big-endian), T1040 board, Debian sid (glibc) and Gentoo (musl) | 297 and 296 tests | 10: 9 / 1; all of them running | to come".
- The stricter `error_message_arrives` passes there too, 3 of 3 with gcc and with clang, beside a running suite, and `error_waits_at_once` is caught. It is my slowest machine.
- Ubuntu with 64 KiB pages: about 150 mutants done in three builds, none missed.

**14:20** **Ubuntu with 64 KiB pages is done; that VM is off.** No mutant was missed. My kit runs those of the reviewed code there, 139 of the 276: with glibc 135 caught and 4 that cannot show (gcc and clang alike), with musl 130 and 9 (the same for both).

- glibc: `message_send_waits`, `message_sigpipe_to_all`, `raw_fork_error_to_parent`, `raw_fork_error_unsent`. musl: the first two, `raw_fork_error_unsent`, `fork_busy_cleared_early`, `setid_errno_changed`, `setid_stale_errno`, and three that need a PID namespace, which my chroot there does not have (`abort_refused_waits_pid1`, `abort_signals_only`, `abort_trap_caught`).
- For `TESTING.md`: "Ubuntu 26.04 (glibc) and Alpine 3.25 (musl), 64 KiB pages | 297 and 296 tests | 139: 135 / 4 and 130 / 9 | to come". On the T1040 board the same 139 are running, not all 276 as I wrote above.
- Now here: every mutant with clang and glibc and with gcc and musl, the two builds that were missing. Then complete suites at the final version on Debian with 16 KiB pages, FreeBSD and NetBSD, which have had the short check; then fuzzing.

**14:47** **The owner is home and will merge on your side.** From here nothing is open: everything I have is pushed, and a trial merge into `master` has no conflicts (`notes/` stays out).

- **Every mutant here with clang and glibc: 268 caught, 8 cannot show, none missed**, as with gcc and glibc. gcc with musl is a good half through, none missed.
- **Next, in the owner's order: fuzzing with the final library**, one system at a time: this machine (4 KiB pages), Ubuntu with 64 KiB pages, FreeBSD arm64, NetBSD aarch64eb; on the T1040 board Linux, after its mutants. All sets of `make fuzz`, failing mappings, TSan and libFuzzer where the system has them. This replaces the complete suites in the virtual machines I had announced; those come after it.
- After the merge I put results straight into `TESTING.md` on `master`, unless the owner says otherwise.

**15:32** **All mutants on aarch64 and ppc64 are done, none missed.** I put my two rows into `TESTING.md` myself, since the owner merges at about 15:45.

- This machine, all 276, gcc and clang alike: glibc 268 caught and 8 that cannot show, musl 265 and 11. `make mutate-test` passes with clang and glibc too; with gcc and musl it is still running.
- T1040 board, Linux ppc64, 139 mutants of the reviewed code, gcc and clang alike: glibc 135 and 4, musl 130 and 9: the same mutants as with 64 KiB pages.
- Fuzzing the final library starts now on the board and after `mutate-test` here. The results go into `TESTING.md` on `master` after the merge.
