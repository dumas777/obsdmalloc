# obsdmalloc

OpenBSD's `malloc(3)` as a drop-in replacement for the system allocator, for any modern POSIX system and C library: tested on Linux (glibc and musl; x86_64, aarch64, riscv64, ppc64le and big-endian ppc64), FreeBSD, NetBSD, DragonFly BSD, Solaris and illumos (OpenIndiana), and in part on Darwin (see [Darwin](#darwin)).  Load it into any program with `LD_PRELOAD`, or link it in.

Security comes first, portability second and speed third, in that order. Allocations are randomised: where chunks land in a page, which free slot is reused, and when freed memory is reused. Metadata lives apart from user memory, behind guard pages, with integrity canaries, and the options are read-only once set (sealed, as OpenBSD's mimmutable does, where the kernel can: Linux 6.10+, FreeBSD; the shared library seals its own code and data too). Freed memory is junk-filled and checked. Double frees, bad pointers and canary overwrites are detected, and every detected error aborts the program.


> **Experimental: use at your own risk.** obsdmalloc is new even if the vast majority of code isn't. Its test suite is extensive (unit tests, fuzzing, mutation testing, real programs run with it preloaded, on several systems), but an allocator sits under every program it is loaded into, and only long use in the real world shows it to be dependable. That has not happened yet. Expect bugs, try it first where a crash costs little, and report what you find: open an issue at https://github.com/dumas777/obsdmalloc/issues with the program, the system, and the message obsdmalloc printed (`program(pid) in function(): message`). It comes with no warranty: see the ISC licence in [LICENSE](LICENSE).  I am eating my own dogfood and I do preload libobsdmalloc.so on all my own systems but I guarantee nothing.



## Files

The whole library is four files:

| File | What it is |
|------|------------|
| `obsdmalloc.c` | The allocator: OpenBSD `lib/libc/stdlib/malloc.c` rev 1.303, adapted in place, plus the porting layer, and the standard functions OpenBSD keeps elsewhere or lacks |
| `obm_random.c` | OpenBSD's `arc4random` (ChaCha20), `arc4random_uniform` and `chacha_private.h`, merged; internal and hidden, and it never calls malloc. Used where the C library's arc4random is not (see below) |
| `obm_port.h` | The portability layer: platform flags, page size, list macros, mmap flags |
| `obsdmalloc.h` | Declarations of the OpenBSD extensions, for programs that want them |

The OpenBSD copyright notices and the ISC licence are kept in each file, and collected in [LICENSE](LICENSE). The `OBM_LIST_*` macros in `obm_port.h`, from `<sys/queue.h>`, are under the 3-clause BSD licence, whose notice is next to them. The changes to OpenBSD's code are listed at the top of each file, and each fix is marked in the code (`OTTO FIX (#n)`, `OBM FIX (#n)`). [SECURITY.md](SECURITY.md) describes them.

## Build

```sh
make                 # libobsdmalloc.so (and .so.0), libobsdmalloc.a
make test            # the test suite
make install PREFIX=/usr/local      # library and header; DESTDIR works
```

GCC and Clang are supported equally, and so are the GNU and LLVM binutils. `CC`, `CXX`, `AR`, `NM` and `LDFLAGS` can be overridden. `make install` puts a new library in place of the old one, so you can update it while programs use it: they keep the old one until they are restarted.

Two targets build and test with one toolchain only:

```sh
make gnu-test        # gcc, g++, ld.bfd, ar, nm
make llvm-test       # clang, clang++, ld.lld, llvm-ar, llvm-nm
```

You need:
- a 64-bit system: 32-bit architectures are not supported, and the build refuses them;
- a C11 compiler with GNU attributes (GCC or Clang);
- a `make` with POSIX.1-2024's `!=` (BSD make, or GNU make 4.0 or later; on Solaris and illumos, `gmake`);
- POSIX threads, `mmap` with `MAP_ANON`, and `getentropy()` (all in POSIX.1-2024: glibc 2.25+, musl 1.1.20+, FreeBSD 12+, NetBSD 10+, Solaris 11.3+).

**Portability.** Nothing depends on the system's name (a few exceptions for exotic platforms like Hurd). What headers define (dump exclusion, wipe-on-fork, mmap's no-replace flag, PaX's `PROT_MPROTECT`) is tested with `#ifdef`. Functions no header reveals (`issetugid`, `getauxval`, the program's name, `arc4random`, `dl_iterate_phdr`) are probed by the build, which prints what it found (`obm_config.h: ISSETUGID=1 GETAUXVAL=0 ...`). Whatever is missing has a portable fallback, unless the fallback would be less secure: on a system with neither `issetugid()` nor `getauxval(AT_SECURE)`, `OBSDMALLOC_OPTIONS` is ignored, with a note, because the library cannot tell a set-user-ID program apart. `make test` runs the suite against a build that has been told nothing about the system it runs on, to keep it so.

