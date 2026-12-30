# Security audit, 2026-12-29

**Also here:** the reviews that followed it, of these fixes ([fixes-review.md](fixes-review.md)) and of all the code ([full-review.md](full-review.md)), and what the tests of the new `fork()` code showed on other machines ([fork-tests-aarch64.md](fork-tests-aarch64.md)).

**Audited:** branch `hardening-and-speed` at `369c7e5`. Line numbers are from that commit; `62905ea` and `fc79347` after it change only documentation.
**By:** Claude (Opus 5.6), at the owner's request.
**Status:** all five findings are fixed on the branch, as OBM 37 to OBM 41 (findings 1 to 5, in that order) in [SECURITY.md](../../SECURITY.md). Those fixes were reviewed in turn, which found one more flaw and three smaller things: [fixes-review.md](fixes-review.md). The text below describes the code as it was audited.

No memory corruption was found in the allocator. The findings are protections that are silently missing or incomplete, and aborts at a kernel limit. All five are also in the code of `master` (`3b143c3`), by reading; none was introduced by this branch.

| # | Severity | Finding |
|---|----------|---------|
| 1 | Medium (hardening) | Sealing is left out of the build, silently, when the kernel headers are older than Linux 6.10 |
| 2 | Medium (availability) | At Linux's limit on mappings, `malloc()` and `free()` abort the process |
| 3 | Low | `freezero()` does not clear a block in a fork child whose pool was busy at the fork |
| 4 | Low (hardening) | A freed block's canary can be read by the next owner of its memory, and is valid again later |
| 5 | Low (hardening) | The options file can be ignored, or cut short, without a warning |

## Reproduce

Linux only. Finding 5 needs root, `setpriv` and `unshare`; it uses an options file in a temporary directory, not the one in `/etc`.

```sh
make && ./audit/2026-12-29/run.sh
```

Each line says `present` or `not seen`, and the script exits 0 once nothing is present. Findings 3 and 4 depend on chance, so one `not seen` does not prove a fix. On the audit machine (x86_64, 2 CPUs, Linux 6.18, Ubuntu 24.04 with gcc 13.3 and 6.8 headers, `vm.max_map_count` 65530):

```
1 sealed                     present   rw-p -> writable: ALLOWED
2 malloc aborts, G           present   ABORTED in malloc(), call 32736
2 malloc aborts, CFGJU       present   ABORTED in malloc(), call 32736
2 malloc aborts, mCFGJU      present   ABORTED in malloc(), call 32744
2 malloc aborts, S           present   ABORTED in malloc(), call 32744
2 free aborts, defaults      present   ABORTED in free(), call 1451
3 freezero in a fork child   present   secret readable after freezero() in 42 of 60 fork children
4 canary, C, 200 bytes       present   undetected in 12 of 17 runs that reused the slot
4 canary, CFGU, 200 bytes    present   undetected in 8 of 12 runs that reused the slot
4 canary, CFGJU, 200 bytes   not seen  undetected in 0 of 20 runs that reused the slot
4 canary, C, 5000 bytes      present   undetected in 30 of 30 runs that reused the slot
5 conf, plain                not seen  in effect
5 conf, user namespace       present   not in effect, no warning
5 conf, over 15 letters      present   not in effect, no warning
5 conf, group-writable       present   not in effect, no warning
```

## Findings

The suggested fixes are untested, except where it says otherwise.

### 1. Sealing is left out of the build when the headers are old

`obsdmalloc.c:814` (`obm_seal()`) and `:4264` (`obm_seal_library()`) are compiled only `#if defined(SYS_mseal)`, which comes from the build machine's kernel headers. Headers older than Linux 6.10 lack it, whatever kernel runs. Ubuntu 24.04's are 6.8, and its library ran unsealed on a 6.18 kernel whose `mseal(2)` works: `mprotect()` made every segment of the library writable, code included. OBM 16, 31 and 33 then do nothing on Linux.

Nothing says so. The build prints no message, and `library_sealed` and `static_sealed` skip with "no mseal, no PROT_MAX, or a sandbox refuses it", which reads as a property of the system rather than of the build. SECURITY.md's limits name the kernel, a sandbox and other systems, not the headers.

**Fix:** where `__linux__` is defined and `SYS_mseal` is not, define it: 462 on most architectures, but not on Alpha or MIPS. An older kernel answers ENOSYS, which `obm_seal()` already accepts. *Tested:* with `CC="cc -DSYS_mseal=462"` every segment was sealed and `make test` passed. Mind `OBM_TEST_UNKNOWN_OS`, which undefines `__linux__`.

**Also:** have the build say when sealing is not compiled in, and have the tests fail, not skip, when the kernel can seal (ask it directly, as `sealed.c` does) and the library did not.

### 2. At the limit on mappings, the library aborts the process

Linux allows a process 65530 mappings by default (`vm.max_map_count`). Past that, `mmap()`, and any `mprotect()` or `munmap()` that splits a mapping, fails with ENOMEM. Several callers treat that as fatal.

