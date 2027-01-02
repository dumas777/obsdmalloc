# Testing obsdmalloc: what is normal

What `make test`, `make mutate` and `make fuzz` print, and which odd-looking results are properties of your system, not problems with it or with obsdmalloc. The [README](README.md#tests) says what the tests cover.

**In short:** a command that passes says `passed` in its last line and exits with status 0. If that line is missing, something failed or was cut short, and the last lines say what. Anything marked `ok` or `skipped` is fine, whatever the rest of the line says.

| You see | Meaning |
|---|---|
| `ok` | Passed. |
| `ok (known system bug)` | Passed. The system has a bug that its own malloc runs into too (see `check_spawn_libs` below). |
| `ok (not caught, normal here): ...` | `make mutate` only. No test can notice this change on your system, for the reason given, which was measured on your machine. |
| `skipped (...)`, `... run skipped` | Does not apply to your system, compiler or C library. |
| `*** NOT FINISHED` | `make fuzz` and the other sanitizer targets. The system killed the run, usually for lack of memory. No error was found, but the run did not finish. |
| `*** The sanitizer does not work on this machine` | The same targets. Even a program without obsdmalloc fails with it. Nothing was tested. |
| `FAIL`, `FAILED`, `NOT CAUGHT` | A real failure: please [report it](https://github.com/dumas777/obsdmalloc/issues), with your system, compiler, and the output (for `make test`, also the `tests/log-*.txt` it names). |

## Before you start

- Use `gmake` on Solaris and illumos. GNU make must be 4.0 or later.
- `make gnu-test` needs GNU ld (`ld.bfd`), and `make llvm-test` needs lld. Neither works on Solaris or illumos, where both compilers use the system's linker. Use `gmake test CC=gcc CXX=g++ AR=gar NM=gnm` or `gmake test CC=clang CXX=clang++ AR=llvm-ar NM=llvm-nm` there.
- `make mutate` needs Python 3. If it has no plain `python3` name: `make mutate PYTHON=python3.12`.
- `make test` takes about 5 minutes on a PC, and up to half an hour on small boards and virtual machines.
- When you change compilers, run `make clean` first. Otherwise the old compiler's programs are tested again.
- If obsdmalloc is already installed for every program (a line in `/etc/ld.so.preload`), that copy is loaded into the tests too: `env_options_failclosed` then fails, and gcc's AddressSanitizer and ThreadSanitizer do not start (clang's do). On Linux this hides it from one command, without root (you appear to be root there, so `conf_unreadable_warns` is skipped):

  ```sh
  unshare -r -m sh -c 'mount --bind /dev/null /etc/ld.so.preload && exec make gnu-test'
  ```

## make test

No test is expected to fail on any supported system. These are normal:

- **Compiler warnings from the test programs**, above all from gcc (overflows, huge sizes, `realloc()` of odd pointers, ignored results). The tests misuse malloc on purpose.
- **Whole runs skipped:** no static C library (Solaris, illumos, or a missing package), or one that always brings its own `malloc` along (NetBSD); static programs that do not run (GNU/Hurd with clang); no `-ftrivial-auto-var-init` (gcc before 12); no `arc4random` in the C library (musl).
- **`skipped (static suite only)`** and **`skipped (assumes no X)`**: the test runs in another of the suite's builds, or checks a default that this run's options change. Most of these lines are only in the `tests/log-*.txt` files.
- **`skipped (32-bit ls)`** and the like: illumos ships some programs as 32-bit, and a 64-bit library cannot be loaded into them.
- **`run without it skipped`** (address randomisation): the system cannot turn it off for a single program, or a sandbox forbids it.
- **`conceal_nodump skipped (core dumps are off ...)`** or **`(the system wrote no core file ...)`**: on DragonFly BSD and Solaris this test has to write a core file and search it. `ulimit -c unlimited` allows it, unless the system's own settings forbid core files or send them elsewhere.
- **`static_sealed` and `library_sealed skipped (obsdmalloc cannot seal memory here ...)`:** obsdmalloc locks its settings and its own code in memory with Linux 6.10's `mseal` or FreeBSD's `PROT_MAX`. Other systems have neither, and a sandbox or container may refuse the first.
- **`library_sealed skipped (linked into the program ...)`**: only the shared library seals its own code; this run has it linked into the test program.
- **`check_branch_protection ok (only within the library ...)`**: the library is built with the processor's branch protection, but the processor uses it only for files marked for it, and the linker marks a file only if the C library's start-up files are marked too. Your distribution's are not (Debian 13's on x86_64, for example), so nothing linked there is. **`skipped (this compiler has no branch protection ...)`**: compilers have it for x86_64 and aarch64 only. **`skipped (this compiler accepts ..., but makes no landing pads)`**: NetBSD 11.1's own gcc takes the option and does nothing with it, in any program. clang does it there.
- **`conf_unreadable_warns` skipped:** you are root, who can read any file (common in containers).
- **`conf_read_fails_warns` and `conf_setid_read_fails` skipped:** they need a file that can be opened but not read. Linux and NetBSD have one, `/proc/self/mem`, where `/proc` is mounted.
- **`suid_setgid skipped (...)`**: this test makes a program that is set-group-ID to another of your groups, to see that it ignores `OBSDMALLOC_OPTIONS`. It cannot if you are in one group only, if the checkout is on a file system mounted with `nosuid`, or if the system does not count such a program as set-ID (GNU/Hurd). As root it always can: `sudo sh tests/check_suid.sh ./tests/suid_check` after `make test`.
- **`arc4_fork_control ok (known system bug ...)`**, then **`fork_threads`** and the **`fork_libc_random` tests skipped** in the run with the C library's arc4random: on FreeBSD's family and GNU/Hurd, the C library's generator can hang in the child of a `fork()`. The other runs use obsdmalloc's own generator and do not skip them: a failure there is a real one.
- **Tests about `fork()` skipped.** They call `fork()` or raise signals at unusual moments, and the systems differ in what they allow. Each skip is measured, most of them with a small program that does not use obsdmalloc:
  - `(fork() while a handler of another fork() runs hangs here with the system's malloc too)`: NetBSD 11.1.
  - `(fork() while a handler of another fork() runs ends the program here with the system's malloc too)`: Darwin.
  - `(the C library itself holds signals back ...)` and `(no fork() gets in between here ...)`: Solaris 11.4.
  - `(fork() waits for all pools here, and this test holds one)`: Darwin.
  - `(the C library runs no fork handlers for a fork() in a signal handler)`: to be expected on Solaris 11.4.
  - `(the library's fork handler runs first here)` and `(pthread_create() allocates here ...)`: the child is in order before the test could disturb it (FreeBSD, NetBSD).
  - `(a child made past the C library's fork() breaks here with the system's malloc too)`: illumos. Such a child crashes in the C library there, which the control program `tests/fork_handler_control` measures without obsdmalloc.
  - `(this kernel cannot clear memory in fork children ...)`: DragonFly BSD, Solaris, GNU/Hurd and Darwin.