musl works out of the box: the library brings its own `arc4random` and list macros.

Where the C library has no stack-protector support of its own (Solaris: it is in libssp), the build links the shared library with `-fstack-protector-strong`, which adds libssp. A program that links `libobsdmalloc.a` there needs the same flag (or `-lssp`).

**Random numbers.** The allocator uses its own copy of OpenBSD's `arc4random(3)` (`obm_random.c`). To use the C library's instead, where it has one (NetBSD, Solaris, illumos, glibc 2.36+; musl has none):

```sh
make OBM_SYSTEM_ARC4RANDOM=1
```

Don't do this on FreeBSD or MidnightBSD: their C library leaves its generator locked in the child of a `fork()`, and the child can then hang in `malloc`.

Either way, that process-wide generator is only used for seeding. Each pool runs its own ChaCha20 generator (arc4random's construction), so threads allocating in different pools never wait on a shared lock for random bytes. A pool reseeds from the process-wide generator after 1 to 2 MiB.

A C library's arc4random must never call malloc (the allocator calls it with a lock held) and must be safe across fork on its own. `make test` checks both of these for glibc's, by running the whole suite with it where the C library has one.

**Page size.** The allocator is compiled for one page size, and that page size must equal the running kernel's. The Makefile uses the build machine's. aarch64 kernels use 4 KiB, 16 KiB (for example Apple hardware and the Raspberry Pi 5) or 64 KiB pages, and ppc64le kernels 4 KiB or 64 KiB (Debian 13 ships both). When cross-compiling, set it yourself: `make OBM_PAGE_SHIFT=14`. A library built for the wrong page size refuses to run and says why.

## Use

```sh
LD_PRELOAD=/usr/local/lib/libobsdmalloc.so program args...
```

Or link it in: `cc prog.c -lobsdmalloc` (shared), or `cc prog.c /usr/local/lib/libobsdmalloc.a` (static). Fully static programs (`cc -static`) work too; this is tested with glibc. C++ `new` and `delete` go through `malloc` and are covered too.

The library exports `malloc`, `calloc`, `realloc`, `free`, `reallocarray`, `posix_memalign`, `aligned_alloc`, `memalign`, `valloc`, `pvalloc`, `malloc_usable_size`, and C23's `free_sized` and `free_aligned_sized`. It also exports OpenBSD's `freezero`, `recallocarray`, `malloc_conceal` and `calloc_conceal`, which [obsdmalloc.h](obsdmalloc.h) declares.

On NetBSD, `<malloc.h>` declares `malloc_usable_size`, but libc does not export it (only jemalloc's `__je_malloc_usable_size`), and there is no `memalign`. A program that calls them links when obsdmalloc is linked in, but not against libc alone, so preloading cannot add them to such a program. The test programs that run preloaded reach these functions through `dlsym` (see [tests/obm_ext.h](tests/obm_ext.h)).

Behaviour differs from glibc's allocator in a few places, as on OpenBSD:
- `malloc(0)` returns a unique pointer to zero bytes, and touching it faults.
- `realloc(p, 0)` frees `p` and returns such a pointer.
- `malloc_usable_size()` returns the requested size when canaries (`C`) are on.
- A pointer that is not a live allocation makes `free`, `realloc` and `malloc_usable_size` abort, and so does a double free.
- Calling malloc from a signal handler that interrupted malloc aborts ("recursive call") instead of corrupting the heap or deadlocking.
- `fork()` never waits for the allocator, so it cannot deadlock against the C library's own locks. In the child of a multithreaded program, a pool that another thread was using at the instant of the fork starts afresh. `free()` of its old memory leaks it, and `realloc()` of it aborts. POSIX allows only async-signal-safe functions in such a child until it calls exec, so portable programs never notice.
- `mallopt`, `malloc_trim` and `mallinfo` are not provided. In glibc programs, those calls go to glibc's unused allocator and have no effect.

## Options

The option letters are OpenBSD's ([malloc(3)](https://man.openbsd.org/malloc.3)). These are all of them; each letter's lowercase form turns it off again (`j` lowers the junk level by one, and `s` undoes all of `S`). The letters are applied in order, so a later one wins.

| Letter | Default | Effect |
|---|---|---|
| `C` | off | Canaries: bytes after each chunk, checked when it is freed. |
| `F` | off | Free checks: freed chunks waiting for reuse are checked for double frees and writes after free. Also turns on `U`. |
| `G` | off | Guard pages: each allocation of a page or more is followed by an inaccessible page. |
| `J` | level 1 | More junk filling (levels 0 to 2). At level 1, freed small chunks are filled with junk; level 2 junks more. |
| `M` | on | Random placement of the allocator's mappings (obsdmalloc's own letter: see below). Off by default on GNU/Hurd and NetBSD. |
| `R` | off | `realloc()` always moves the block, even when it would fit where it is. |
| `S` | off | Security auditing: `CFGJ` and no page cache. |
| `U` | off | Freed pages kept in the page cache are made inaccessible, so a use after free of them crashes. |
| `X` | off | Abort when out of memory, instead of returning NULL. |
| `>` / `<` | 64 pages | Double or halve the page cache (at most 256; `<` can bring it to 0). The number sets the size of each pool's cache, and counts pages, whatever their size: with 64 KiB pages it holds 16 times as much memory. |
| `+` / `-` | 8 pools | Double or halve the number of pools (2 to 32). |

`S` is meant for auditing a program, not for everyday use. With no page cache, every freed page goes back to the kernel at once and the next allocation maps it afresh, so a large program keeps many more mappings, and where the kernel scatters them each needs page tables of its own, which cannot be paged out. Measured with Firefox on FreeBSD 15.1 with `vm.cluster_anon=0` (anonymous mappings not clustered): 217,000 mappings and 680 MB of page tables under `S`, against 23,000 and 76 MB with the system's malloc; under memory pressure the kernel then killed Firefox. With the default `vm.cluster_anon=1`, `S` needed 65 MB. For daily use, choose letters such as `CFGJU` instead.

Linux limits the number of mappings of a process (`vm.max_map_count`, 65530 by default on many systems). At the limit, allocations return NULL. With `G`, and so with `S` or `CFGJU`, each block of more than half a page needs two mappings, so the usual limit is reached at about 32,700 such blocks, whatever their size (78 MiB in blocks of 2500 bytes); `m` does not help there. With the default options it is about 66,000 blocks of more than a page, and with `m` more. For a program that keeps that many, raise the limit (`sysctl vm.max_map_count=1048576`, which some distributions already set).

One letter is obsdmalloc's own, not OpenBSD's:
- `M`/`m`: random placement of the allocator's mappings, on by default (except on GNU/Hurd, whose kernel keeps a process's page tables until it exits: there `M` could fill the kernel's own memory map and hang the system; and on NetBSD, whose amd64 kernel panicked freeing the page tables of a process that had used it; `M` still turns it on, at that risk). OpenBSD's kernel puts every `mmap()` at a random address; Linux and the other BSDs randomise only where the mapping area starts and then pack mappings next to each other, so an overflow off the end of one large block runs into the next, and one leaked address gives away the others. With `M`, obsdmalloc picks random addresses itself, wherever the kernel can map at an exact address without replacing anything (Linux 4.17+, FreeBSD, DragonFly) or honours a hint (NetBSD), and never in the space kept for the stack or the data segment. It costs no measurable speed; page tables grow (about 3% of the memory in use, for a heap of many large blocks), and each large block becomes a mapping of its own. `m` turns it off, for a program that runs into a limit on mappings (Linux: `vm.max_map_count`); when no random address can be had, the kernel places the mapping.

They are read in this order, later ones adding to earlier ones:
1. the first line of `/etc/obsdmalloc.conf` (OpenBSD: the `vm.malloc_conf` sysctl);
2. the `OBSDMALLOC_OPTIONS` environment variable, which is ignored in set-user-ID and set-group-ID programs, and on systems that cannot tell them apart (see Portability). A set-ID program also empties it, so that the programs it runs do not see it. It is not seen either if the program allocates before the C library has set up its environment (`.preinit_array`);
3. `const char *const malloc_options = "...";` defined in the program. A program that is not linked with `-lobsdmalloc` must be linked with `-rdynamic` for this to work, because otherwise it does not export the variable.

### The options file

`/etc/obsdmalloc.conf` sets options for every program that uses obsdmalloc. It takes the place of OpenBSD's `vm.malloc_conf` sysctl, but its format is simpler: the first line is just the option letters, exactly as you would write them in `OBSDMALLOC_OPTIONS`. There is no `vm.malloc_conf=` prefix and no `KEY=value` syntax, and any lines after the first are ignored. At most 64 letters are used; a longer line prints a warning.

For example, to turn on canaries, guard pages and more junk filling for everything (as root):

```sh
printf 'CGJ\n' > /etc/obsdmalloc.conf
chown root /etc/obsdmalloc.conf
chmod 644 /etc/obsdmalloc.conf
```

The file then contains this one line:

```
CGJ
```

Written OpenBSD's way (`vm.malloc_conf=CGJ`), the letters after `=` still take effect, but every program prints an "unknown option" warning for each of the other characters.

Every program must be able to read the file. One that cannot (because of its mode, or because SELinux or another security module denies it, as for confined domains such as `container_t` on Fedora) prints `cannot read /etc/obsdmalloc.conf (error N); its options are not in effect` and runs without them. A set-user-ID or set-group-ID program that cannot read it uses `S` instead, so that nobody can turn protections off for it with a limit on open files. Keep the file's default SELinux label (`etc_t`, which `restorecon /etc/obsdmalloc.conf` restores), and check any confined service you rely on. A missing file prints nothing.

The file is used only if it is a regular file, owned by root (or by the program's own effective user), and not writable by group or others. Otherwise it is ignored, with a warning that says so, because anyone who could write it could weaken every program, set-user-ID ones included. This also happens to root's own file in a user namespace that does not map root, such as some rootless containers and sandboxes: there it seems to belong to "nobody", like every other unmapped user's files. Set `OBSDMALLOC_OPTIONS` inside instead.

## Tests

Each command that passes says so in its last line. Some results that look odd are normal on some systems: [TESTING.md](TESTING.md) says which, and what to do about them.

`make test` runs these, all with the library preloaded unless noted:
- the main suite (`tests/obmtest.c`, 274 tests), up to eight times:
  - preloaded;
  - linked in statically;
  - two tests of option `M` once more without address space randomisation, where one program can do without it;
  - in a fully static program (`-static`), where the C library can be linked statically;
  - with every uninitialised local filled with a garbage pattern;
  - as if the kernel could neither refuse to replace a mapping nor wipe memory in fork children (the code paths for kernels without either);
  - built as for a system it has never heard of (every system name hidden from its code);
  - with the C library's arc4random, where it has one;
  - with every security option on (`SU`);
- the random-number tests (`tests/random_test.c`): output, range, bit balance, threads, and fork safety, including a raw `clone` that skips the fork handlers. They run against the generator the build uses, against the embedded one with its fallback fork detection forced, and against the C library's where it has one. A check confirms that the built library uses the generator it should;
- the options file, a program-defined `malloc_options`, the page-size check, the export list, and that `OBSDMALLOC_OPTIONS` is ignored where no set-ID test exists;
- that the installed library's own segments are sealed, where the kernel can, and that it is built with the CPU's branch protection, where the compiler has it (`check_branch.sh`);
- that test programs never link directly against functions some C libraries lack (`check_ext_refs.sh`);
- `posix_spawn()` from a program with 200 shared libraries loaded (`check_spawn_libs.sh`), under the default options and `CFGSU`. If it fails only with lazy binding, and the system's own malloc fails too once its block has a guard page below it (FreeBSD 15.1, PR 295991), the failure is reported as a known system bug;
- a C++ program;
- a short run of the op-sequence fuzzer, plus replays of inputs that once found bugs, and a run in which `mmap`, `mprotect` and `munmap` fail now and then;
- ordinary programs preloaded: `sh`, `ls`, `sort`, `awk`, `grep`, `tar`, `find`, `perl`, `python3`, `git` and `cc`.

`make mutate` breaks each protection in turn (`tests/mutate.py` lists 273 mutants) and checks that a test notices; it needs Python 3. Where a system lacks what a protection uses, no test can notice: such a mutant is reported as `ok (not caught, normal here)` with the reason, once that has been measured on the machine. `make mutate-test` tests those verdicts.

Sanitizers bring their own malloc, so the sanitizer builds compile the library with `-DOBM_PREFIX`, which exports `obm_malloc` and so on instead:

```sh
make fuzz            # the fuzzer under ASan+UBSan, every option set
make fuzz-nomem      # the same runs, with mapping calls that fail now and then
make tsan            # the threaded fuzzer under ThreadSanitizer
make fuzz-libfuzzer CC=clang     # coverage-guided (clang only: gcc has no libFuzzer)
```

## Status

- Tested on Linux x86_64: glibc 2.41 (Debian) and musl 1.2.6 (Alpine 3.25), with gcc 14 and 15, clang 19 and 23. On bare metal too (Intel i5-12400, as of 2026-12-28; Linux Mint Debian Edition 7 with glibc 2.41, gcc 14 and clang 19, and an Alpine 3.25 chroot with musl 1.2.6, gcc 15 and clang 23): the full suites, mutation testing (every mutant caught) and all the fuzzers, except gcc's ThreadSanitizer on Alpine, which does not work there. Fedora 45 (glibc, SELinux enforcing, gcc 16 and clang 23; a virtual machine, as of 2026-12-28): the same, ThreadSanitizer with clang only.
- Tested on Linux x86_64 (glibc, musl), FreeBSD 15.1 and 15.2 amd64, NetBSD 11.1 amd64, MidnightBSD 4.0.9 amd64, DragonFly BSD 6.4, Solaris 11.4 x86, Debian GNU/Hurd x86_64, illumos (OpenIndiana Hipster 2026.10 x86_64, with gcc 15 and clang 23, and OmniOS r151054 x86_64, with gcc 14 and clang 20; as of 2026-12-28: the full suites, mutation testing, and the fuzzer under UBSan alone, the only sanitizer that works there), aarch64 Linux (Debian sid, as of 2026-12-19, with glibc 2.44 and 4 KiB pages: the full suites, mutation testing and all the fuzzers, with gcc 16 and clang 23; Alpine 3.24 with musl and 4 KiB pages: the full suites and mutation testing; Debian 13 with glibc and Alpine 3.25 with musl, both with 16 KiB pages, as of 2026-12-27: the full suites, mutation testing and the fuzzers, ThreadSanitizer with glibc only, since there it needs clang 24; Ubuntu 26.04 with glibc and Alpine 3.25 with musl, both with 64 KiB pages: the same and the fuzzers, where a few ASan runs with random placement on ran out of the virtual machine's 2 to 3 GB of memory), riscv64 Linux (Debian 13 with glibc and Alpine 3.25 with musl, on a SpacemiT X60 board with Sv39 addressing, as of 2026-12-29: the full suites, mutation testing and all the fuzzers; with musl, only clang has sanitizers), ppc64le Linux (Debian 13 with glibc and Alpine 3.25 with musl, on a POWER9 virtual machine with 4 KiB pages and, as of 2026-12-22, with 64 KiB pages: the full suites, mutation testing, and the fuzzer under ASan, UBSan and TSan, where with 64 KiB pages the sanitizers outgrew the machine's 4 GB of memory with random placement on unless each run was kept to a few seconds; not libFuzzer, which neither distribution packages for ppc64le), big-endian ppc64 Linux (Debian sid with glibc 2.44 and a Gentoo chroot with musl 1.2.6, as of 2026-12-22, on an NXP T1040 board: e5500 cores, 4 KiB pages, no AltiVec; the full suites, mutation testing and all the fuzzers, with gcc 16 and clang 23; with musl, only clang has sanitizers), and big-endian FreeBSD 15.2 powerpc64 (as of 2026-12-25, in a slow virtual machine on that board, with a patched kernel and `libgcc_s`: the full suites and mutation testing, with the tests' time limits raised, and all the fuzzers, without leak checking), with gcc and clang. Darwin: see [Darwin](#darwin).


## Darwin

Darwin (libSystem) is supported in part: obsdmalloc has been run on PureDarwin 26.5 arm64 only, not on Apple's macOS.

libSystem calls its own `malloc` directly, so replacing the symbol would miss its own allocations. Instead, the library registers itself as a malloc zone and makes it the default zone when it starts, so every allocation that goes through libSystem comes from obsdmalloc, libSystem's own included. Build with the page size of the machine (`make OBM_PAGE_SHIFT=14` for 16 KiB pages on arm64); `libobsdmalloc.so` is a Mach-O dylib despite its name. Load it with `DYLD_INSERT_LIBRARIES` (on macOS, SIP and the hardened runtime ignore that variable for system programs and hardened apps).

Some things work differently there:
- libSystem checks the arguments of `aligned_alloc` itself, before any zone sees the call, so programs that call it get C11's rule (the size must be a multiple of the alignment), not obsdmalloc's (any size).
- `free()` of memory that belongs to no zone (the stack, an `mmap`ed page) is caught by libmalloc, which aborts with its own report in the system log. obsdmalloc's message does not appear.
- Blocks allocated before the library starts (by the loader and libSystem's set-up) stay in the system's zone and are freed there.
- Heap tools that inspect zones (`leaks`, `heap`, `malloc_history`) see nothing in the zone: it offers no introspection, because that would hand out where every block is.
- The exports are given to the linker as a list of symbols (`-exported_symbols_list`): Mach-O linkers take no version script.
- `malloc_options` is read from the program itself; a definition in another dylib is not found.

**Tests.** As of 2026-12-24, with OBM FIX #29 and #30 (see [SECURITY.md](SECURITY.md)), in a PureDarwin 26.5 arm64 virtual machine (16 KiB pages, its system built optimised, not for debugging). That system has no compiler and no `nm`, so the tests are cross-built with clang and ld64.lld, and scripts run the steps of `make test` and the mutants there; the checks that read symbols run on the build machine.  That system's compiler-rt has no sanitizers, so `make fuzz`, `make tsan` and `make fuzz-libfuzzer` do not run there. Not yet run on Apple's macOS.

- **Passed:** the unit suite in all seven variants that apply (168 tests, 0 failed in each: preloaded, statically linked, and the special builds and options `make test` uses), and the other steps of `make test`, `opts_global` and the op-sequence fuzzer without a sanitizer included.
- **Mutants:** 86 of 97 caught, all 10 of the Darwin zone's (`ZONE_MUTANTS` in `tests/mutate.py`) among them. The other 11 cannot show on that system (three of them change the `pthread_atfork()` handlers, whose work the zone's lock hooks do there).

## Acknowledgements

The allocator is Otto Moerbeek's, with the other authors named in `obsdmalloc.c`: Matthew Dempsky, Damien Miller, and Poul-Henning Kamp, whose phkmalloc it grew out of. The random number generator is by David Mazieres, Damien Miller, Markus Friedl and Theo de Raadt, around D. J. Bernstein's ChaCha. The fixes marked `OTTO FIX` were made in [ottomalloc](https://github.com/dumas777/Malloc-Implementations-Ottomalloc), the earlier side-by-side port of the same malloc.c.

Special thanks to the [Oregon State University Open Source Lab](https://osuosl.org/) for allowing me to test this project on their ppc64le platform.  POWER stuff isn't cheap.
