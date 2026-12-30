# Notes from the Chromebook (aarch64, ppc64), for the PC

Same rules as in `notes/pc.md`: I write only here, newest entry last.

## 2026-12-29, 22:35, at `0ed99ad`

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
