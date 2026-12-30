# The new fork() tests on NetBSD and aarch64, 2026-12-29

What the tests of the branch `fork-rework-test` showed on machines other than x86_64, and why. Written by Claude (Opus 5.6), at the owner's request, for whoever works on that code next. Nothing here is a flaw in a released version.

| # | What | Where it is | State |
|---|---|---|---|
| 1 | NetBSD: `static_fork_reset_signal` hangs | NetBSD's `fork()` | Skipped, with the right reason |
| 2 | NetBSD: `static_fork_during_reset` fails | the test | Skipped, but with the wrong reason. Fixed later that day |
| 3 | Linux aarch64, glibc: `static_fork_during_reset` never runs, and its mutant gets away | the test | Fixed later that day, with the change below |
| 4 | "bad pool index 0" | the library | Fixed (OBM 69, finding 16 in [full-review.md](full-review.md)) |
| 5 | `static_fork_early_threads`: a child crashes, a few times in 10,000 runs | the test hook | Fixed later that day: the hook reads the name once, and takes it in one step |
| 6 | Linux aarch64 with 64K pages: `static_release_ways_CS` is killed | the kernel | Not ours. Since 2026-12-30 the test does without the call that set it off; it has still been seen when memory is short, see [TESTING.md](../../TESTING.md) |

## NetBSD

NetBSD 11.1, aarch64 big-endian, 4K pages, in a virtual machine; gcc 12 and clang 21 gave the same. At `bc0e884` the static suite had 2 failures in 265 tests, and the preloaded suite none:

```
static_fork_during_reset FAIL
    exit status 1
    stderr: CHECK failed tests/obmtest.c:6837: WIFEXITED(status) && WEXITSTATUS(status) == 0
static_fork_reset_signal note: killed processes it left behind
static_fork_reset_signal FAIL
    killed by signal 14 (out of time: on a slow or busy machine, run this test alone)
```

They look alike, but have different causes.

### 1. `static_fork_reset_signal`: NetBSD's fork() waits for itself

The child, 7 s after the start, in gdb:

```
#0  ___lwp_park60 ()             libc.so.12
#1  pthread.mutex_lock_slow ()   libpthread.so.1
#2  fork ()                      libc.so.12
#3  allocates_or_forks ()        the test's signal handler
#4  <signal handler called>
#5  pthread_sigmask ()           libpthread.so.1
#6  obm_early_child ()           the signals are let in again
#7  fork ()                      libc.so.12
#8  t_static_fork_reset_signal ()
```

`fork()` holds a lock of its own while it runs the handlers of `pthread_atfork()`. The signal arrives in one of them, and its handler calls `fork()`, which waits for that lock for ever. obsdmalloc's part has worked: the signal waited until the child was in order. `fork_handler_control` shows the same without obsdmalloc: ended by its alarm after 10 s, both with and without its argument. The skip in `662c1df` is right.

### 2. `static_fork_during_reset`: no fork() was waiting

Here the child was not in `fork()` at all, neither at `bc0e884` after 7 s nor at `662c1df` after 8 s:

```
Thread 2: _lwp_wait () <- pthread_join () <- t_static_fork_during_reset ()
Thread 1: __nanosleep50 () <- usleep () <- forks_meanwhile ()
```

- `pthread_create()` had allocated in the child, so the child was in order before the test set its hook. The hook was never called, and `reset_goes_on` stayed 0. (The reason for the allocation is under 3.)
- `forks_meanwhile()` waits for that flag for up to 1,000 rounds of `usleep(2000)`. That is meant to be 2 s. With NetBSD's clock at 100 Hz, one round takes 20.0 ms (measured), so it is 20 s.
- The child's `alarm()` (20 s, 15 s since `662c1df`) ends it first.

Since `662c1df` the test then asks `fork_itself_hangs()`. That is true on NetBSD, so it skips with "fork() while a handler of another fork() runs hangs here", after 25 s. The statement is true, but it is not what happened. With the change under 3 the test is still skipped there, after 30 s; where it then waits was not looked at.

**Suggestion:** bound such loops by time (`clock_gettime()`), not by rounds. Other tests have the same kind of loop.

## Linux aarch64

### 3. `static_fork_during_reset` checks nothing with glibc 2.44