- **`static_munmap_fails_memory` and `static_malloc0_lost_memory` skipped**: `madvise()` gives no memory back there, or the system does not show it. Do not run `make fuzz-nomem` on such a system (GNU/Hurd) without a limit: see [make fuzz](#make-fuzz).
- **`check_spawn_libs ok (known system bug)`**: FreeBSD 15.1's `posix_spawn()` overflows its own stack in programs with many libraries ([PR 295991](https://bugs.freebsd.org/bugzilla/show_bug.cgi?id=295991)). FreeBSD 15.2 has the fix, and the check prints a plain `ok` there.
- **On GNU/Hurd**, the console may show `no more room in ...`. Some tests ask for more memory than there is, on purpose.

**`static_release_ways*` `killed by signal 9`**, without a message, was seen on one system: Ubuntu 26.04 aarch64 with the 64K-page kernel 7.0.0-56, in a virtual machine, in 3 of about 80 runs, each time while the host was short of memory. The kernel ends the program there, not the library: with `sysctl debug.exception-trace=1` its log then says `level 3 address size fault`, which no program can cause by what it asks for. Before 2026-12-30, when the test still handed its own memory to `write()`, that kernel crashed in the same test (`Internal error: Oops` with `__arch_copy_from_user`), and the process could stay until a reboot. Details: [audit/2026-12-29/fork-tests-aarch64.md](audit/2026-12-29/fork-tests-aarch64.md), number 6. Without such lines in the kernel's log, it is a failure like any other.

**`killed by signal 14 (out of time ...)`** is the one failure a healthy system can produce. Each test has 60 seconds (240 with every option on), and the thread tests can need more on a slow or overloaded machine. Run the test by itself with nothing else running:

```sh
LD_PRELOAD=$PWD/tests/libobm_test.so ./tests/obmtest -t few_pools
```

For a `static_*` test: `OBM_TEST_STATIC=1 ./tests/obmtest_static -t <name>`. If it still runs out of time, raise `TIMEOUT_SECS` and `TIMEOUT_SECS_OPTS` in `tests/obmtest.c` and run it again: a slow test then passes. If it does not, report it.

Known to need more than its 240 seconds even alone: `fork_threads` with every option on (`OBM_TEST_OPTIONS=SU`) on a Raspberry Pi 4 with 64 KiB pages. It took about 330 seconds there and passed. These options give every freed page back to the system and fill every new one twice, and a page is 16 times as large as usual.

With 64 KiB pages, `guard_after_reuse_GUJ` needs 1.2 GB of memory. Several runs at once on a small machine can fail it, with signal 14 or 9. `fork_threads` can run out of its 10 seconds per child while such a machine swaps ("fork child stuck"): run one suite at a time.

**`fork_threads` on NetBSD** can fail this way now and then on any machine: NetBSD 11.1's dynamic linker can leave its lock held in the child of a `fork()`, whichever malloc is used ([PR 49816](https://gnats.netbsd.org/49816)). To tell it from a real failure, run the test again with `LD_BIND_NOW=1` in front, which avoids the bug. It must pass then.

## make mutate

It takes about 6 minutes on a PC, and up to 40 on small boards.

This breaks one protection at a time and requires a test to fail, so `caught` is the good result. Some protections use a feature that your kernel or C library lacks, or handle a memory layout that it never produces. Breaking those changes nothing there, and no test could notice.

`make mutate` does not go by the system's name. For each mutant that is not caught it measures whether the changed code acts on this machine at all, and only then prints `ok (not caught, normal here)`. Anything else that is not caught is `NOT CAUGHT` and fails.

These are the ones seen so far. Yours may differ with the kernel version and settings, and one listed here that your run catches is no problem either:

| System | Not caught, normally |
|---|---|
| Linux 6.10 or later (x86_64, aarch64, ppc64, ppc64le) | none with glibc; with musl the three set-ID mutants and `fork_busy_cleared_early` |
| Linux before 6.10, or a sandbox or container that refuses `mseal` | the nine sealing mutants, `seal_old_headers` |
| Linux with 39-bit addresses (riscv64 Sv39, Raspberry Pi 4) | `randmap_above_cap`, and with musl those of the first line |
| FreeBSD | `seal_old_headers`, `recursion` (sometimes caught), `randmap_above_cap`, `randmap_data_in_range`, `malloc0_lost_keeps_memory`, the three set-ID mutants, the nine core dump mutants, some early-fork mutants |
| MidnightBSD | the same as on FreeBSD |
| NetBSD | `conceal_madvise`, `options_page_dumped`, the nine sealing mutants, `seal_old_headers`, `malloc0_lost_keeps_memory`, the three set-ID mutants, the nine core dump mutants, some early-fork mutants |
| DragonFly BSD | the nine sealing mutants, `seal_old_headers`, `wipe_on_fork_off`, `recursion` (sometimes caught), `randmap_above_cap`, `randmap_data_in_range`, `malloc0_lost_keeps_memory`, the three set-ID mutants, the nine core dump mutants, nearly all early-fork mutants |
| Solaris 11.4 | the nine sealing mutants, `seal_old_headers`, `wipe_on_fork_off`, `recursion`, `generator_nodump_not_again`, the three set-ID mutants, nearly all early-fork mutants |
| illumos | `conceal_madvise`, `options_page_dumped`, the nine sealing mutants, `seal_old_headers`, `recursion` (sometimes caught), the three set-ID mutants, the nine core dump mutants, some early-fork mutants |
| Darwin (PureDarwin 26.5 arm64) | `conceal_madvise`, `options_page_dumped`, the nine sealing mutants, `seal_old_headers`, `wipe_on_fork_off`, the three set-ID mutants, the nine core dump mutants, nearly all early-fork mutants, `fork_takes_init_lock`, `pool_rng_nopid`, `randmap_above_cap`, `randmap_stack_in_range`, `randmap_stack_growth`, `atfork`, `fork_holds_locks`, `fork_wait_unbounded` |
| GNU/Hurd | `conceal_madvise`, `options_page_dumped`, the nine sealing mutants, `seal_old_headers`, `wipe_on_fork_off`, `pagesize_exit`, `randmap_above_cap`, `randmap_stack_in_range`, `randmap_stack_growth`, `munmap_failure_keeps_memory`, `malloc0_lost_keeps_memory`, the nine core dump mutants, nearly all early-fork mutants |

`fuzz_nomem_munmap` and `fuzz_nomem_open` run with a limit of 1,000,000 KiB on the address space (`ulimit -v`) where `madvise()` gives no memory back, which `static_munmap_fails_memory` measures. If `ulimit -v` does not work there either (`tests/vm_limit.c`), they are not run at all. Their fuzzer makes `munmap()` fail on purpose, and the library then hands the lost pages back with `madvise()`. Linux takes them: the fuzzer needs about 150 MB. GNU/Hurd keeps them: the same 30 seconds used up 4 GB and the swap space, and nearly 10 GB of 12. The fuzzer then died of `SIGBUS`, which would count as caught, or the whole system went down. In `make mutate-test` that failed as `nomem:U` (seen 2027-01-01). With the limit, about 2 GB of 4 stay free there, and both mutants are caught. With 2,000,000 KiB less than 400 MB stayed free.

On Solaris and illumos the same fuzzer runs with a limit of 2,000,000 KiB on its address space (`ulimit -v`). Those systems take the memory back, but keep swap space reserved for the lost pages until they are unmapped. Without the limit, with 8 GB of memory and 2 GB of swap, 30 seconds could use up everything (seen 2027-01-01). On Solaris 11.4 the C library then stopped the fuzzer with `libc thread failure: initial allocation failed; swap space exhausted?`, and the system hung; on OmniOS no new process could start until the fuzzer was stopped (`fork: Not enough space`). `make mutate-test` failed as `nomem:U`, and on OmniOS as `nomem:` too. With 24 GB of memory it passed on OmniOS without the limit. At the limit, the fuzzer's own calls fail, which it allows for.

The nine sealing mutants are `generator_unsealed`, `seal_options_off`, `seal_block_off`, `seal_reservoir_off`, `seal_inside_off`, `seal_caches_off`, `seal_library_off`, `seal_library_data_gap` and `seal_library_all`.

The table does not repeat the mutants of this list, most of which only one or two systems can catch. They and the three groups at its end are new since 2026-12-29.

- `raw_fork_error_to_parent` shows only where the C library's `pthread_kill()` takes a thread ID that it remembers, also in a child made by a bare `clone(2)`: with musl.
- `raw_fork_error_unsent` is its counterpart, and shows only where `pthread_kill()` does nothing in such a child and reports success: FreeBSD.
- `message_in_pieces` needs pipes in packet mode (Linux). `message_to_socket_lost` needs a system whose `poll()` says that a socket in part full takes nothing: Linux.
- `abort_refused_no_moment` needs a system where `kill()` can return before the signal has arrived in the process: Linux.
- `message_sigpipe_to_all` needs one that sends `SIGPIPE` to the whole process: NetBSD. `message_send_waits` needs one where `send()` with `MSG_DONTWAIT` alone waits: NetBSD again.
- `message_waits_poll_error` needs a `poll()` that reports an error for a full socket: Linux. `sigtimedwait_missing_ignored` needs a `sigtimedwait()`: all but Darwin and OpenBSD. `abort_from_outside_kept` and `signals_forgotten_by_ignoring` need one that really takes the signal away (not GNU/Hurd's), and a system that keeps a signal for the process and the same one for the thread apart: not DragonFly BSD, which delivers them as one. `ignored_signal_kept` is the other way round: only GNU/Hurd keeps an ignored signal waiting until it is let in.
- `message_sigpipe_waits` needs a `poll()` that does not say `POLLHUP` for a pipe that nobody reads: Linux.
- `poll_by_name` and `send_by_name` need a system that has numbers for these calls. GNU/Hurd has none, Solaris and illumos have none for `send()`.
- `message_prefix_whole` needs a C library that passes a very long program name on: Solaris' and illumos' cut it to 127 bytes.
- `abort_signals_only`, `abort_trap_caught` and `abort_refused_waits_pid1` need a program that is process 1 of a container, where Linux ignores even `SIGKILL` from the process itself. Their tests are skipped where the system has no such thing, or does not let a user make one (some sandboxes, and inside a `chroot`).
- `setid_not_seen`, `setid_options_used` and `setid_options_passed_on` need a set-ID program, `conf_read_failure_silent` and `conf_read_failure_no_S` a file that opens but cannot be read: see `suid_setgid` and `conf_read_fails_warns` under "make test".
- **The three set-ID mutants** are `setid_stale_errno`, `setid_errno_changed` and `at_secure_missing`. They change how the library asks `getauxval()` whether a program runs with somebody else's rights. Where the C library has `issetugid()` (musl, the BSDs, Solaris), it asks that instead.
- **The nine core dump mutants** are `nodump_not_again`, `conceal_nodump_not_again`, `conceal_table_not_again`, `conceal_info_not_again`, `conceal_new_records_not_again`, `conceal_walk_unchecked`, `generator_nodump_not_again`, `keys_dumped_raw_fork` and `generator_dumped_raw_fork`. A fork child asks again that secrets stay out of core dumps, which only a system needs that forgets it at a `fork()`: Solaris. (Linux catches them through a test that takes the marks away. Solaris misses `generator_nodump_not_again`: its kernel cannot clear memory in fork children, and there the generator is marked again at its first use too.)
- **The early-fork mutants** are those whose names start with `fork_early_` or `raw_fork_`, and `fork_child_reset_twice`, `fork_child_trusts_wipe`, `fork_busy_cleared_early`, `fork_word_cleared`, `fork_waiters_spin`, `fork_waiters_spin_unslept`, `fork_handler_signals_open`, `fork_signals_stay_blocked` and `fork_faults_blocked`. They are about a child that allocates before the library's own `fork()` handler has run in it. That cannot happen where this handler always comes first (FreeBSD), and much of it cannot be tried where the kernel does not clear memory in fork children (Solaris), where the C library allows no second `fork()` meanwhile (NetBSD, Solaris, Darwin), or where a child made past its `fork()` crashes (illumos).

If one of these is reported as `NOT CAUGHT`, the explanation is what needs fixing: please report that too.

- `recursion` and `fork_holds_locks` can sit silent for one to three minutes each: the broken library hangs, and that hang is how they are caught.
- A mutant that does not build, or `matches 0 times`, stops the run with `make mutate: FAILED`. The first is a problem with the compiler or its options, the second means that the source was changed.
- On the BSDs, broken libraries can leave large `.core` files. Run `ulimit -S -c 0` first (`-S`: on DragonFly and Solaris one test has to write a core file itself. With plain `ulimit -c 0` it is skipped, and `conceal_madvise` is then not caught).

## make fuzz

28 runs of 30 seconds each, under AddressSanitizer and UndefinedBehaviorSanitizer. `make fuzz-nomem` does the same runs while making `mmap`, `mprotect` and `munmap` fail now and then, as they do when memory or the kernel's limit on mappings runs out. It prints how many calls it made fail: those are not errors. On FreeBSD its size in memory may grow until little is free: the pages it gives back count as its own until the system needs them (swap stays unused). Where `make test` says that `static_munmap_fails_memory` was skipped because `madvise()` gives no memory back (GNU/Hurd), it could fill the machine. Give it a limit there: `(ulimit -v 1000000; make fuzz-nomem)`. On Solaris and illumos it can use up the swap space without one: `(ulimit -v 2000000; gmake fuzz-nomem)`. `make msan CC=clang` does the runs of `make fuzz` under MemorySanitizer, which finds the use of uninitialised variables. `make msan`, `make tsan` and `make fuzz-libfuzzer` report problems the same way as `make fuzz`. All of them ignore `/etc/obsdmalloc.conf`, so a run tests the options it names and no others.

**Runs killed for lack of memory.** With option `M` (random placement, on by default on most systems) the sanitizer's own memory grows for as long as a run lasts. Machines with 4 GB or less, especially with 64 KiB pages, can run out. obsdmalloc's own memory does not grow this way. To finish on such a machine, use shorter runs, or turn `M` off by adding `m` to each option set:

```sh
make fuzz FUZZ_SECS=6
make fuzz FUZZ_OPTS="m Cm Fm Gm Jm JJm Sm Rm Um CFGJm '<<<<<<m' '>>>>m' '++++m' '--m'"
```

**The sanitizer does not work on this machine.** The usual causes:

| System | Cause and remedy |
|---|---|
| Debian, Ubuntu with clang | Install `libclang-rt-<version>-dev`. |
| Alpine with clang | Install `compiler-rt`. |
| Linux with gcc and obsdmalloc in `/etc/ld.so.preload` | Hide it: see [Before you start](#before-you-start), with `exec make tsan CC=gcc` (or `make fuzz`) in that command. A program of your own built with `-fsanitize=thread` starts if the sanitizer's library comes first: `LD_PRELOAD=libtsan.so.2 ./program`, or link it with `-static-libtsan`. |
| Linux with musl, gcc | gcc's sanitizers are missing on most architectures. On x86_64 its ThreadSanitizer does not start. Use clang. |
| Linux with musl, `make fuzz-libfuzzer` | A 56-byte leak report comes from libFuzzer itself: set `ASAN_OPTIONS=detect_leaks=0`. |
| Linux aarch64 with 16 KiB pages, `make tsan` | `unsupported VMA range`, `Found 47`: many of these kernels (Debian's and the Raspberry Pi 5's, for example) give programs 47-bit addresses, which ThreadSanitizer supports only since clang 24. Run `make tsan CC=clang-24`. |
| Linux aarch64 with 16 KiB pages, `make msan` | `MemorySanitizer can not mmap the shadow memory`: it needs 48-bit addresses, with clang 24 as well. The only ways around it are a kernel built with `CONFIG_ARM64_VA_BITS_48` (not tried), or a system with other pages. |
| Linux aarch64 with 64 KiB pages and gcc 14, `make tsan` | `unexpected memory mapping`: with pages that large, address randomisation puts programs where gcc 14's ThreadSanitizer does not expect them. Turn it off: `setarch -R make tsan CC=gcc`. gcc 15 (Ubuntu 26.04) and clang 19 need nothing. |
| Linux aarch64 with 64 KiB pages, `make tsan` | `NOT FINISHED` on a machine with less than about 4 GB of memory: ThreadSanitizer itself needs up to 3 GB with pages that large. Run `tests/fuzz_ops_tsan` with fewer threads, or for a few seconds only: `OBSDMALLOC_OPTIONS=m ./tests/fuzz_ops_tsan -j 2 -t 8`. |
| Linux aarch64 with 39-bit addresses (Raspberry Pi 4), `make fuzz` and `make fuzz-libfuzzer` | `CHECK failed` in `sanitizer_allocator_primary64.h`: AddressSanitizer needs a larger address space. Use `make fuzz SAN="-fsanitize=undefined -fno-sanitize-recover=all"`, and `make tsan`. |
| Any system with gcc, `make msan` | gcc has no MemorySanitizer. Use clang. |
| riscv64, `make msan` | clang has no MemorySanitizer for this processor (19 and 23 tried): it stops with "unsupported architecture". |
| A sandbox or debugger without `ptrace` | LeakSanitizer cannot start: set `ASAN_OPTIONS=detect_leaks=0`. |
| FreeBSD arm64 with gcc | Ports gcc has no sanitizers there (`cannot find -lasan`). Use clang. |
| FreeBSD with gcc | gcc's ASan refuses address randomisation. After the build: `elfctl -e +noaslr tests/fuzz_ops_san`, then `make fuzz` again. Ports gcc has no ThreadSanitizer. |
| NetBSD | The same: `paxctl +a tests/fuzz_ops_san` (also `_tsan`, `_libfuzzer`). clang needs the `compiler-rt` package. `make tsan` needs clang and `TSAN_OPTIONS=report_thread_leaks=0`; `make fuzz-libfuzzer` needs `ASAN_OPTIONS=detect_leaks=0`. `make msan` needs `paxctl +a tests/fuzz_ops_msan`. Do not add `-fsanitize-memory-track-origins` there: the fuzzer then hangs, and so does `tests/san_control.c`, a small program without obsdmalloc. |
| Solaris | gcc has AddressSanitizer for 32-bit programs only, and clang has no runtimes. See below. |
| illumos (OpenIndiana, OmniOS), DragonFly BSD, GNU/Hurd | The packaged compilers have no sanitizer runtimes. See below. |

**Without any sanitizer runtime.** UndefinedBehaviorSanitizer alone can stop the program at the first error instead of printing a report, and then needs no library. The fuzzer's own checks and the allocator's run as usual; what is missing is AddressSanitizer. Add your system's `CC`, `CXX`, `AR` and `NM`:

```sh
make fuzz SAN="-fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-omit-frame-pointer"
```

On OpenIndiana, clang links the fuzzer with gcc's `libssp.so.0`, which the dynamic linker does not find by itself. Every run is then killed at once, and the message about a lack of memory is wrong. Name its directory first:

```sh
LD_LIBRARY_PATH_64=$(dirname "$(gcc -m64 -print-file-name=libssp.so.0)"); export LD_LIBRARY_PATH_64
```

gcc also warns that ThreadSanitizer does not support `atomic_thread_fence`. That is expected; clang's run covers it.

## A long run

`tests/fuzz_long.sh` fuzzes for hours, for example overnight on a machine that has nothing else to do. It needs no root and no settings:

```sh
sh tests/fuzz_long.sh
```

That takes 8 hours; `sh tests/fuzz_long.sh 30m` takes half an hour. It builds every kind of fuzzer that works on the machine, with gcc and with clang, and says which ones it leaves out and why. Then it runs them in turn, two minutes each, with one and with four threads and 20 different option sets. If you use options of your own (`/etc/obsdmalloc.conf`, or `OBSDMALLOC_OPTIONS`), it tests those too. One more process runs from the start to the end, and its size in memory is printed when it is over: that should not keep growing from hour to hour. The sanitizers (MemorySanitizer among them, with clang, since 2026-12-31) always run with random placement off (`m`), because their own memory would grow without end; the other fuzzers test it.

- **`passed`** (exit status 0): nothing was found.
- **`FAILED`** (1): it stopped at the first failure. The last lines name the output and, where there is one, the input that failed, with the command that repeats it. Please report it, with the whole directory if you can.
- **`FAILED ... HUNG`** (1): a run did not end. The process is still there, so that a debugger can look at it.
- **`no failure, but the system killed runs`** (3): most likely too little memory. Try `JOBS=1`.
- **`stopped before the end`** (130): you pressed ^C, or the terminal went away. Under `nohup` or in `tmux` it survives that.

It says every half hour how far it is. Everything it writes is in a new directory, `fuzz-long-` and the date; you can delete that afterwards. By default it uses half of the processors, or fewer if memory is short; every second run has four threads, so the machine will be busy. A laptop must not go to sleep meanwhile.

## Where it has been tested

### 2027-01-01: all 305 mutants on more systems

The library is the one with the fix of 2026-12-31 (OBM 77, below); only tests and their scripts have changed since. Everything passed with gcc and clang each, no mutant was missed, and both compilers caught the same ones:

| System | Complete `make test` | Mutants: caught / cannot show there | `make mutate-test` |
|---|---|---|---|
| Fedora 45 (kernel 7.3, SELinux enforcing) | 313 tests | 300 / 5 | passed |
| OmniOS r151054 | 304 tests | 255 / 50 | passed |
| OpenIndiana 2026.10 | 304 tests | 255 / 50 | not run yet |
| Solaris 11.4 | 308 tests, with one change to a test, see below | 251 / 54 | not run yet |
| Debian GNU/Hurd | not run again | the two `fuzz_nomem_*`, for the first time there: 2 / 0 | passed |

On Solaris `static_secrets_nodump` failed once in the complete run with clang, and then about once in 300 runs. It looks for the library's keys and records in the core file of a fork child. Nothing of them was in it: what the test had found was 26 bytes `0xff` and 6 zeros, a part of the library's map of free chunks, and the same 32 bytes are in the code of Solaris' C library. The test no longer looks for bytes like these. With the rare case forced, the old test failed in 17 of 120 runs there, and the new one in none of 400.

Then `tests/fuzz_long.sh` ran on Fedora for 7 hours in the night to 2027-01-02, at `d0fe801` (x86_64, 4 processors, 8 GB of memory, a VM), two runs at a time. 571 runs passed; none failed, hung or was killed: failing mappings 202, MemorySanitizer 73, ASan+UBSan 72, the library preloaded 71, UBSan alone 68, TSan 60, libFuzzer 25. It was the first long run with MemorySanitizer, and the first since ASan checks all of the library's memory calls (2026-12-31, below). The one process that ran from the start to the end, with the options `CFGUJM`, had 68 MB after 10 minutes and 72 MB after 410, and between 57 and 82 MB all the time. 259 of the plan's 301 combinations of fuzzer, options and number of threads had their turn. The time was not enough for the other 42: ASan, UBSan alone and the preloaded library did not get to `GUJJ`, `CFGUJJ` and `FJJ`, nor UBSan alone and gcc's build of the preloaded library to `GU`.

The same night it ran for 8 hours on the aarch64 Chromebook (4 KiB pages, 8 processors, 4 GB of memory), at `d0fe801` too, directly on the hardware, with Debian sid (glibc) and Alpine 3.25 (musl) side by side, one run at a time each. 304 runs passed with glibc and 309 with musl; none failed, hung or was killed: failing mappings 178, the library preloaded 116, UBSan alone 108, ASan+UBSan 84, MemorySanitizer 65, TSan 40, libFuzzer 22. With musl, gcc's ASan and TSan do not work and were left out. The two processes that ran from the start to the end, with the options `CFGUJM`, had 63 MB after 10 minutes and 69 MB after 470 with glibc, 59 and 71 MB with musl, and between 55 and 89 MB all the time, with no steady growth. For this run the order of the option sets was changed in the copies under test, so that those the run of two nights before had not reached (below) came first; all of them had their turn. 201 of the plan's 301 combinations ran with glibc and 199 of 255 with musl. ASan, UBSan alone and the preloaded library did not get to the run without options nor to `C`, `F`, `G` and `J`; with glibc not to `JJ`, `R` and `S` either, nor UBSan alone to `U`; with musl `JJ` ran with ASan only and, preloaded, in clang's build.

### 2026-12-31: tests for what no test had reached

The library is still that of `0a493ce`. New are 15 tests in the main suite, two of the options file, one with a real set-ID program, and 27 mutants. With gcc and clang each, the complete `make test` passed, and no new mutant was missed:

| System | Suites | New mutants: caught / cannot show there |
|---|---|---|
| Linux x86_64, Debian 13 (glibc) | 312 tests | 27 / 0 |
| Linux x86_64, Alpine 3.25 (musl) | 311 tests | 27 / 0, three of them only with more groups mapped into the user namespace than usual |
| Linux aarch64, Debian sid (glibc) and Alpine 3.25 (musl), 4 KiB pages, a Chromebook | 312 and 311 tests | 24 / 3 in containers whose user has one group only, where `suid_setgid` is skipped. Run outside them, it passed and caught the other three |
| Linux aarch64, Debian 13 (glibc) and Alpine 3.25 (musl), 16 KiB pages | 312 and 311 tests | 27 / 0 (glibc), 24 / 3 (musl, in a chroot whose user has one group only) |
| Linux aarch64, Debian 13 (glibc) and Alpine 3.25 (musl), 64 KiB pages, a virtual machine on a Raspberry Pi 4 | 312 and 311 tests, with the tests' time limits raised: `fork_threads` with every option on takes about 330 seconds there, see above | 27 / 0 on both |
| Linux riscv64, Debian 13 (glibc) and Alpine 3.25 (musl) | 312 and 311 tests | 27 / 0 on both, three of them only with more groups mapped, as on x86_64 |
| FreeBSD 15.2 amd64 | 305 tests | 22 / 5: no file that opens but cannot be read, and a user in one group only. `suid_setgid` passed when run as root (clang) |
| FreeBSD 15.2 arm64 | 305 tests | 22 / 5, the same five; `suid_setgid` was skipped |
| NetBSD 11.1 amd64 | 303 tests | 27 / 0 |
| NetBSD 11.1 aarch64 (big-endian) | 303 tests | 27 / 0 |
| Linux ppc64 (big-endian), T1040 board, Debian sid (glibc) and Gentoo (musl) | 312 and 311 tests | 27 / 0 (glibc), 24 / 3 (musl, in a chroot whose user has one group only) |
| OpenIndiana 2026.10 | 303 tests | 21 / 6: the five of FreeBSD, and its C library runs no fork handlers for a `fork()` in a signal handler. `suid_setgid` passed with a copy given to another group by root (gcc and clang) |
| Solaris 11.4 | 307 tests | 21 / 6: the same six as on OpenIndiana. `suid_setgid` was skipped: its user is in one group only |
| Debian GNU/Hurd | 304 tests | 22 / 5: the five of FreeBSD |
| Fedora 45 (SELinux enforcing) | 312 tests | 27 / 0 |
| MidnightBSD 4.0.9 | 305 tests | 22 / 5: the five of FreeBSD |
| DragonFly 6.4.2 | 306 tests; with gcc one failed in the fully static program, `xmalloc_every_way`: a mistake in the library, see below | 24 / 3: a user in one group only |
| OmniOS r151054 | 303 tests | 21 / 6: the same six as on OpenIndiana (run as root, who belongs to the groups that `suid_setgid` would use) |

Not run yet with them: FreeBSD on ppc64. The numbers of tests and mutants below are the older ones.

**The failure on DragonFly** was a mistake in the library, now fixed (OBM 77 in [SECURITY.md](SECURITY.md)): the option `X` was ignored when `reallocarray()` or `pvalloc()` was a program's very first call. That brought one more test and two more mutants, 305 in all. With the fix, gcc and clang each: the complete `make test` passed on Linux x86_64 and riscv64 (glibc and musl each), FreeBSD 15.2 amd64, NetBSD 11.1 amd64, MidnightBSD, Solaris 11.4, OpenIndiana, GNU/Hurd, Fedora 45 and a Raspberry Pi 4 (Debian 13 with 4 KiB pages; in a virtual machine with 64 KiB pages glibc and musl, with the tests' time limits raised five times); on DragonFly the preloaded, the static and the fully static program passed, and on OmniOS the tests concerned. The mutants around the change were all caught on these systems, except for two that cannot show on GNU/Hurd and MidnightBSD, and on Linux x86_64 all 305 ran again: 300 caught and 5 that cannot show there with glibc, 291 and 14 with musl, none missed; `make mutate-test` passed (gcc). Seven more systems followed, gcc and clang each (Darwin: clang only), those with Linux on glibc and musl; the results are below.

| With the fix | Complete `make test` | Mutants: caught / cannot show there |
|---|---|---|
| Linux aarch64, 4 KiB pages, the Chromebook | 313 tests (glibc), 312 (musl) | all 305: 294 / 11 (glibc), 291 / 14 (musl), none missed; `make mutate-test` passed (gcc with glibc, clang with musl) |
| Linux aarch64, 16 KiB pages, a virtual machine | 313 and 312 tests | all 305: 299 / 5 (glibc), 290 / 14 (musl), and one missed in all four builds, see below; `make mutate-test` passed (the same two builds) |
| Linux aarch64, 64 KiB pages, a virtual machine (Ubuntu 26.04, 2 GB) | 313 and 312 tests; with glibc only at the second try, see below | all 305: 300 / 5 (glibc), 294 / 11 (musl), none missed; `make mutate-test` passed (clang with musl), and failed on one mutant (gcc with glibc), see below |
| Linux ppc64 (big-endian), T1040 board | 313 and 312 tests | the 29 newest: 29 / 0 (glibc), 26 / 3 (musl, in a chroot whose user has one group only) |
| FreeBSD 15.2 arm64, a virtual machine | 306 tests | the 29 newest and four older ones around the fix: 28 / 5, the same five as in the table above |
| NetBSD 11.1 aarch64 (big-endian), a virtual machine | 304 tests | the same 33: 33 / 0 |
| Darwin: PureDarwin 26.5 arm64, a virtual machine | 299 tests, all nine variants that apply, with two changes to the tests, see below | the same 33, `malloc0_nomem_junks` and the ten of the Darwin zone: 38 / 6 (`conf_read_failure_silent`, `conf_read_failure_no_S`, the three set-ID mutants and `fork_in_malloc`) |

The mutant missed with 16 KiB pages is `malloc0_nomem_junks`. The library passes there; the gap is in the test, `static_malloc0_nomem`. When memory runs out, the library now goes on filling its table of pages a little longer than it used to, and with larger pages the test no longer gets to the failure it wants to see. With 4 KiB pages it does, and the mutant is caught. The test has one more step since then, in which mappings are left but the table cannot grow. With it the mutant is caught, and the complete `make test` passes, with 4, 16 and 64 KiB pages (gcc and clang, glibc and musl each).

On PureDarwin `xmalloc_every_way` failed at first wherever the library was loaded into the program, and the mutant `realloc_huge` was missed. Neither is a mistake in the library: a program's `malloc()`, `realloc()`, `posix_memalign()` and `valloc()` go through Darwin's libmalloc there, which refuses a size within two pages of `SIZE_MAX` itself, so that the option `X` cannot end the program. With a size just below that, it does. The test now asks for such a size there, and the program with the library linked in judges the mutant, on every system. On Linux aarch64 (gcc and clang, glibc and musl each) the complete `make test` passed with the change (4 KiB pages), and six mutants around it were all caught.

Two things failed in the virtual machine with 64 KiB pages, and neither is a mistake in the library:

- **`fork_threads`**, once in each of the two builds with glibc ("fork child stuck: 32 threads created, 28 finished"), with two suites at a time on 2 GB of memory. Its children have 10 seconds each, and that was too short while the machine was swapping. With 150 seconds every child finished: of 400 with the default options, beside tests that need much memory, 7 took 10 to 14 seconds. One suite at a time, both builds passed.
- **`message_sigpipe_waits`** in `make mutate-test`: `error_ends_program` did not notice this mutant once. `make mutate` caught it there in all four builds. The mutant leaves a SIGPIPE waiting after the message of an error, but the library also forgets waiting signals when the message took longer than 0.1 ms, and then the mutant does no harm. Measured with 4 KiB pages: with 0.3 ms of delay there the mutant is never noticed (3 of 3), without it always (3 of 3).

The run on NetBSD showed that `make test` called the fully static run skipped whenever its program could not be built, even for a mistake of ours. Now it looks for the reason with small programs that do not use obsdmalloc, and fails if the system is not it. With that change `make test` passed, gcc and clang each, on Linux x86_64 (Debian and Fedora), on MidnightBSD, on Solaris and OpenIndiana, which have no static C library, and on GNU/Hurd, where clang's static programs do not run; on NetBSD only the changed part ran again. The complete `make test` with 16 KiB pages and on FreeBSD and NetBSD for arm64 (table above) had the change as well; on the Chromebook and the T1040 board the new check ran by itself afterwards and passed in all four builds.

On Linux x86_64 (glibc and musl) and FreeBSD 15.2 the complete `make test` passed once more at `b014530`, after the changes to the Makefile described next.

On aarch64 with 4 KiB pages all 303 mutants ran again as well: 292 caught and 11 that cannot show there with glibc (clang), 289 and 14 with musl (gcc), none missed. `make mutate-test` passed with both.

The same day, a mistake in how `make fuzz` and `make fuzz-nomem` were built was fixed: `_FORTIFY_SOURCE` was meant to be off in them and was on. With it, clang's AddressSanitizer leaves small `memset()` and `memcpy()` calls of a fixed size unchecked: 12 of the 55 such calls in the library, counted in the build for x86_64 Linux. So earlier runs with clang's AddressSanitizer on glibc and FreeBSD did not check those 12, the long ones most likely included (measured with clang 19 on Debian 13 and clang 21 on FreeBSD 15.2). gcc's did, clang's with musl did, and so did `make fuzz-libfuzzer`, which was built correctly. With the fix, both targets passed in short runs (2 to 3 seconds for each option set and number of threads) with gcc and clang on Linux (glibc and musl) and FreeBSD 15.2. On aarch64 with 4 KiB pages `make fuzz` passed with its 14 option sets and six more, 30 seconds for each and for 1 and 4 threads, and `make fuzz-nomem` with seven of the 14 (gcc and clang with glibc, clang with musl). Both also passed on three more systems for aarch64, with the same option sets unless noted: Linux with 16 KiB pages (the same runs and compilers, `make fuzz-nomem` with glibc only; also `make fuzz-libfuzzer`, and `make tsan` with clang 24 and glibc), FreeBSD 15.2 (clang, 15 seconds for each, `make fuzz-nomem` with six option sets) and NetBSD 11.1 (big-endian; gcc, `make fuzz` only, 15 seconds). With 8 seconds for each of the 14 option sets, both passed on riscv64 Linux (gcc and clang with glibc, clang with musl) and once more on FreeBSD 15.2 amd64 (gcc and clang). On the Raspberry Pi's virtual machine with 64 KiB pages both passed as well, with random placement off (gcc and clang with glibc, clang with musl) and, without a sanitizer runtime (see above), with it on, where gcc with musl ran too; `make fuzz-libfuzzer` passed with clang. ThreadSanitizer was clean in 15 runs of 2 to 15 seconds with 1, 2 and 4 threads (the same three builds); `make tsan` itself needs more than that machine's 2.5 GB. On ppc64 Linux (the T1040 board; gcc and clang with glibc, clang with musl) `make fuzz` passed with the 14 option sets and six more, 15 seconds for each, `make fuzz-nomem` with six of the 14, and `make tsan` and `make fuzz-libfuzzer` (clang) as well.

`make msan` is new that day. It passed with all its option sets, 4 seconds for each and for 1 and 4 threads, on Linux x86_64 (glibc with clang 19, musl with clang 23), FreeBSD 15.2 and NetBSD 11.1 amd64 (clang 21). `tests/fuzz_long.sh` runs it too since then, at first only for a minute, on the same systems, and for hours on Fedora and on the aarch64 Chromebook in the night to 2027-01-02 (above). On aarch64 with 4 KiB pages (Debian sid and Alpine 3.25, clang 23) it passed with 20 option sets, 30 seconds for each and for 1 and 4 threads; with an old fix taken out of the library on purpose, it found that bug with glibc and with musl. On FreeBSD 15.2 arm64 (clang 21) it passed with the same 20, 15 seconds for each, and with 64 KiB pages on the Raspberry Pi (clang 19 with glibc, clang 23 with musl) with the 14 of `make msan`, 8 seconds for each. With 64 KiB pages in the Ubuntu 26.04 virtual machine on the Chromebook (clang 21 with glibc, clang 23 with musl in an Alpine chroot) it passed with the same 20, 30 seconds for each, and found the bug put back on purpose; one run with musl was killed when two at once used up the machine's 2.5 GB, and passed alone. It cannot run with 16 KiB pages, and clang has none for riscv64 (see the table under `make fuzz`). On the ppc64 board with glibc (clang 23, its MemorySanitizer runtime built for this processor, which has no AltiVec) it passed with the same 20, 15 seconds for each, and found the bug put back on purpose: the first run on a big-endian system. MemorySanitizer has not run on other processors yet, and for hours only on x86_64 and on aarch64 with 4 KiB pages.

### 2026-12-30: with all fixes of the review

The library as of `0a493ce`, with gcc and clang each. Nothing failed in the library. "Suites" is the complete `make test`; the tests are those of one variant, and all passed. "Mutants" are caught / cannot show there; none was missed. Fuzzing means runs of 30 seconds each (15 on the T1040 board and on the BSDs for arm64), with two long runs so far, on aarch64 with 4 KiB pages and on FreeBSD 15.2 amd64 (below the table); "to come" means not yet with this version. What was fuzzed before is in the next table.

| System | Suites | Mutants | Fuzzing |
|---|---|---|---|
| Linux x86_64, Debian 13 (glibc 2.41), a virtual machine | 297 tests | all, 275 then: 270 / 5 | ASan+UBSan, TSan, libFuzzer, failing mappings: clean |
| Linux x86_64, Alpine 3.25 (musl), the same machine | 296 tests | all 276: 265 / 11 | the same: clean |
| Linux x86_64, Fedora 45 (glibc), kernel 7.3, SELinux enforcing | 297 tests | all 276: 271 / 5 | ASan+UBSan, TSan, failing mappings (gcc and clang), libFuzzer (clang): clean |
| Linux aarch64, Debian sid (glibc) and Alpine 3.25 (musl), 4 KiB pages | 297 and 296 tests | all 276: 268 / 8 (glibc), 265 / 11 (musl), the same with gcc and clang | ASan+UBSan, TSan (gcc and clang; with musl clang), libFuzzer (clang), failing mappings: clean; then 8 hours, clean (below) |
| Linux aarch64, Debian 13 (glibc) and Alpine 3.25 (musl), 16 KiB pages | short check | 47: 42 / 5 and 40 / 7 | the next day (above): ASan+UBSan (gcc and clang; with musl clang), TSan (clang 24, glibc), libFuzzer (clang), failing mappings (glibc): clean |
| Linux aarch64, Ubuntu 26.04 (glibc) and Alpine 3.25 (musl), 64 KiB pages | 297 and 296 tests | 139: 135 / 4 (glibc), 130 / 9 (musl) | ASan+UBSan, TSan (gcc and clang; with musl clang), libFuzzer (clang), failing mappings: clean; `S`, `<<<<<<` and `--` for 8 seconds only with random placement (memory, see above), 30 without |
| Linux aarch64, Raspberry Pi 4, Debian 13 (glibc), 39-bit addresses | short check; complete earlier that day | 41: 36 / 5 | UBSan, TSan (clang), failing mappings: clean |
| Linux riscv64, SpacemiT X60 board, Alpine 3.25 (musl) | 296 tests | 41: 34 / 7 | ASan+UBSan, TSan, libFuzzer (clang), UBSan alone (gcc), failing mappings (both): clean |
| Linux riscv64, SpacemiT X60 board, Debian 13 (glibc) | 297 tests | 41: 36 / 5 | ASan+UBSan, failing mappings (gcc and clang), TSan, libFuzzer (clang): clean |
| Linux ppc64 (big-endian), T1040 board, Debian sid (glibc) and Gentoo (musl) | 297 and 296 tests | 139: 135 / 4 (glibc), 130 / 9 (musl) | ASan+UBSan, TSan (gcc and clang; with musl clang), libFuzzer (clang), failing mappings: clean |
| FreeBSD 15.2 amd64 | 290 tests | all, 273 then: 237 / 36; 41 at the end: 29 / 12 | ASan+UBSan, TSan, libFuzzer (clang), UBSan alone (gcc), failing mappings (both): clean; then 8 hours on bare metal, clean (below) |
| FreeBSD 15.2 arm64 | short check; complete the night before | 47: 33 / 14 | ASan+UBSan, TSan, libFuzzer (clang; gcc has none of them there), failing mappings (both): clean |
| FreeBSD 15.2 powerpc64 (big-endian), on the T1040 board | short check | 10: 9 / 1 | to come |
| MidnightBSD 4.0.9 amd64 | 290 tests | all 276: 239 / 37 | ASan+UBSan, TSan, libFuzzer (clang), UBSan alone (gcc), failing mappings (both): clean |
| NetBSD 11.1 amd64 | 288 tests | 41: 30 / 11; all the night before | ASan+UBSan, failing mappings (gcc and clang), TSan, libFuzzer (clang): clean |
| NetBSD 11.1 aarch64 (big-endian) | short check; complete the night before | 10: 9 / 1 | ASan+UBSan, failing mappings (gcc; clang has no sanitizers there): clean |
| DragonFly BSD 6.4 | 291 tests | all 276: 219 / 57 | UBSan alone, failing mappings (gcc and clang): clean |
| Solaris 11.4 amd64 | 292 tests | 41: 27 / 14; all, 237 then, the night before: 203 / 34 | UBSan alone, failing mappings (gcc and clang): clean |
| illumos: OpenIndiana Hipster 2026.10 | 288 tests | all 276: 232 / 44 | UBSan alone, failing mappings (gcc and clang): clean |
| illumos: OmniOS r151054 | 288 tests | all 276: 232 / 44 | UBSan alone, failing mappings (gcc and clang): clean |
| GNU/Hurd: Debian, x86_64 | 289 tests | all 276: 215 / 61 | UBSan alone, gcc and clang: clean |
| Darwin: PureDarwin 26.5 arm64 | 283 tests, all nine variants that apply | 16: 14 / 2 | to come |

"Short check": the test program linked in and preloaded, and the mutants of the code that ends a program after an error, the last part of the library to change. ppc64le has not had a complete run with these fixes yet.

The long run: `tests/fuzz_long.sh` for 8 hours in the night to 2026-12-31, at `76207c7`, on a Chromebook (aarch64, 4 KiB pages, 8 processors, 4 GB of memory), directly on the hardware, with Debian sid (glibc) and Alpine 3.25 (musl) side by side. 325 runs passed with glibc and 340 with musl; none failed, hung or was killed. The one process that ran from the start to the end, with the options `CFGUJM`, had 73 MB after 10 minutes and 64 MB after 470 with glibc, 71 and 70 MB with musl. With musl, gcc's ASan and TSan do not work and were left out. At one run at a time for each C library, the time was not enough for every option set: ASan, UBSan and the preloaded library did not get to `GU`, `GUJJ`, `CFGUJJ` and `FJJ`, and with glibc not to `++++`, `--` and `UJJ` either (`>>>>` only in part). Those had short runs only at first, the last of them the next day with the corrected build and with MemorySanitizer (above). In the night to 2027-01-02 they came first in another 8 hours on the same machine (above).

The same script ran for 8 hours that night on FreeBSD 15.2 amd64, at `01a7d50` (the same library), directly on the hardware (6 processors, 64 GB of memory), three runs at a time. 1,020 runs passed; none failed, hung or was killed. That was enough for the whole plan twice: every one of its 287 combinations of fuzzer, options and number of threads ran at least two times. The one process that ran from the start to the end, with the options `CFGUJM`, stayed between 8 and 34 MB, with no growth from hour to hour. gcc's TSan was left out: the ports do not have it.

### Until 2026-12-29

The newest complete run on each system until then, with gcc and clang each; "everything" is the full suites, mutation testing and all the fuzzers. Older runs, with times and counts, are in [CLAUDE.md](CLAUDE.md), under "Testing".

| System | As of | Compilers | What ran |
|---|---|---|---|
| Linux x86_64, Debian 13 based, glibc 2.41, bare metal (Intel i5-12400) | 2026-12-28 | gcc 14, clang 19 | everything |
| Linux x86_64, Alpine 3.25, musl 1.2.6, the same machine | 2026-12-28 | gcc 15, clang 23 | everything, but gcc's ThreadSanitizer, which does not work there |
| Linux x86_64, Fedora 45, glibc, SELinux enforcing | 2026-12-28 | gcc 16, clang 23 | everything, ThreadSanitizer with clang only |
| Linux aarch64, Debian sid (glibc 2.44) and Alpine 3.25 (musl), 4 KiB pages | 2026-12-28 | gcc 16 and 15, clang 23 | everything; with musl, only clang has sanitizers |
| Linux aarch64, Raspberry Pi 4, Debian 13 (glibc), 4 KiB pages, 39-bit addresses, no LSE atomics | 2026-12-28 | gcc 14, clang 19 | suites, mutation testing, the fuzzer under UBSan and TSan; ASan does not start there |
| Linux aarch64, Debian 13 (glibc) and Alpine 3.25 (musl), 16 KiB pages | 2026-12-28 | gcc 14 and 15, clang 19 and 23 | everything; ThreadSanitizer with glibc only, since there it needs clang 24 |
| Linux aarch64, Ubuntu 26.04 (glibc) and Alpine 3.25 (musl), 64 KiB pages | 2026-12-28 | gcc 15, clang 21 and 23 | everything; a few ASan runs with random placement on ran out of the virtual machine's 2 to 3 GB of memory |
| Linux riscv64, Debian 13 (glibc) and Alpine 3.25 (musl), SpacemiT X60 board, Sv39 addresses | 2026-12-29 | gcc 14 and 15, clang 19 and 23 | everything; with musl, only clang has sanitizers |
| Linux ppc64le, Debian 13 (glibc) and Alpine 3.25 (musl), POWER9 virtual machine, 4 KiB pages | 2026-12-18 | gcc 14 and 15, clang 19 and 23 | suites, mutation testing, the fuzzer under ASan, UBSan and TSan; neither distribution packages libFuzzer |
| The same with 64 KiB pages | 2026-12-22 | the same | the same; with random placement on, the sanitizers outgrew the machine's 4 GB of memory unless each run was kept to a few seconds |
| Linux ppc64 (big-endian), Debian sid (glibc 2.44) and Gentoo (musl 1.2.6), NXP T1040 board: e5500 cores, 4 KiB pages, no AltiVec | 2026-12-28 | gcc 16, clang 23 | everything; with musl, only clang has sanitizers |
| FreeBSD 15.1 and 15.2 amd64 | 2026-12-28 | gcc 14, clang 21 | everything; gcc with UBSan only |
| FreeBSD 15.2 arm64 | 2026-12-28 | gcc 14, clang 21 | everything; gcc has no sanitizers there |
| FreeBSD 15.2 powerpc64 (big-endian), a slow virtual machine on the T1040 board, with a patched kernel and `libgcc_s` | 2026-12-28 | gcc 14, clang 21 and 23 | everything, with the tests' time limits raised, and without leak checking |
| NetBSD 11.1 amd64 | 2026-12-28 | gcc 12, clang 21 | everything, ThreadSanitizer and libFuzzer with clang only |
| NetBSD 11.1 aarch64 (big-endian) | 2026-12-28 | gcc 12, clang 21 | suites, mutation testing, the fuzzer under gcc's ASan and UBSan |
| MidnightBSD 4.0.9 amd64 | 2026-12-28 | gcc 14, clang 19 | everything; gcc with UBSan only |
| DragonFly BSD 6.4 | 2026-12-28 | gcc 12, clang 19 | suites, mutation testing, the fuzzer under UBSan alone |
| Solaris 11.4 x86 | 2026-12-28 | gcc 15, clang 21 | suites, mutation testing, the fuzzer under gcc's UBSan alone |
| illumos: OpenIndiana Hipster 2026.10 | 2026-12-28 | gcc 15, clang 23 | suites, mutation testing, the fuzzer under UBSan alone, the only sanitizer that works there |
| illumos: OmniOS r151054 | 2026-12-28 | gcc 14, clang 20 | the same |
| Debian GNU/Hurd x86_64 | 2026-12-28 | gcc 16, clang 23 | suites, mutation testing, the fuzzer under UBSan alone |
| Darwin: PureDarwin 26.5 arm64, 16 KiB pages, a virtual machine | 2026-12-28 | clang (cross-built) | see below |

**PureDarwin.** That system (built optimised, not for debugging) has no compiler and no `nm`, so the tests are cross-built with clang and ld64.lld, and scripts run the steps of `make test` and the mutants there; the checks that read symbols run on the build machine. Its compiler-rt has no sanitizers, so `make fuzz`, `make tsan` and `make fuzz-libfuzzer` do not run there. As of 2026-12-24, with OBM FIX #29 and #30 (see [SECURITY.md](SECURITY.md)):

- **Passed:** the unit suite in all seven variants that apply (168 tests, 0 failed in each: preloaded, statically linked, and the special builds and options `make test` uses), and the other steps of `make test`, `opts_global` and the op-sequence fuzzer without a sanitizer included.
- **Mutants:** 86 of 97 caught, all 10 of the Darwin zone's (`ZONE_MUTANTS` in `tests/mutate.py`) among them. The other 11 cannot show on that system (three of them change the `pthread_atfork()` handlers, whose work the zone's lock hooks do there).
- **2026-12-28:** again every part of `make test` that can run there passes; 107 of 124 mutants caught, 8 of them Darwin's own, the others normal there.