- **`malloc()` with `G` or `S`:** closing the guard page fails, and `obsdmalloc.c:2908` calls `wrterror("mprotect")`. This happens at about 32,700 live blocks of more than 2 KiB, 78 MiB in all at 2500 bytes each. The README's letters for daily use, `CFGJU`, include `G`. Option `m` does not help, since each block still needs two mappings. A server that holds a buffer per connection could be driven there from outside.
- **`free()` with the default options:** unmapping a page from the middle of a batch of chunk pages splits it, and `unmap()` (`:2371` to `:2411`) calls `wrterror("munmap ...")`. The program had handled `malloc()` returning NULL correctly, and was then aborted by an ordinary `free()`.
- **`malloc()` with the default options** returns NULL at about 66,000 live blocks of 5000 bytes or more; with `m`, or with glibc's malloc, 80,000 were fine. The README says of option `M` that "allocations never fail for want of one" (a random address). They do: at the limit the fallback `mmap()` fails too.

By reading, the same applies to the `mprotect()` in `orealloc()`'s shrink path (`:3542`) and `omemalign()` (`:3954`), and the `munmap()` calls in `mapalign()` (from `:3863`).

**Fix:** when the guard page cannot be closed, undo the allocation and return NULL with ENOMEM; when a block shrinks, keep it as it was. When `munmap()` fails with ENOMEM, clear the memory if asked to and keep the pages (in the cache, or leaked) instead of aborting. OBM 35 and 36 already do this for nearby cases. Correct the README, and give the numbers for `G` there.

### 3. `freezero()` in a fork child may clear nothing

A fork child sets aside pools that were busy at the fork, and `free()` leaks their blocks. `ofree()` returns early for these (`:3211`), before it looks at `clear`, so `freezero()` leaves the secret in memory and reports nothing. With 16 threads busy in malloc on 2 CPUs, the secret was readable afterwards in 14 to 45 of 60 children, over six runs; with 2 or 8 threads, in none of 60. SECURITY.md documents the leak, but not that `freezero()` does not clear.

By reading, `free()` of a `malloc_conceal()` block, which is always meant to be cleared, has the same gap when pool 0 was busy. That was not reproduced.

**Fix:** in the early return, clear `argsz` bytes when `clear` is set. The size is the caller's and cannot be checked without the pool's metadata, but it is what `freezero()`'s contract gives. A concealed block's size is not known there: document that.

POSIX allows only async-signal-safe calls in such a child, so portable programs are not affected; the library supports allocating there all the same.

### 4. A freed block's canary is readable by its next owner

A canary byte depends only on its address and the process's key, so it is the same each time a block of the same size is at that address. When a block is freed at junk level 0 or 1, its canary is not overwritten: `junk_free()` (called at `:3307` for chunks) writes only a few words. A later, larger request served from the same memory gets the old canary as uninitialised data.

`canary_reuse.c` reads it that way, frees the block, gets the address again with the first size, and overflows with the bytes it read: not detected. For chunks (200 bytes in a 224-byte slot) this worked in about half to three quarters of the runs that reused the slot; for blocks of 5000 bytes, through the page cache, in 30 of 30. With `J` (level 2), which `S` includes, the whole block is junked, and it never worked (tried with `CJ` and `CFGJU`).

SECURITY.md says "Since OBM 9, no canary byte becomes readable data through the allocator." OBM 9 covers `realloc()` only. To use this, an attacker needs a program that both discloses uninitialised heap memory and overflows, hence Low.

**Fix:** when canaries are on, overwrite the canary when the block is freed, after it is checked and before `junk_free()`, as `hide_canary()` does for `realloc()`. Large blocks need the same before they go to the page cache.

### 5. The options file can be dropped without a warning

`obm_read_conf()` warns when it cannot read the file, because "its options, often security options, must not vanish without a word". Three other cases say nothing:

- **In a user namespace** where root is not mapped, as rootless containers and some sandboxes use, root's file belongs to uid 65534. That is neither 0 nor the effective uid (`:429`), so the file is ignored. Not documented.
- **More than 15 letters:** the buffer is `char b[16]` (`:2029`), and the rest is cut off. Not documented.
- **Wrong owner or mode**, for example 664 from a root shell with umask 002. The README documents that this is silent; a warning would be better.

**Fix:** print a warning in all three. Do not accept uid 65534 as root: in a namespace, any unmapped user's file looks like that.

## Noted, not counted

- With `C`, a request of 2049 to 4095 bytes is moved to the end of its page and has no canary. The up to 15 bytes of padding after it can be overwritten unnoticed, with `S` too. The overflow reaches only padding. This is upstream's layout.
- `clang --analyze` gives three warnings (a division by zero at `:2828`, null pointers at `:3279` and `:3474`). All three are false positives.

## What was checked

- All of `obsdmalloc.c`, `obm_random.c` and `obm_port.h`, and the library's part of the Makefile, by reading, with the branch's changes against `master` reviewed separately.
- `make test`: passed, both as built here (unsealed) and with sealing compiled in.
- The guard pages that now stay closed in the cache, with a separate checker (contents, `calloc()` zeroing, alignment, guard pages closed): 21 option sets, 1 and 4 threads, nothing found.
- `make fuzz` (12 seconds per run) and `make tsan` (60 seconds per run), gcc: nothing found.

**Not covered:** everything was run on x86_64 Linux with glibc only. The code for the BSDs, Solaris, Hurd and Darwin was read, not run. `CLAUDE.md` was not read, by the owner's request; SECURITY.md and the README were read only after the findings were settled.
