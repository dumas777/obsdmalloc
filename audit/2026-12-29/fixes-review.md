# Security review of the fixes OBM 37 to OBM 42, 2026-12-29

**Reviewed:** the changes to `obsdmalloc.c` and `obm_port.h` since the audit in [README.md](README.md): OBM 37 to OBM 41 (commit `18a7cb8`), which fix its five findings, and OBM 42, reviewed before it was pushed.
**By:** Claude (Opus 5.6), at the owner's request, in two passes: one by the session that wrote OBM 42, and one by a second instance that saw only the code and what the fixes claim. Claude also wrote the fixes, so this is not an outside review.
**Status:** all four findings are fixed, as OBM 43 to OBM 46 in [SECURITY.md](../../SECURITY.md). The second instance then checked the fixes, and found nothing more in their final version.

## Result

No memory corruption was found, and no lost page that is handed out again. Nothing was wrong with OBM 42 itself. The first pass found no flaw; the second found these, and each was reproduced before it was fixed.

| # | Severity | Finding | Fixed as |
|---|----------|---------|----------|
| 1 | Low (hardening) | After a shrink that failed at the limit on mappings, a later `realloc()` could leave the old canary readable, and good for a forgery (from OBM 38; options `C` and `G` together) | OBM 43 |
| 2 | Low | In a fork child that lost a pool, `freezero()` with a wrong pointer or size overwrote live memory with zeros (from OBM 39) | OBM 44 |
| 3 | Informational | With `C`, a double free was reported as "canary corrupted" (from OBM 40) | OBM 46 |
| 4 | Informational | A small allocation that failed could leave an `errno` other than `ENOMEM` | OBM 45 |

**The fixes were reviewed too.** The second instance checked OBM 43 to OBM 46 before they were published. OBM 43, 45 and 46 were right. OBM 44 was not complete: it asked whether the bytes belong to a pool's blocks, but not whether they belong to its own records. A stale pointer whose memory the kernel had since given to a pool's table of blocks could still wipe that table in such a fork child, after which double frees went unnoticed (shown with option `m`). The check now covers the records as well. To confirm it, a program recorded every mapping the library makes, and after 40,000 mixed operations asked the check about each page that held data: with nine option sets, the only ones it did not know were those of the random state, which exists before any block does. (Before the change it missed 277 pages with the default options.)

**Finding 1 in steps** (x86_64 Linux, at the kernel's real limit): `p = malloc(8 pages)`; `realloc(p, 2 pages + 100)` while no page can be closed, so the block keeps its pages and gets a canary in the middle of them; `realloc(p, 4 pages)` once pages can be closed again. The 32 canary bytes are now data. After another `realloc(p, 2 pages + 100)` the same canary is valid again, and an overflow that writes those bytes is not noticed. The fix hides the old canary before anything else changes.

## What was checked

**The first audit's reproducers** (`run.sh`), on x86_64 Debian 13, Linux 6.12, gcc: findings 1 to 4 no longer show. Finding 5 needs root and was not run again; `make test` covers it (`conf_*`).

**The real limit on mappings (OBM 38).** That machine allows 1,048,576 mappings, so `run.sh` never reaches the limit there. With all but about 20,000 used up beforehand:

| Options, test | Before the fixes (`3f18e10`) | Now |
|---|---|---|
| `G`, `CFGJU`, `S`: allocate until refused | aborts in `malloc()` | `NULL`, after the same number of blocks |
| `M`, `U`: free 40,000 blocks | aborts in `free()` | all freed |
| `CFGSU`: free 40,000 blocks | aborts in `malloc()` | all freed |

**Can `madvise()` reach memory that is not lost? (OBM 38, OBM 42)** No. It gets exactly the range whose `munmap()` was just refused, and a refused `munmap()` leaves the range mapped, so nothing else can have taken its place. Lost pages are in no cache and in no table, and new mappings never replace existing ones.

**Can a cleared secret come back? (OBM 42)** No. `MADV_FREE` lets the system drop a page without writing it to swap. An older copy in swap would then be dangerous, but the kernels drop that copy too. They also skip locked pages, and pages still shared after a `fork()`. This is from their sources: FreeBSD (`vm_object_madvise()`), NetBSD (`uvm_map_clean()`), DragonFly (`vm_object_madvise()`), illumos (`anon_disclaim()`). On Solaris 11.4 it was measured later that day: pages written to swap, then cleared and given up, read as zeros. Darwin was not checked. `freezero()` clears the block itself before any of this, and does not rely on the system for it.

**Can a bad size get past `recallocarray()`'s check? (OBM 38)** Its test `r->req != oldsize + 1` wraps for `SIZE_MAX` and then matches a block without a recorded request. That skips only the check for a size that is too small: one that is too large has already aborted by then.

**The options file (OBM 41).** The buffer holds one letter more than may be used, plus the end of the string; what is read is limited to that. The warnings contain only the program's name, the fixed path and an error number.

## Known and accepted

- **`free()` does not wipe, and lost pages are no exception.** On systems where `MADV_FREE` works lazily (FreeBSD, DragonFly), a stale pointer into a lost block can read the old contents until the system takes the page. `freezero()` and `malloc_conceal()` blocks are cleared.
- **Lost pages stay accessible, even with `U`.** Closing them with `mprotect()` would split mappings again, at the very limit that caused the loss.
- **In a fork child that lost a pool, a wrong `freezero()` can still clear memory of that lost pool**, since its records cannot be trusted. The same goes for a stale pointer whose memory now belongs to something outside the allocator, such as a thread's stack. Memory of the child's own pools is safe since OBM 44, with one theoretical exception: in a child with several threads, another thread may map a page for a pool that has just been asked.
- **On the BSDs, `munmap()` hardly ever fails**, so OBM 42 matters there mostly in tests.

## Added later that day

Testing on Solaris and illumos found two more problems, both fixed and listed in [SECURITY.md](../../SECURITY.md). This review had missed them:

- **OBM 47:** the order of the two `madvise()` calls in OBM 42 wrote the pages to swap there instead of dropping them.
- **OBM 48:** in programs with threads on illumos, the library did not use the thread's own `errno`. This is older than the reviewed fixes. The review looked at the code, not at what each system's headers make of it.

Porting these fixes to [ottomalloc](https://github.com/dumas777/Malloc-Implementations-Ottomalloc) brought another review, by another independent instance of the same model. It found no memory corruption, no use of lost pages and no block without its guard page, but two gaps in the fixes above, both in code that comes from OpenBSD:

- **OBM 49:** OBM 40 and 43 missed one place where a canary stayed readable: a block that `realloc()` had resized to just under a page.
- **OBM 50:** where `munmap()` is refused (OBM 38), `freezero()` of a part of a `malloc_conceal()` block left the rest of it readable.