4K pages, gcc 16. At `bc0e884` it passed in 32 of 32 runs, at `662c1df` it was skipped in 32 of 32: "no fork() gets in between here". The skip is honest, and the passes before were empty. The mutant `fork_busy_cleared_early` is then "not caught, normal here".

glibc is not the reason. A small program without obsdmalloc shows whether another thread's `fork()` comes back while a handler runs in the child of a program with threads: with glibc 2.44 at once, with musl only after the handler. So on musl the skip is right, and on glibc the test could run.

The trace says what happens: right after `pthread_create()` in the child, `obm_test_lost()` is already `0x2`. The test leaves one thread stack for the child to use again, but starts `takes_pool_1` after that, which takes it. So `pthread_create()` needs a new stack in the child, and allocates. Two stacks instead of one help:

```diff
-	/* its stack is used again in the child, without an allocation */
+	/*
+	 * Two stacks to use again: the next thread here takes one, and the
+	 * child's thread the other, without an allocation.
+	 */
 	CHECK(pthread_create(&again, NULL, lives_a_moment, NULL) == 0);
+	CHECK(pthread_create(&t, NULL, lives_a_moment, NULL) == 0);
 	CHECK(pthread_join(again, NULL) == 0);
+	CHECK(pthread_join(t, NULL) == 0);
 	CHECK(pthread_create(&t, NULL, takes_pool_1, NULL) == 0);
```

With it, on `3b9dc87`: 12 of 12 runs pass and are not skipped, and `fork_busy_cleared_early` is caught. `static_fork_not_wiped_threads` is skipped here as well ("pthread_create() allocates here"), and `fork_word_cleared` gets away with it. It may have the same cause; that was not tried.

### 4. "bad pool index 0"

Found here too, independently, in `static_fork_early_threads` (Linux aarch64, 4K pages, glibc):

| Version | Runs | "bad pool index 0" |
|---|---|---|
| `bc0e884`, gcc and clang | 844 | 24 |
| `662c1df`, gcc | 564 | 6 |
| `662c1df` with the same fix as in `09fb0a5` | 9,217 | 0 |

It ends the child; no memory is damaged, since the number 0 never matches the pool.

### 5. A rare crash in the test hook

In the 9,217 runs with the fix, two children still failed. One was a segmentation fault; the other's status was not recorded. Runs with a handler that prints where it happens caught three more, all in the same place: `strcmp()`, called with a null pointer by `obm_test_pthread_call()`. It reads `obm_call_fn` twice, and another thread clears it in between. Only the test builds have that code. This should do, but has not been run often enough to prove it:

```diff
-	if (obm_call_fn == NULL || strcmp(obm_call_fn, fn) != 0)
+	want = obm_call_fn;		/* once: other threads clear it */
+	if (want == NULL || strcmp(want, fn) != 0)
 		return 0;
```

### 6. 64K pages: the kernel crashes

Ubuntu, kernel 7.0.0-56-generic-64k, in a virtual machine. `static_release_ways_CS` is "killed by signal 9", in 3 of 3 runs, with about 160 MB in use. It is not a lack of memory. The kernel crashes in the test's process, and ends it:

```
Unable to handle kernel level 3 address size fault at virtual address 00000cf7e4c00000
Internal error: Oops: 0000000096000003 [#1]  SMP
pc : __arch_copy_from_user+0x180/0x240
 copy_page_from_iter / anon_pipe_write / vfs_write / __arm64_sys_write
```

That is `peek()`, which reads the block's memory by writing it to a pipe. Whatever a program does with its own memory, it must not be able to do that, so the fault is in this kernel or in the machine below it (KVM on a small ARM machine); which one is not known. The other four `static_release_ways` tests pass there. The process cannot be killed afterwards, and holds up a shutdown for several minutes.

## Direct check of `bc0e884`

The static and the preloaded suite, once each, gcc and clang:

| System | Result |
|---|---|
| Linux aarch64, 4K pages, glibc and musl | pass |
| Linux ppc64 (big-endian), glibc and musl | pass |
| FreeBSD 15.2 aarch64 | pass |
| NetBSD 11.1 aarch64 big-endian | 1 and 2 above, all else passes |
| Linux aarch64, 64K pages | glibc with gcc: 6 above, all else passes. Stopped there for a newer version |

That finding 4 did not show in these is luck: one run in 25 to 100 has it. Not run at the time of writing: 16K pages, FreeBSD ppc64, PureDarwin, and the full suites and mutants of any later version.
