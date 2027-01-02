#!/usr/bin/env python3
"""Mutation checks for obsdmalloc: break one protection at a time and make
sure a test notices.

    make mutate                     every mutant
    make mutate MUTANTS="atfork"    only these (space-separated names)

Each mutant is one or more exact text replacements in obsdmalloc.c,
obm_random.c or obm_port.h, or for "ext_refs" in tests/obm_ext.h (each must
match exactly once, so a mutant that no longer applies fails loudly instead
of silently testing nothing).  The mutated library is built in
tests/mutants/, and the named check must FAIL against it.  Run from the top
of the checkout after "make all" and the test programs (the Makefile target
does that).  CC, AR, OBM_PAGE_SHIFT and TEST_DL (the Makefile's probe:
"-ldl" where libdl exists, else empty) come from the environment.

Some mutants cannot be caught on some systems, because the code they
break never acts there.  Such a survivor is reported as "ok (not caught,
normal here)" with the reason, and is no failure, but only where the
reason is measured on this machine (NORMAL, below).  "NOT CAUGHT" is
always a failure.  tests/mutate_test.py (make mutate-test) tests this.
"""
import os
import shlex
import subprocess
import sys
import threading

REPO = os.getcwd()
OUT = os.path.join(REPO, 'tests', 'mutants')
CC = shlex.split(os.environ.get('CC', 'cc'))
PAGE_SHIFT = os.environ.get('OBM_PAGE_SHIFT', '12')
# For the page-size check: a size this system does not have, and what the
# linker needs for it (the Makefile's probe: GNU/Hurd's loader kills a
# program or library with 8K-aligned data otherwise).
WRONG_SHIFT = '13' if PAGE_SHIFT == '12' else '12'
WRONG_LDFLAGS = shlex.split(os.environ.get('OBM_WRONG_LDFLAGS', ''))
# NetBSD has no libdl (dlopen is in libc): "-ldl" there failed to link
# (2026-12-07).  Unset (run by hand): -ldl, as before.
TEST_DL = shlex.split(os.environ.get('TEST_DL', '-ldl'))
# As the Makefile's TEST_NOCONF: never the system's options file (an
# administrator's CFGSU changes what tests see).
NOCONF = ['-DOBM_MALLOC_CONF="/dev/null/obsdmalloc.conf"']
LIB_FLAGS = ['-O2', '-g', '-std=gnu11', '-fPIC', '-fvisibility=hidden',
             '-fno-strict-aliasing', '-fno-builtin',
             '-DOBM_PAGE_SHIFT=' + PAGE_SHIFT, '-I' + REPO] + NOCONF
# _POSIX_PTHREAD_SEMANTICS as in the Makefile's TEST_CFLAGS: POSIX
# getpwnam_r() on illumos, not the draft one; _REENTRANT: a thread's own
# errno there
TEST_FLAGS = ['-O2', '-std=gnu11', '-fno-builtin', '-D_GNU_SOURCE',
              '-D_POSIX_PTHREAD_SEMANTICS', '-D_REENTRANT', '-w']
# the embedded generator, also in a build that chose the C library's
EMBRANDOM = ['-DOBM_SYSTEM_ARC4RANDOM=0']
# obm_random.c: a fork child's generator is cleared, by the fork handler, and
# by the check of the process ID
GENERATOR_FORKED = '\t} else {\n\t\t_rs_forget();\n'
GENERATOR_NOTICED = '\t\trs_pid = pid;\n\t\t_rs_forget();\n'
HINTONLY = ['-DOBM_NO_NOREPLACE', '-DOBM_RANDOM_FALLBACK']
NOSETUGID = ['-DOBM_TEST_UNKNOWN_OS', '-DOBM_HAVE_ISSETUGID=0',
             '-DOBM_HAVE_GETAUXVAL=0']

# For the two randmap_stack_* mutants.  So that the cut acts on every run,
# the range is set to run from above the data segment's space (or half the
# stack's address, the higher) to just above the stack, wherever that
# leaves room for the stack's growth space; else the range is kept.
# Before, it was the kernel's "maps low" one, from its mappings to the top,
# which does not always hold the stack:
# - on a riscv64 Sv39 board, whose stack and mmap base are randomised by
#   only about 1 GiB each, the stack lay nearer that range's bottom, or
#   above its top, in about 1 run of 3 (randmap_stack_growth, 15 of 40 not
#   caught; changed on 2026-12-16);
# - on x86_64 Linux it lies in the last 64 MiB below 2^47, above that
#   range's top, in about 1 run of 270, and always without ASLR
#   (randmap_stack_in_range, 1 of 300 not caught; changed on 2026-12-23).
# On FreeBSD 15 amd64 the stack lies just above the data segment's space,
# so there is no such room: neither is caught there, as before (a range from
# half the stack's address failed the test without the mutation too).
STACK_CUT = '\tobm_range_avoid_stack(&lo, &hi, here, gap, wsz);\n'
STACK_RANGE = (
    '\t{\n'
    '\t\tuintptr_t l = db > here / 2 ? db : here / 2;\n'
    '\n'
    '\t\tl = (l + wsz - 1) & ~(wsz - 1);\n'
    '\t\tif (here > l && here - l > gap + 8 * wsz) {\n'
    '\t\t\tlo = l;\n'
    '\t\t\thi = (here + 4 * wsz) & ~(wsz - 1);\n'
    '\t\t}\n'
    '\t}\n')

# name, file, [(old, new), ...], check, extra compiler flags
# check: "runner:t1,t2"   tests/obmtest -t ..., library preloaded
#        "static:t1,t2"   tests/obmtest.c linked with the mutant objects
#        "static_nopie:t1,t2"  the same, then again as a non-PIE program:
#                         caught if either fails
#        "static_noaslr:t1,t2"  the static test, then again without address
#                         space randomisation (tests/noaslr.sh)
#        "fuzz"           tests/fuzz_ops, 8 s, options "" and "C"
#        "pagesize"       tests/check_pagesize.sh, the library built for the
#                         wrong page size
#        "conf", "opts_global", "exports", "build", "random",
#        "random_fallback"
#        "ext_refs"       tests/obmtest.c built with the mutated
#                         tests/obm_ext.h, then tests/check_ext_refs.sh
#        "env_failclosed" tests/check_env_failclosed.sh against the mutant
#                         (built with NOSETUGID: no set-ID test available)
#        "prefix"         the mutant built with -DOBM_PREFIX, linked with
#                         tests/fuzz_ops.c as tests/fuzz_ops_prefix is
#        "nomem:options"  the same as tests/fuzz_ops_nomem, 30 s: mapping
#                         calls fail now and then.  With a limit where lost
#                         pages keep their memory or swap (capped()); not
#                         run if they do and no limit works (fills_machine())
#        "suid"           tests/suid.c linked with the mutant objects, run
#                         as a set-ID program by tests/check_suid.sh
# calloc() and the like: a size that overflows
NO_OVERFLOW = ('\tif ((nmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) &&\n'
               '\t    nmemb > 0 && SIZE_MAX / nmemb < size) {\n')
UNLOCKED = '\t\td->active--;\n\t\tobm_unlock_pool(d);\n'
IF_X = '\t\tif (mopts.malloc_xmalloc)\n'
NO_X = '\t\tif (0)\n'
INIT_RA = ('\t\t/* OBM FIX (#77): the options are read by the first call */\n'
           '\t\tif (getpool() == NULL)\n\t\t\tobm_init();\n')
INIT_PV = ('\t\tif (getpool() == NULL)\t/* OBM FIX (#77) */\n'
           '\t\t\tobm_init();\n')
CALLOC = '\tPROLOGUE(getpool(), "calloc")\n'
CALLOC_CONCEAL = '\tPROLOGUE(getconcealpool(), "calloc_conceal")\n'
RECALLOC_NEW = '\t    newnmemb > 0 && SIZE_MAX / newnmemb < size) {\n'
SHRINK_HIDE = ('\t\t\thide_canary(p, datasz, oldend);\n'
               '\t\t\tif (mopts')
MUTANTS = [
    ('msgfmt', 'obsdmalloc.c', [('"%s(%d) in %s(): "', '"%s[%d] in %s(): "')],
     'runner:message_format', []),
    ('fmt_p', 'obsdmalloc.c', [("obm_put(buf, &len, cap, 'x');\n", '')],
     'runner:message_format', []),
    ('unknown_opt', 'obsdmalloc.c',
     [('''obm_errf("%s: obsdmalloc warning: unknown option '%c'\\n",''',
       '''obm_errf("%s: obsdmalloc warning: unknown option %c\\n",''')],
     'runner:unknown_option', []),
    ('free_sized_nocheck', 'obsdmalloc.c',
     [('ofree(&d, ptr, 0, 1, sz);', 'ofree(&d, ptr, 0, 0, sz);')],
     'runner:free_sized_too_big', []),
    ('align_check', 'obsdmalloc.c',
     [('((uintptr_t)ptr & (alignment - 1)) != 0))', '0))')],
     'runner:free_aligned_misaligned', []),
    # no test reached the code of these until 2026-12-31
    ('calloc_overflow', 'obsdmalloc.c',
     [(CALLOC + NO_OVERFLOW, CALLOC + '\tif (0) {\n')],
     'runner:calloc_overflow', []),
    ('calloc_conceal_overflow', 'obsdmalloc.c',
     [(CALLOC_CONCEAL + NO_OVERFLOW, CALLOC_CONCEAL + '\tif (0) {\n')],
     'runner:calloc_conceal_overflow', []),
    ('calloc_conceal_keeps_lock', 'obsdmalloc.c',
     [(CALLOC_CONCEAL + NO_OVERFLOW + UNLOCKED, CALLOC_CONCEAL + NO_OVERFLOW)],
     'runner:calloc_conceal_overflow', []),
    ('recalloc_new_overflow', 'obsdmalloc.c',
     [(RECALLOC_NEW, '\t    0) {\n')], 'runner:recallocarray', []),
    ('recalloc_old_overflow', 'obsdmalloc.c',
     [('\t\t    oldnmemb > 0 && SIZE_MAX / oldnmemb < size) {', '\t\t    0) {')],
     'runner:recallocarray_old_overflow', []),
    ('recalloc_small_too_big', 'obsdmalloc.c',
     [('\t\t\tif (sz < oldsize)\n', '\t\t\tif (0)\n')],
     'runner:recallocarray_small_too_big', []),
    ('recalloc_small_too_small_C', 'obsdmalloc.c',
     [('chunknum] != oldsize)\n', 'chunknum] < oldsize)\n')],
     'runner:recallocarray_small_too_small_C', []),
    ('free_large_first_page', 'obsdmalloc.c',
     [('\t\t\tif (r->p != p)\n\t\t\t\twrterror(pool, "bogus pointer %p", p);\n'
       '\t\t} else if', '\t\t\t;\n\t\t} else if')],
     'runner:free_large_first_page', []),
    ('usable_large_first_page', 'obsdmalloc.c',
     [('\t\tif (r->p != p)\n\t\t\treturn 0;\n', '')],
     'runner:usable_size_large_first_page', []),
    ('usable_moved_interior', 'obsdmalloc.c',
     [('\t\tif (p != MALLOC_MOVE(r->p, sz))\n\t\t\treturn 0;\n', '')],
     'runner:usable_size_moved_interior', []),
    ('realloc_huge', 'obsdmalloc.c',
     [('\tif (newsz >= SIZE_MAX - mopts.malloc_guard - MALLOC_PAGESIZE) {',
       '\tif (0) {')],
     # linked in: Darwin's libmalloc refuses such a size before the library
     'static:realloc_huge', []),
    ('aligned_huge', 'obsdmalloc.c',
     [('\tif (sz >= SIZE_MAX - mopts.malloc_guard - MALLOC_PAGESIZE) {\n'
       '\t\terrno = ENOMEM;\n\t\treturn NULL;\n\t}\n\n'
       '\tif (sz < MALLOC_PAGESIZE)', '\tif (sz < MALLOC_PAGESIZE)')],
     'runner:aligned_huge', []),
    # without any check the loop would never end
    ('memalign_huge_alignment', 'obsdmalloc.c',
     [('\t\tif (al > SIZE_MAX / 2) {\n\t\t\terrno = EINVAL;\n'
       '\t\t\treturn NULL;\n\t\t}\n', '\t\tif (al > SIZE_MAX / 2)\n\t\t\tbreak;\n')],
     'runner:legacy_aligned_huge', []),
    ('pvalloc_huge', 'obsdmalloc.c',
     [('\tif (size > SIZE_MAX - MALLOC_PAGEMASK) {', '\tif (0) {')],
     'runner:legacy_aligned_huge', []),
    # the option X, left out of one way to allocate
    ('no_X_mostly', 'obsdmalloc.c',
     [('\tif (r == NULL && mopts.malloc_xmalloc)\t\\\n', '\tif (0)\t\\\n')],
     'runner:xmalloc_every_way', []),
    ('no_X_calloc', 'obsdmalloc.c',
     [(CALLOC + NO_OVERFLOW + UNLOCKED + IF_X,
       CALLOC + NO_OVERFLOW + UNLOCKED + NO_X)],
     'runner:xmalloc_every_way', []),
    ('no_X_calloc_conceal', 'obsdmalloc.c',
     [(CALLOC_CONCEAL + NO_OVERFLOW + UNLOCKED + IF_X,
       CALLOC_CONCEAL + NO_OVERFLOW + UNLOCKED + NO_X)],
     'runner:xmalloc_every_way', []),
    ('no_X_reallocarray', 'obsdmalloc.c',
     [(INIT_RA + IF_X, INIT_RA + NO_X)], 'runner:xmalloc_every_way', []),
    ('no_X_recallocarray', 'obsdmalloc.c',
     [(RECALLOC_NEW + UNLOCKED + IF_X, RECALLOC_NEW + UNLOCKED + NO_X)],
     'runner:xmalloc_every_way', []),
    ('no_X_posix_memalign', 'obsdmalloc.c',
     [('\tif (r == NULL) {\n' + IF_X, '\tif (r == NULL) {\n' + NO_X)],
     'runner:xmalloc_every_way', []),
    ('no_X_pvalloc', 'obsdmalloc.c',
     [(INIT_PV + IF_X, INIT_PV + NO_X)], 'runner:xmalloc_every_way', []),
    # OBM FIX (#77): the same as the program's first call
    ('first_call_reallocarray', 'obsdmalloc.c', [(INIT_RA, '')],
     'static:static_xmalloc_first_call', []),
    ('first_call_pvalloc', 'obsdmalloc.c', [(INIT_PV, '')],
     'static:static_xmalloc_first_call', []),
    ('fork_in_malloc', 'obsdmalloc.c',
     [('\tif (obm_tget(obm_held) != 0 || obm_tget(obm_initialising))\n'
       '\t\twrterror(NULL, "fork() called while malloc was active (from "\n'
       '\t\t    "a signal handler?)");\n\t/*\n\t * Give pools',
       '\t/*\n\t * Give pools')], 'static:static_fork_in_malloc', []),
    # an options file that opens, but cannot be read
    ('conf_read_failure_silent', 'obsdmalloc.c',
     [('\tif (n < 0)\n\t\tobm_conf_unreadable(errno);\n', '')], 'conf', []),
    ('conf_read_failure_no_S', 'obsdmalloc.c',
     [('\tif (n < 0)\n\t\treturn OBM_CONF_UNREADABLE;\n',
       '\tif (n < 0)\n\t\treturn -1;\n')], 'conf', []),
    # a real set-ID program
    ('setid_not_seen', 'obsdmalloc.c',
     [('\treturn issetugid() != 0;', '\treturn 0;'),
      ('\tsecure = getauxval(at) != 0;', '\tsecure = 0;')], 'suid', []),
    ('setid_options_used', 'obsdmalloc.c',
     [('\t\tcase 1:\n\t\t\tj = obm_issetugid();', '\t\tcase 1:\n\t\t\tj = 0;')],
     'suid', []),
    ('setid_options_passed_on', 'obsdmalloc.c',
     [('\tif (e == NULL || obm_issetugid() != 1)', '\tif (1)')], 'suid', []),
    ('delayed_check', 'obsdmalloc.c',
     [('''		if (!mopts.malloc_freecheck)		/* OTTO FIX (#2) */
			check_delayed(pool, p, "double free");''', '')],
     'runner:libc_double_free,double_free_immediate', []),
    ('reallocarray', 'obsdmalloc.c',
     [(NO_OVERFLOW + INIT_RA, '\tif (0) {\n' + INIT_RA)],
     'runner:reallocarray', []),
    ('memalign_round', 'obsdmalloc.c',
     [('\twhile (al < alignment) {', '\tal = alignment;\n\twhile (al < alignment) {')],
     'runner:legacy_aligned', []),
    ('pvalloc_round', 'obsdmalloc.c',
     [('size = size == 0 ? MALLOC_PAGESIZE : PAGEROUND(size);', '')],
     'runner:legacy_aligned_C', []),
    ('conceal_madvise', 'obsdmalloc.c',
     [('''	if (p != MAP_FAILED && (flags & OBM_MAP_CONCEAL) &&
	    madvise(p, len, MADV_DONTDUMP) != 0) {''', '\tif (0) {'),
      # ... and the flag itself, where mmap() takes one (MAP_NOCORE)
      ('#if defined(OBM_CONCEAL_PRIVATE)\n\tf &= ~OBM_MAP_CONCEAL;\n#endif\n',
       '\tf &= ~OBM_MAP_CONCEAL;\n')],
     'runner:conceal_nodump', []),
    ('recursion', 'obsdmalloc.c',
     [('''	if (obm_tget(obm_held) & bit)
		wrterror(''', '''	if (0)
		wrterror(''')],
     'runner:signal_reentry', []),
    # the same, tested at the one moment only this check covers
    ('recursion_held', 'obsdmalloc.c',
     [('''	if (obm_tget(obm_held) & bit)
		wrterror(''', '''	if (0)
		wrterror(''')],
     'static:static_lock_reentry', []),
    ('atfork', 'obsdmalloc.c',
     [('''	if (pthread_atfork(obm_atfork_prepare, NULL, obm_atfork_child) != 0)''', '''	if (0)''')],
     # where the kernel wipes memory in fork children, they notice by
     # themselves that they are new (OBM FIX #69), and mostly get by
     'runner:fork_threads', ['-DOBM_RANDOM_FALLBACK']),
    ('pool_index_check', 'obsdmalloc.c',
     [('\tif ((u_int)n >= OBM_MAX_POOLS)\n\t\twrterror(NULL, "bad pool index %d", n);',
       '\tif (0)\n\t\twrterror(NULL, "bad pool index %d", n);')],
     'static:static_pool_index_high,static_pool_index_negative,static_pool_index_huge', []),
    ('conf_nonblock', 'obsdmalloc.c',
     [('O_RDONLY | O_CLOEXEC | O_NONBLOCK |', 'O_RDONLY | O_CLOEXEC |')],
     'conf', []),
    ('pagesize', 'obsdmalloc.c',
     [('if (pg <= 0 || (unsigned long)pg != MALLOC_PAGESIZE) {', 'if (0) {')],
     'pagesize', []),
    # the refusal must end the program as abort() does (check_pagesize
    # compares with tests/early_abort.so): not an ordinary exit
    ('pagesize_exit', 'obsdmalloc.c',
     [('''			    obm_progname(), (unsigned long)MALLOC_PAGESIZE, pg);
			abort();''', '''			    obm_progname(), (unsigned long)MALLOC_PAGESIZE, pg);
			_exit(127);''')],
     'pagesize', []),
    ('options_global', 'obsdmalloc.c',
     [('p = obm_program_options();', 'p = NULL;')], 'opts_global', []),
    ('export_extra', 'obsdmalloc.c',
     [('static void\nobm_errf(', 'OBM_EXPORT void\nobm_errf(')], 'exports', []),
    ('usable_canary', 'obsdmalloc.c',
     [('''		else if (mopts.chunk_canaries)
			ret = info->bits[info->offset + chunknum];''', '')],
     'runner:usable_size_C', []),
    ('usable_freed', 'obsdmalloc.c',
     [('''			if (pool->delayed_chunks[i] == p)
				wrterror(pool, "pointer already freed %p", p);''', '')],
     'runner:usable_size_freed', []),
    ('canary_uniform', 'obsdmalloc.c',
     [('	uint64_t x = (uint64_t)(uintptr_t)at ^ mopts.canary_key;',
       '	uint64_t x = mopts.canary_key;')],
     'runner:canary_copy_small,canary_copy_large,canary_uniform_overwrite',
     []),
    ('hint_leak', 'obsdmalloc.c',
     [('if (q != MAP_FAILED && q != hint)', 'if (0)')],
     'runner:realloc_hint_no_leak', HINTONLY),
    ('random_forkdetect', 'obm_random.c',
     [('''	if (rs_wipeonfork || rs == NULL)
		return;''', '\treturn;')], 'random_fallback', []),
    ('random_wipe', 'obm_random.c',
     [('\trs_wipeonfork = obm_wipe_on_fork(p, sizeof(*p)) == 0;',
       '\trs_wipeonfork = 1;')], 'random', []),
    ('pool_rng_nowipe', 'obsdmalloc.c',
     [('mopts.reservoir_wiped = obm_wipe_on_fork(mopts.reservoir, sz) == 0;',
       'mopts.reservoir_wiped = 1;'),
      ('\tobm_reservoirs_forked();\n', '')],
     'runner:fork_random_diverges,raw_clone_random_diverges,fork_first_choices', []),
    ('pool_rng_nopid', 'obsdmalloc.c',
     [('\t\tif (r->pid != pid) {\n\t\t\tobm_explicit_bzero(r, sizeof(*r));',
       '\t\tif (r->pid == 0) {\n\t\t\tobm_explicit_bzero(r, sizeof(*r));')],
     'runner:raw_clone_random_diverges', HINTONLY),
    # OBM FIX (#25): the kernel's wipe used wherever the headers offer one
    # (illumos' MC_INHERIT_ZERO was not); caught wherever there is one
    ('wipe_on_fork_off', 'obm_port.h',
     [('#if defined(OBM_RANDOM_FALLBACK)\n\t(void)p;',
       '#if 1\n\t(void)p;')],
     'static:static_wipe_on_fork', []),
    # OBM FIX (#26): the fork handler zeroes the generator's state at once;
    # built as without the kernel's wipe (Solaris), which would hide it
    ('random_forked_lazy', 'obm_random.c',
     [(GENERATOR_FORKED, '\t} else {\n')],
     'static:static_fork_random_cleared',
     ['-DOBM_RANDOM_FALLBACK'] + EMBRANDOM),
    ('random_forget_order', 'obm_random.c',
     [('\tobm_explicit_bzero(rsx, sizeof(*rsx));\n#ifdef',
       '\tobm_explicit_bzero(rs, sizeof(*rs));\n#ifdef'),
      ('#endif\n\tobm_explicit_bzero(rs, sizeof(*rs));\n}',
       '#endif\n\tobm_explicit_bzero(rsx, sizeof(*rsx));\n}')],
     'static:static_fork_random_order', EMBRANDOM),
    ('pool_rng_shared', 'obsdmalloc.c',
     [('	if (obm_rng_buf(&r->rng, buf, n))',
       '	obm_arc4random_buf(buf, n);\n\tif (1)')],
     'static:random_refills', []),
    ('no_desc_pad', 'obsdmalloc.c',
     [('\tchar obm_pad[OBM_CACHELINE];\n', '')], 'static:no_false_sharing', []),
    ('no_mutex_pad', 'obsdmalloc.c',
     [('\tchar\t\tpad[OBM_CACHELINE];\n', ''),
      ('    __attribute__((__aligned__(OBM_CACHELINE))) = {', ' = {')],
     'static:no_false_sharing', []),
    # found by the final security review
    ('fork_holds_locks', 'obsdmalloc.c',
     [('\t/*\n\t * Give pools in use',
       '\tfor (i = 0; i < OBM_MAX_POOLS; i++)\n'
       '\t\tpthread_mutex_lock(&obm_mutexes[i].s.m);\n\t/*\n\t * Give pools in use')],
     'runner:fork_stdio', []),
    # OBM FIX (#21): libthr allocating inside pthread_self() (MidnightBSD)
    ('self_allocs_recurse', 'obm_port.h',
     [('\tif (obm_in_self)\n\t\treturn 0;\n', '')],
     'static:static_self_allocs', []),
    # OBM FIX (#21): the generator's lock, too, waits for the threads library
    ('random_lock_unguarded', 'obm_random.c',
     [('\tif (obm_threads_ready() && pthread_mutex_lock(&arc4random_mtx) != 0)',
       '\tif (pthread_mutex_lock(&arc4random_mtx) != 0)')],
     'static:static_self_allocs', EMBRANDOM),
    # found by review: once ready, the threads library is not asked again
    ('threads_up_not_kept', 'obm_port.h',
     [('\tatomic_store_explicit(&obm_threads_up, 1, memory_order_relaxed);\n',
       '')],
     'static:static_threads_ready_once', []),
    ('freeunmap_small', 'obsdmalloc.c',
     [('\tif (mopts.malloc_freeunmap && mprotect(p, sz, PROT_NONE)) {',
       '\tif (0) {')],
     'runner:uaf_large_read_U', []),
    # a freed block's guard page is opened, as before 2026-12-28
    ('guard_open_in_cache', 'obsdmalloc.c',
     [('\t\t/* the guard page stays closed, see open_size() */\n',
       '\t\tif (mopts.malloc_guard && !mopts.malloc_freeunmap)\n'
       '\t\t\tmprotect((char *)p + PAGEROUND(sz) - mopts.malloc_guard,\n'
       '\t\t\t    mopts.malloc_guard, PROT_READ | PROT_WRITE);\n')],
     'runner:guard_closed_in_cache', []),
    # the program's bytes stay in a guard page made by shrinking a block
    ('guard_shrink_keeps_data', 'obsdmalloc.c',
     [('\t\t\t\tmemset(guard, 0, mopts.malloc_guard);\n', '')],
     'runner:guard_shrink_cleared', []),
    # with U and full junk, the caller of map() must fill a reused block
    ('reuse_unjunked', 'obsdmalloc.c',
     [('\t\t\t\telse\n\t\t\t\t\tmemset(p, SOME_JUNK,\n'
       '\t\t\t\t\t    psz - mopts.malloc_guard);\n', '')],
     'runner:reuse_all_junk_UJ', []),
    ('reuse_unjunked_aligned', 'obsdmalloc.c',
     [('\t\telse\n\t\t\tmemset(p, SOME_JUNK, psz - mopts.malloc_guard);\n',
       '')],
     'runner:reuse_all_junk_UJ', []),
    # full junk is checked only as far as the default one reaches
    ('junk2_checked_as_1', 'obsdmalloc.c',
     [('\tif (pool->malloc_junk == 1) {\n\t\tif (sz > MALLOC_PAGESIZE',
       '\tif (1) {\n\t\tif (sz > MALLOC_PAGESIZE')],
     'runner:uaf_write_JJ', []),
    # mprotect() can fail (OBM FIX #35, #36): junk written to the closed
    # page of malloc(0); a block that stays open in the cache; one that is
    # returned closed; spare pages that stay open
    # at the limit on mappings (OBM FIX #38): aborts, a block without its
    # guard page, a shrunk one that keeps its old size, secrets left behind
    ('guard_failure_aborts', 'obsdmalloc.c',
     [('\t\t    mopts.malloc_guard, PROT_NONE)) || insert(pool, p, sz)) {\n',
       '\t\t    mopts.malloc_guard, PROT_NONE)) || insert(pool, p, sz)) {\n'
       '\t\t\twrterror(pool, "mprotect");\n')],
     'static:static_guard_fails', []),
    ('guard_failure_ignored', 'obsdmalloc.c',
     [('\t\t    mopts.malloc_guard, PROT_NONE)) || insert(pool, p, sz)) {\n',
       '\t\t    mopts.malloc_guard, PROT_NONE) > 0) || '
       'insert(pool, p, sz)) {\n')],
     'static:static_guard_fails', []),
    ('guard_failure_ignored_aligned', 'obsdmalloc.c',
     [('\t    mopts.malloc_guard, PROT_NONE)) || insert(pool, p, sz)) {\n'
       '\t\tunmap',
       '\t    mopts.malloc_guard, PROT_NONE) > 0) || insert(pool, p, sz)) {\n'
       '\t\tunmap')],
     'static:static_guard_fails', []),
    ('shrink_failure_forgets_size', 'obsdmalloc.c',
     [('\t\t\t\t\tr->req = newsz + 1;\n', '')],
     'static:static_shrink_guard_fails', []),
    ('shrink_failure_shows_canary', 'obsdmalloc.c',
     [(SHRINK_HIDE, '\t\t\tif (mopts')],
     'static:static_shrink_guard_fails', []),
    # hidden only if the shrink fails: the canary of an earlier one that
    # failed stays (OBM FIX #43)
    ('shrink_shows_old_canary', 'obsdmalloc.c',
     [(SHRINK_HIDE, '\t\t\tif (mopts'),
      ('\t\t\t\t\tr->req = newsz + 1;\n',
       '\t\t\t\t\thide_canary(p, datasz, oldend);\n'
       '\t\t\t\t\tr->req = newsz + 1;\n')],
     'static:static_shrink_regrow_canary', []),
    # what freezero() clears for a lost pool is not looked at (OBM FIX #44)
    ('fork_freezero_blind', 'obsdmalloc.c',
     [('\t\tif (overlap(lo, hi, MASK_POINTER(q), len))',
       '\t\tif (0)')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_wrap', 'obsdmalloc.c',
     [('\tif (hi < lo)\n\t\treturn 1;\n',
       '')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_small', 'obsdmalloc.c',
     [('\t\tfor (j = 0; j < d->smallcache[i].length; j++) {\n\t\t\tif (overlap',
       '\t\tfor (j = 0; j < 0; j++) {\n\t\t\tif (overlap')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_big', 'obsdmalloc.c',
     [('\t\tif (overlap(lo, hi, d->bigcache[i].page,',
       '\t\tif (0 && overlap(lo, hi, d->bigcache[i].page,')],
     'static:static_fork_freezero_bogus', []),
    # nor whether it is one of a pool's own records
    ('fork_freezero_blind_descriptor', 'obsdmalloc.c',
     [('\tif (overlap(lo, hi, d, sizeof(*d)))',
       '\tif (0)')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_table', 'obsdmalloc.c',
     [('\tif (overlap(lo, hi, d->r, d->regions_total * sizeof(*d->r)))',
       '\tif (0)')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_info', 'obsdmalloc.c',
     [('\t\t\tinfo = (struct chunk_info *)d->r[i].size;\n\t\t\tif (overlap(',
       '\t\t\tinfo = (struct chunk_info *)d->r[i].size;\n\t\t\tif (0 && overlap(')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_free_info', 'obsdmalloc.c',
     [('info != NULL; info = OBM_LIST_NEXT(info, entries)) {\n\t\t\tif (overlap(',
       'info != NULL; info = OBM_LIST_NEXT(info, entries)) {\n\t\t\tif (0 && overlap(')],
     'static:static_fork_freezero_bogus', []),
    ('fork_freezero_blind_arrays', 'obsdmalloc.c',
     [('\treturn overlap(lo, hi, d->smallcache[0].pages, len);',
       '\treturn 0;')],
     'static:static_fork_freezero_bogus', []),
    ('nomem_errno', 'obsdmalloc.c',
     [('\t\tif (p == NULL)\t\t/* OBM FIX (#45): was the system\'s */\n'
       '\t\t\terrno = ENOMEM;\n', '')],
     'static:static_nomem_errno', []),
    ('double_free_as_canary', 'obsdmalloc.c',
     [('\n\t\tif (!mopts.malloc_freecheck)\t\t/* OTTO FIX (#2) */',
       '\n\t\t(void)find_chunknum(pool, info, p, mopts.chunk_canaries);\n'
       '\t\tif (!mopts.malloc_freecheck)\t\t/* OTTO FIX (#2) */')],
     'runner:double_free_C', []),
    ('shrink_failure_no_canary', 'obsdmalloc.c',
     [('\t\t\t\t\t\tfill_canary(p, newsz, roldsz -\n'
       '\t\t\t\t\t\t    mopts.malloc_guard);\n', '\t\t\t\t\t\t;\n')],
     'static:static_shrink_guard_fails', []),
    ('shrink_failure_recalloc', 'obsdmalloc.c',
     [('\t\tif (r->req != oldsize + 1 &&\n\t\t    sz', '\t\tif (sz')],
     'static:static_shrink_guard_fails_G', []),
    # the big cache still offers a block it dropped, and has unmapped
    ('evicted_block_stays', 'obsdmalloc.c',
     [('\t\t\td->bigcache[i].page = NULL;\n\t\t\td->bigcache[i].psize = 0;\n'
       '\t\t}\n\t\t\n', '\t\t}\n\t\t\n')],
     'static:static_close_fails_evicts', []),
    ('munmap_failure_aborts', 'obsdmalloc.c',
     [('\tif (errno != ENOMEM)\n\t\twrterror(d, "munmap %p", p);',
       '\twrterror(d, "munmap %p", p);')],
     'static:static_munmap_fails', []),
    ('munmap_failure_not_cleared', 'obsdmalloc.c',
     [('\tif (!unmap_refused(d, p, sz))\n\t\treturn;\n\tif (clear > 0)',
       '\tif (!unmap_refused(d, p, sz))\n\t\treturn;\n\tif (0)')],
     'static:static_munmap_fails', []),
    # the memory of pages that could not be unmapped stays in use (#42)
    ('munmap_failure_keeps_memory', 'obsdmalloc.c',
     [('\t(void)madvise(p, sz, MADV_DONTNEED);\n', ''),
      ('\t(void)madvise(p, sz, MADV_FREE);\n', '')],
     'static:static_munmap_fails_memory', []),
    # a freed block's canary stays readable (OBM FIX #40)
    ('freed_chunk_shows_canary', 'obsdmalloc.c',
     [('\t\t\thide_canary(p, info->bits[info->offset + chunknum], sz);\n',
       '\t\t\t;\n')],
     'runner:free_hides_canary', []),
    ('freed_large_shows_canary', 'obsdmalloc.c',
     [('\t\t\thide_canary(p, REQSIZE(r, sz), large_end(r, p, sz));\n', '')],
     'runner:free_hides_canary_large', []),
    # freezero() in a fork child, of a busy pool's block (OBM FIX #39)
    ('fork_freezero_skips', 'obsdmalloc.c',
     [('\t\t * clear a block of malloc_conceal() here.\n\t\t */\n\t\tif (clear &&',
       '\t\t * clear a block of malloc_conceal() here.\n\t\t */\n\t\tif (0 &&')],
     'static:static_fork_freezero', []),
    # built with headers older than the kernel (OBM FIX #37)
    ('seal_old_headers', 'obm_port.h',
     [('#define SYS_mseal\t462\n', '')],
     'runner:library_sealed', ['-DOBM_SHARED_LIB', '-DOBM_TEST_UNKNOWN_OS']),
    ('malloc0_nomem_junks', 'obsdmalloc.c',
     [('\tif (bucket == 0)\n\t\tunmap_malloc0_page(d, pp);',
       '\tif (0)\n\t\tunmap_malloc0_page(d, pp);')],
     'static:static_malloc0_nomem', []),
    ('malloc0_reopen_ignored', 'obsdmalloc.c',
     [('\t    mprotect(p, MALLOC_PAGESIZE, PROT_READ | PROT_WRITE) == 0)',
       '\t    mprotect(p, MALLOC_PAGESIZE, PROT_READ | PROT_WRITE) <= 0)')],
     'static:static_malloc0_reopen_fails', []),
    ('close_failure_ignored', 'obsdmalloc.c',
     [('\tif (mopts.malloc_freeunmap && mprotect(p, sz, PROT_NONE)) {',
       '\tif (mopts.malloc_freeunmap && mprotect(p, sz, PROT_NONE) > 0) {')],
     'static:static_close_fails', []),
    ('close_fresh_ignored', 'obsdmalloc.c',
     [('\t\t\t\t    mprotect(p, rest, PROT_NONE)) {',
       '\t\t\t\t    mprotect(p, rest, PROT_NONE) > 0) {')],
     'static:static_close_fails_fresh', []),
    ('open_failure_ignored_small', 'obsdmalloc.c',
     [('\t\t\t    mprotect(p, osz, PROT_READ | PROT_WRITE))\n'
       '\t\t\t\treturn MAP_FAILED;\n\t\t\tcache->',
       '\t\t\t    mprotect(p, osz, PROT_READ | PROT_WRITE) > 0)\n'
       '\t\t\t\treturn MAP_FAILED;\n\t\t\tcache->')],
     'static:static_open_fails', []),
    ('open_failure_ignored_big', 'obsdmalloc.c',
     [('\t\t\t\t    mprotect(p, osz, PROT_READ | PROT_WRITE))\n'
       '\t\t\t\t\treturn MAP_FAILED;',
       '\t\t\t\t    mprotect(p, osz, PROT_READ | PROT_WRITE) > 0)\n'
       '\t\t\t\t\treturn MAP_FAILED;')],
     'static:static_open_fails', []),
    ('freeunmap_big', 'obsdmalloc.c',
     [('\t\tif (mopts.malloc_freeunmap) {\n'
       '\t\t\t/* OBM FIX (#38): as for the small cache, below */\n',
       '\t\tif (0) {\n')],
     'runner:uaf_big_read_U', []),
    ('opt_U_ignored', 'obsdmalloc.c',
     [("\tcase 'U':\n\t\tmopts.malloc_freeunmap = 1;",
       "\tcase 'U':\n\t\t;")],
     'static:static_option_letters', []),
    ('opt_g_ignored', 'obsdmalloc.c',
     [("\tcase 'g':\n\t\tmopts.malloc_guard = 0;",
       "\tcase 'g':\n\t\t;")],
     'static:static_option_letters', []),
    ('opt_sources_swapped', 'obsdmalloc.c',
     [('\t\tcase 0:\n\t\t\t/* OpenBSD: the vm.malloc_conf sysctl */',
       '\t\tcase 1:\n\t\t\t/* OpenBSD: the vm.malloc_conf sysctl */'),
      ('\t\tcase 1:\n\t\t\tj = obm_issetugid();',
       '\t\tcase 0:\n\t\t\tj = obm_issetugid();')], 'conf', []),
    # an options file that is there but unreadable must not go unnoticed
    ('conf_unreadable_silent', 'obsdmalloc.c',
     [('\t\tobm_conf_unreadable(errno);\n\t\treturn OBM_CONF',
       '\t\treturn OBM_CONF')], 'conf', []),
    # ... nor one that is not trusted, nor the end of a long line (OBM FIX
    # #41)
    ('conf_untrusted_silent', 'obsdmalloc.c',
     [('\t\tobm_errf("%s: %s is not a regular file',
       '\t\tif (0) obm_errf("%s: %s is not a regular file')], 'conf', []),
    ('conf_cut_silent', 'obsdmalloc.c',
     [('\t\tobm_errf("%s: %s: the line is too long',
       '\t\tif (0) obm_errf("%s: %s: the line is too long')], 'conf', []),
    # ... but a missing one, also behind a file on its path, says nothing
    ('conf_notdir_warns', 'obsdmalloc.c',
     [('\t\tif (errno == ENOENT || errno == ENOTDIR)\n',
       '\t\tif (errno == ENOENT)\n')], 'runner:conf_notdir_silent', []),
    ('randmap_off', 'obsdmalloc.c',
     [('\tif (!mopts.randmap || hi == 0 || len == 0 || len > (hi - lo) / 2)\n\t\treturn MAP_FAILED;',
       '\treturn MAP_FAILED;')],
     # without ASLR too: MidnightBSD's kernel scatters mappings by itself
     'static_noaslr:mmap_scattered', []),
    ('randmap_no_fallback', 'obsdmalloc.c',
     [('\tif (p == MAP_FAILED)\n\t\tp = mmap(addr, len, prot, f, fd, off);',
       '\tif (p == MAP_FAILED && addr != NULL)\n\t\tp = mmap(addr, len, prot, f, fd, off);')],
     'static:static_randmap_fallback', []),
    ('randmap_stack_in_range', 'obsdmalloc.c',
     [('\tif (kmin - lo4 > top - kmin && kmin > lo4) {', '\tif (0) {'),
      (STACK_CUT, STACK_RANGE)],
     'static_noaslr:static_randmap_range', []),
    # The stack itself kept out of the range, but not the space it grows
    # into (OBM FIX #15): the range ends 4 MiB below it, less than any
    # stack limit.  Without the 4 MiB line the test passes with this range.
    ('randmap_stack_growth', 'obsdmalloc.c',
     [(STACK_CUT, STACK_RANGE + STACK_CUT +
       '\tif (hi < here)\n\t\thi = here - ((uintptr_t)4 << 20);\n')],
     'static_noaslr:static_randmap_range', []),
    # The data segment's growth space (brk) in the range: NetBSD aarch64
    # puts programs at 8 GiB, Linux PIE ones high.  On aarch64 Linux PIE
    # programs load near 0xaaaa00000000, above the range's 2^47 cap, so
    # the mutated line never acts there (not caught until 2026-12-19).  A
    # non-PIE program loads low, and the 4 GiB from its break reach past
    # 4 GiB, where the range starts.
    ('randmap_data_in_range', 'obsdmalloc.c',
     [('\tobm_range_avoid_data(&lo, &hi, da, db, wsz);\n', '')],
     'static_nopie:static_randmap_range', []),
    # The kernel maps above obm_va_top()'s cap (aarch64, 48-bit addresses).
    # The cap is lowered to 2^45, so that x86_64 (47-bit) and ppc64 with
    # 4K pages (46-bit: the kernel maps just under 2^46) show it as well.
    ('randmap_above_cap', 'obsdmalloc.c',
     [('\tif (kmin > top)\n\t\tkmin = top;\n',
       '\tif (kmax >= top)\n\t\treturn;\n')],
     'runner:mmap_scattered', ['-DOBM_VA_MAX_SHIFT=45']),
    ('seal_options_off', 'obsdmalloc.c',
     [('\t\t\tobm_seal(&malloc_readonly, sizeof(malloc_readonly),\n\t\t\t    PROT_READ);',
       '')],
     'static:static_sealed', []),
    ('seal_block_off', 'obsdmalloc.c',
     [('\t\tobm_seal_guarded(p, obm_pool_block_len);\n', '')],
     'static:static_sealed', []),
    ('seal_reservoir_off', 'obsdmalloc.c',
     [('\tobm_seal_guarded(p, sz + 2 * MALLOC_PAGESIZE);\t/* OBM FIX (#31) */\n',
       '')],
     'static:static_sealed', []),
    # guard pages are sealed, but not what lies between them
    ('seal_inside_off', 'obsdmalloc.c',
     [('\tobm_seal(p + MALLOC_PAGESIZE, len - 2 * MALLOC_PAGESIZE,\n'
       '\t    PROT_READ | PROT_WRITE);\n', '')],
     'static:static_sealed', []),
    ('seal_caches_off', 'obsdmalloc.c',
     [('\t\t\tobm_seal(p, sz, PROT_READ | PROT_WRITE);\n', '')],
     'static:static_sealed', []),
    ('seal_library_off', 'obsdmalloc.c',
     [('\tif (obm_is_ready())\n\t\tobm_seal_library();\n', '')],
     'runner:library_sealed', ['-DOBM_SHARED_LIB']),
    # the library's data up to the options page stays open
    ('seal_library_data_gap', 'obsdmalloc.c',
     [('\t\tif (lo < o)\n\t\t\tobm_seal((void *)lo, o - lo, prot);\n', '')],
     'runner:library_sealed', ['-DOBM_SHARED_LIB']),
    # every library and the program itself are sealed, not only this one
    ('seal_library_all', 'obsdmalloc.c',
     [('\tif (!mine)\n\t\treturn 0;\t\t\t/* the next object */\n', ''),
      ('\t\tobm_seal_range(lo, hi, prot);\n\t}\n\treturn 1;',
       '\t\tobm_seal_range(lo, hi, prot);\n\t}\n\treturn 0;')],
     'runner:library_sealed', ['-DOBM_SHARED_LIB']),
    ('fork_reset_no_wipe', 'obsdmalloc.c',
     [('\t\tmemset(d, 0, sizeof(*d));\n', '')],
     'static:static_fork_busy_pool_free', []),
    ('seal_refusal_aborts', 'obsdmalloc.c',
     [('\treturn e == ENOSYS || e == EPERM || e == EACCES;',
       '\treturn e == ENOSYS;')],
     'static:static_seal_refused', []),
    ('fork_child_seals', 'obsdmalloc.c',
     [('\tobm_seal_off = 1;\t\t/* see obm_seal() */\n', '')],
     'static:static_fork_no_seal', []),
    # which threads share a pool (OBM FIX #32): sequential again; one
    # order for every process; the parent's order in fork children; a pool
    # picked by chance alone (unevenly)
    ('thread_pools_sequential', 'obsdmalloc.c',
     [('\treturn 1 + order[seq % n];', '\treturn 1 + seq % n;')],
     'static:static_thread_pools', []),
    ('thread_pools_fixed_key', 'obsdmalloc.c',
     [('\tx = obm_mix64(key ^ obm_mix64(', '\tx = obm_mix64(1 ^ obm_mix64(')],
     'static:static_thread_pools_differ', []),
    ('fork_keeps_thread_key', 'obsdmalloc.c',
     [('#define obm_pool_key\t(mopts.reservoir[1].thread_key)',
       'static _Atomic uint64_t obm_pool_key;')],
     'static:static_fork_thread_pools', []),
    ('thread_pools_uneven', 'obsdmalloc.c',
     [('\treturn 1 + order[seq % n];', '\treturn 1 + (x ^ seq * 5) % n;')],
     'static:static_thread_pools', []),
    # which free chunk malloc() returns: always the lowest of its group,
    # or always from the page's first group with one
    ('chunk_lowest_first', 'obsdmalloc.c',
     [('\tbits = *lp & (~0U << j);\n', '\tbits = *lp;\n')],
     'runner:chunk_choice_random', []),
    ('chunk_first_group', 'obsdmalloc.c',
     [('\ti /= MALLOC_BITS;\n\tlp = &bp->bits[i];\n',
       '\ti = 0;\n\tlp = &bp->bits[i];\n')],
     'runner:chunk_choice_random', []),
    # the table of pages and large blocks gets three quarters full
    ('table_fuller', 'obsdmalloc.c',
     [('\tif (d->regions_free * 2 < d->regions_total',
       '\tif (d->regions_free * 4 < d->regions_total')],
     'static:static_table_half_full', []),
    # a thread's pool number is used unchecked
    ('thread_pool_unchecked', 'obsdmalloc.c',
     [('\tif (n >= mopts.malloc_mutexes)\t\t/* overwritten */',
       '\tif (0)')],
     'static:static_thread_pool_range', []),
    # another thread's block: only the first pool is searched; where the
    # last one was found is not remembered
    ('findpool_one_pool', 'obsdmalloc.c',
     [('\t\tfor (i = 0; i < mopts.malloc_mutexes; i++) {\n\t\t\tu_int j = (start',
       '\t\tfor (i = 0; i < 2; i++) {\n\t\t\tu_int j = (start')],
     'static:static_findpool_last', []),
    ('findpool_forgets', 'obsdmalloc.c',
     [('\t\t\t\tobm_tset(obm_last_found, j);\n', '')],
     'static:static_findpool_last', []),
    ('fork_keeps_window', 'obsdmalloc.c',
     [('\tatomic_store_explicit(&obm_rwin, 0, memory_order_relaxed);\n', '')],
     'static:static_fork_new_window', []),
    ('opt_m_ignored', 'obsdmalloc.c',
     [("\tcase 'm':\n\t\tmopts.randmap = 0;", "\tcase 'm':\n\t\t;")],
     'static:static_option_letters', []),
    ('fork_wait_unbounded', 'obsdmalloc.c',
     [('(t.tv_nsec - t0.tv_nsec) >= OBM_FORK_WAIT_NS)',
       '(t.tv_nsec - t0.tv_nsec) >= OBM_FORK_WAIT_NS * 100000)')],
     'static:static_fork_wait_bounded', []),
    ('fork_no_replace', 'obsdmalloc.c',
     [('\tif (lost != 0 && obm_is_ready()) {', '\tif (0) {')],
     'static:static_fork_busy_pool_realloc', []),
    ('fork_batch_inherited', 'obsdmalloc.c',
     [('mopts.reservoir_wiped = obm_wipe_on_fork(mopts.reservoir, sz) == 0;',
       'mopts.reservoir_wiped = 1;'),
      ('\tobm_reservoirs_forked();\n', '')],
     'runner:fork_first_choices', []),
    ('pool_index_swap', 'obsdmalloc.c',
     [('\tif (mopts.malloc_pool[n] != d)\n\t\twrterror(NULL, "bad pool index %d", n);',
       '\tif (0)\n\t\twrterror(NULL, "bad pool index %d", n);')],
     'static:static_pool_index_swapped', []),
    ('recalloc_same_unchecked', 'obsdmalloc.c',
     [('\tif (sz <= MALLOC_MAXCHUNK) {\n'
       '\t\tcheck_delayed(pool, p, "double free");\n', '\tif (0) {\n')],
     'runner:recallocarray_same_freed_small,recallocarray_same_freed_large', []),
    ('recalloc_guard_any_size', 'obsdmalloc.c',
     [('\t\t    oldsize < (sz - mopts.malloc_guard) / 2 :',
       '\t\t    PAGEROUND(oldsize + mopts.malloc_guard) <=\n'
       '\t\t    PAGEROUND(sz) / 2 :')],
     'runner:recallocarray_too_small_G', []),
    ('aligned_no_canary', 'obsdmalloc.c',
     [('\t\t\tr->req = reqsz + 1;\n\t\t\tfill_canary(p, reqsz, PAGEROUND(pof2));',
       '\t\t\t(void)r;')],
     'runner:aligned_canary_64_3000', []),
    ('realloc_interior', 'obsdmalloc.c',
     [('\t} else if (!MALLOC_MOVE_COND(oldsz) ? r->p != p :\n\t    p != MALLOC_MOVE(r->p, oldsz)) {',
       '\t} else if (0) {')],
     'runner:realloc_large_interior_shrink', []),
    ('realloc_copies_canary', 'obsdmalloc.c',
     [('\t\tdatasz = info->bits[info->offset + chunknum];', '\t\tdatasz = oldsz;')],
     'runner:realloc_no_canary_leak', []),
    ('chunk_grow_shows_canary', 'obsdmalloc.c',
     [('\t\t\thide_canary(p, datasz, B2SIZE(info->bucket));\n', '')],
     'runner:realloc_no_canary_leak', []),
    # a canary where free() looks for none, and so never hides it (#49)
    ('large_same_pages_adds_canary', 'obsdmalloc.c',
     [('\t\t\thide_canary(p, REQSIZE(r, sz), large_end(r, p, sz));\n',
       '\t\t\tif (!MALLOC_MOVE_COND(sz))\n'
       '\t\t\t\thide_canary(p, REQSIZE(r, sz), large_end(r, p, sz));\n')],
     'runner:realloc_page_no_canary', []),
    # freezero() of a part of a malloc_conceal() block clears just that (#50)
    ('conceal_part_cleared', 'obsdmalloc.c',
     [('\t\t    clear ? PAGEROUND(sz - mopts.malloc_guard) : 0);\n',
       '\t\t    clear ? (check ? argsz : PAGEROUND(sz - '
       'mopts.malloc_guard)) : 0);\n')],
     'static:static_munmap_fails', []),
    # covered by the tests found while porting to ottomalloc
    ('recalloc_same_page_start', 'obsdmalloc.c',
     [('\t    p != MALLOC_MOVE(r->p, sz))\n'
       '\t\twrterror(pool, "bogus pointer %p", p);\n\telse if',
       '\t    p != MALLOC_MOVE(r->p, sz))\n\t\t;\n\telse if')],
     'runner:recallocarray_same_page_start', []),
    ('big_cache_not_cleared', 'obsdmalloc.c',
     [('\t\tif (clear > 0)\n\t\t\tobm_explicit_bzero(p, clear);\n'
       '\t\tif (mopts.malloc_freeunmap) {', '\t\tif (mopts.malloc_freeunmap) {')],
     'static:static_release_ways', []),
    ('small_cache_not_cleared', 'obsdmalloc.c',
     [('\tif (clear > 0)\n\t\tobm_explicit_bzero(p, clear);\n'
       '\t/* OBM FIX (#36)', '\t/* OBM FIX (#36)')],
     'static:static_release_ways', []),
    ('moved_block_not_cleared', 'obsdmalloc.c',
     [('\t\t    clear ? PAGEROUND(sz - mopts.malloc_guard) : 0);\n',
       '\t\t    clear && r->p == p ? PAGEROUND(sz - mopts.malloc_guard) '
       ': 0);\n')],
     'static:static_release_ways', []),
    ('chunk_not_cleared', 'obsdmalloc.c',
     [('\t\tif (clear && sz > 0)\t\t\t/* OBM FIX (#72) */\n'
       '\t\t\tobm_explicit_bzero(p, sz);\n', '')],
     'static:static_release_ways', []),
    ('conceal_not_cleared', 'obsdmalloc.c',
     [('\tif (pool->mmap_flag)\n\t\tclear = 1;\n', '')],
     'static:static_munmap_fails', []),
    ('freezero_leaves_chunk', 'obsdmalloc.c',
     [('\t\tif (clear && sz > 0)\t\t\t/* OBM FIX (#72) */\n'
       '\t\t\tobm_explicit_bzero(p, sz);\n', '\t\tif (clear && argsz > 0)\n'
       '\t\t\tobm_explicit_bzero(p, argsz);\n')],
     'static:static_release_ways', []),
    ('freezero_leaves_pages', 'obsdmalloc.c',
     [('\t\t    clear ? PAGEROUND(sz - mopts.malloc_guard) : 0);\n',
       '\t\t    clear ? (pool->mmap_flag ? PAGEROUND(sz - '
       'mopts.malloc_guard) :\n\t\t    (size_t)((char *)p - (char *)r->p) '
       '+ argsz) : 0);\n')], 'static:static_release_ways', []),
    ('stack_limit_takes_range', 'obsdmalloc.c',
     [('\tif (*hi > *lo && to > a && to - a > (*hi - *lo) / 2)\n'
       '\t\ta = to - (*hi - *lo) / 2;\n', '\t(void)to;\n')],
     'static:static_stack_cut', []),
    ('large_same_pages_shows_canary', 'obsdmalloc.c',
     [('\t\t\thide_canary(p, datasz, oldend);\t/* OBM FIX (#9) */\n', '')],
     'runner:realloc_no_canary_leak_large', []),
    ('large_grow_shows_canary', 'obsdmalloc.c',
     [('\t\t\t\t\t/* OBM FIX (#9) */\n'
       '\t\t\t\t\thide_canary(p, datasz, oldend);\n', '')],
     'runner:realloc_no_canary_leak_grow', []),
    ('aligned_recalloc_page_size', 'obsdmalloc.c',
     [('\t\tif (REQSIZE(r, sz) < oldsize)\t\t/* OBM FIX (#7) */',
       '\t\tif (sz - mopts.malloc_guard < oldsize)')],
     'runner:aligned_canary_recalloc_big', []),
    ('aligned_realloc_copies_canary', 'obsdmalloc.c',
     [('\t\tdatasz = r->req ? r->req - 1 : oldsz;', '\t\tdatasz = oldsz;')],
     'runner:aligned_canary_realloc_no_leak', []),
    ('abort_waits_in_vain', 'obm_random.c',
     [('\tif (r == 0 || kill(getpid(), SIGABRT) != 0)\n\t\treturn;\n',
       '\tif (r == 0 || (kill(getpid(), SIGABRT) && 0))\n\t\treturn;\n')],
     'static:static_abort_at_once', []),
    ('abort_waits_any_error', 'obm_random.c',
     [('(r == ESRCH || last)', '1')],
     'static:static_abort_at_once', []),
    ('abort_refused_not_sent', 'obm_random.c',
     [('\tif (r == 0 || kill(getpid(), SIGABRT) != 0)\n\t\treturn;\n',
       '\tif (1)\n\t\treturn;\n')], 'static:static_abort_refused', []),
    ('abort_refused_no_moment', 'obm_random.c',
     [('(r == ESRCH || last)', 'r == ESRCH')],
     'static:static_abort_refused_thread', []),
    ('signals_forgotten_by_ignoring', 'obm_random.c',
     [('\tfor (i = 0; i < 10000; i++) {\n', '\tfor (i = 0; i < 0; i++) {\n')],
     'static:error_ends_program', []),
    ('sigtimedwait_missing_ignored', 'obm_random.c',
     [('\t\tif (r == -1 && errno != EINTR)\n\t\t\tbreak;\n',
       '\t\tif (r == -1 && errno != EINTR)\n\t\t\treturn;\n'),
      ('"sigtimedwait") != 0)\n\t\t\tbreak;\n',
       '"sigtimedwait") != 0)\n\t\t\treturn;\n')],
     'static:static_error_no_sigtimedwait', []),
    ('message_sigpipe_to_all', 'obm_random.c',
     [('\t\tif (r > 0 && (p.revents & POLLHUP) != 0)\n\t\t\treturn i > 0;\n',
       '')],
     'static:error_ends_program', []),
    ('message_waits_poll_error', 'obm_random.c',
     [('\t\t\tif (r > 0 && errno != ENOTSOCK)\n\t\t\t\treturn 1;\n', '')],
     'static:error_ends_program', []),
    ('message_send_waits', 'obm_random.c',
     [('(MSG_DONTWAIT | MSG_NBIO | MSG_NOSIGNAL)',
       '(MSG_DONTWAIT | MSG_NOSIGNAL)')],
     'static:error_ends_program', []),
    # the C library's abort() may wait for stdio, for good
    ('abort_left_to_libc', 'obm_random.c',
     [('\tif (!again && obm_handler_may_run(&old)) {\n',
       '\tabort();\n\tif (!again && obm_handler_may_run(&old)) {\n')],
     'static:static_error_without_abort', []),
    ('abort_handler_kept', 'obm_random.c',
     [('last = sigaction(SIGABRT, &dfl, NULL) == 0 && getpid() != 1;',
       'last = getpid() != 1;')],
     'static:static_error_without_abort', []),
    ('abort_blocked', 'obm_random.c',
     [('\tobm_send_abort(&set, last);\n', '\tobm_send_abort(NULL, last);\n')],
     'static:static_error_without_abort', []),
    # called again, a crash handler waits for a lock that it has itself
    ('abort_opened_for_handler', 'obm_random.c',
     [('\tif (sigismember(blocked, SIGABRT) == 1)\n', '\tif (0)\n'),
      ('\t\tobm_send_abort(blocked ? &old : NULL, 0);\n',
       '\t\t(void)sigdelset(&old, SIGABRT);\n\t\tobm_send_abort(&old, 0);\n')],
     'static:error_ends_program', []),
    ('abort_in_crash_handler', 'obm_random.c',
     [('\t\tif (sigismember(blocked, obm_fault_signals[i]) == 1)\n',
       '\t\tif (0)\n')], 'static:error_ends_program', []),
    # another signal's handler, let through for nothing, jumps out
    ('abort_blocked_opens_others', 'obm_random.c',
     [('\tif (sigismember(blocked, SIGABRT) == 1)\n', '\tif (0)\n'),
      ('\t\t\tobm_forget_signals();\n', '\t\t\t;\n')],
     'static:error_ends_program', []),
    ('abort_ignored_opens_others', 'obm_random.c',
     [('\treturn sigaction(SIGABRT, NULL, &sa) != 0 ||\n',
       '\treturn sigaction(SIGABRT, NULL, &sa) == 0 ||\n'),
      ('\t\t\tobm_forget_signals();\n', '\t\t\t;\n')],
     'static:error_ends_program', []),
    # another signal's handler runs first, and jumps out
    ('abort_waiting_signals_first', 'obm_random.c',
     [('\t\t\tobm_forget_signals();\n', '\t\t\t;\n')],
     'static:error_ends_program', []),
    # the SIGPIPE of the message's write()
    ('message_sigpipe_waits', 'obm_random.c',
     [('\t\t\treturn obm_write(STDERR_FILENO, msg, len) == -1 ||\n'
       '\t\t\t    i > 0;\n',
       '\t\t\treturn obm_write(STDERR_FILENO, msg, len) == -1 && i > 0;\n')],
     'static:error_ends_program', []),
    # a sandbox may end the thread for it
    ('error_asks_needlessly', 'obm_random.c',
     [('\t\tif (late || clock_gettime(', '\t\tif (1 || clock_gettime(')],
     'static:static_error_asks_little', []),
    ('error_slow_write_unseen', 'obm_random.c',
     [(' <= 0 || ns > 100 * 1000)', ' <= 0)')],
     'static:static_error_slow_write', []),
    ('error_coarse_clock_unseen', 'obm_random.c',
     [(' <= 0 || ns > 100 * 1000)', ' > 100 * 1000)')],
     'static:static_error_coarse_clock', []),
    ('error_waits_at_once', 'obm_random.c',
     [('i == 0 ? 0 : 10);', '10);'), ('i <= 10; i++) {\t/* a', 'i < 1; i++) {\t/* a')],
     'static:error_message_arrives', []),
    # the handler runs for somebody else's SIGABRT and for the library's
    ('abort_from_outside_kept', 'obm_random.c',
     [('\t\t(void)sigaddset(&waiting, SIGABRT);',
       '\t\t(void)sigdelset(&waiting, SIGABRT);')],
     'static:error_ends_program', []),
    # GNU/Hurd only: an ignored signal waits on until it is let in
    ('ignored_signal_kept', 'obm_random.c',
     [('\t\t\t(void)pthread_sigmask(SIG_UNBLOCK, &one, NULL);\n', '')],
     'static:static_error_no_sigtimedwait', []),
    # the other threads go on for a second, and nothing comes of it
    ('abort_refused_waits_pid1', 'obm_random.c',
     [(' && getpid() != 1;', ';')], 'static:static_abort_refused_pid1', []),
    ('abort_refused_waits_action', 'obm_random.c',
     [('last = sigaction(SIGABRT, &dfl, NULL) == 0 && getpid() != 1;',
       'last = (sigaction(SIGABRT, &dfl, NULL), getpid() != 1);')],
     'static:static_abort_at_once', []),
    ('error_leaves_signals_open', 'obm_random.c',
     [('\tblocked = pthread_sigmask(SIG_BLOCK, &set, &old) == 0;\n',
       '\tblocked = 0;\n')],
     'static:error_ends_program,error_message_arrives', []),
    ('abort_signals_only', 'obm_random.c',
     [('\t\t(void)sigaction(obm_fault_signals[i], &dfl, NULL);\n\tabort();\n',
       '\t\t;\n\tfor (;;)\n\t\t(void)pause();\n')],
     'static:error_ends_pid1', []),
    # glibc before 2.41: abort() ends in a trap that a handler may catch
    ('abort_trap_caught', 'obm_random.c',
     [('\t\t(void)sigaction(obm_fault_signals[i], &dfl, NULL);\n\tabort();\n',
       '\t\t;\n\tabort();\n')], 'static:static_old_abort_ends_pid1', []),
    # musl: an error in a bare clone(2)'s child ends its parent
    ('raw_fork_error_to_parent', 'obm_random.c',
     [('#if defined(SYS_tgkill) && defined(SYS_gettid)\n', '#if 0\n')],
     'static:raw_fork_error_spares_parent', []),
    ('no_entropy_to_parent', 'obm_random.c',
     [('\t\tRNG_ABORT("the system gives no random bytes");\n',
       '\t\t(void)raise(SIGKILL);\n')], 'static:static_no_entropy',
     ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    # FreeBSD: the signal never arrives in such a child
    ('raw_fork_error_unsent', 'obm_random.c',
     [('\tint r = raise(sig);\n',
       '\tint r = pthread_kill(pthread_self(), sig);\n')],
     'static:raw_fork_error_spares_parent', []),
    # an error in the program's SIGABRT handler: until the stack runs out
    ('abort_handler_again', 'obm_random.c',
     [('late, again = obm_tget(obm_ending);\n',
       'late, again = 0;\n')], 'static:error_ends_program', []),
    # as if each file had a flag of its own
    ('abort_handler_again_random', 'obm_random.c',
     [('\tobm_tset(obm_ending, 1);\n',
       '\tif (strstr(msg, "random") == NULL)\n\t\tobm_tset(obm_ending, 1);\n')],
     'static:static_random_error_ends', ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    ('error_waits_for_stderr', 'obm_random.c',
     [('\tif (len != 0 && obm_error_message(msg, len))\n',
       '\tif (obm_write(STDERR_FILENO, msg, len) == -1)\n')],
     'static:error_ends_program', []),
    ('stderr_check_interrupted', 'obm_random.c',
     [('\t\tif (r > 0 || (r == -1 && errno != EINTR)) {\n',
       '\t\tif (r != 0) {\n')], 'static:static_error_without_abort', []),
    ('message_in_pieces', 'obm_random.c',
     [('\t\t\treturn obm_write(STDERR_FILENO, msg, len) == -1 ||\n',
       '\t\t\treturn obm_write(STDERR_FILENO, msg, 5) == -1 ||\n'
       '\t\t\t    obm_write(STDERR_FILENO, msg + 5, len - 5) == -1 ||\n')],
     'static:error_message_arrives', []),
    ('message_to_socket_lost', 'obm_random.c',
     [('\t\tif (obm_send_now(STDERR_FILENO, msg, len) > 0)\n', '\t\tif (0)\n')],
     'static:error_message_arrives', []),
    # a program's own poll() or send() gets the library's call
    ('poll_by_name', 'obm_random.c',
     [('#if defined(SYS_poll)\n', '#if 0\n'),
      ('#elif defined(SYS_ppoll) && defined(__linux__)\n', '#elif 0\n'),
      ('#elif defined(SYS_pollsys)\t\t/* Solaris, illumos */\n', '#elif 0\n')],
     'names', []),
    ('send_by_name', 'obm_random.c',
     [('#if defined(SYS_sendto)\n', '#if 0\n')],
     'names', []),
    # a long program name leaves no room for what is wrong
    ('message_prefix_whole', 'obsdmalloc.c',
     [('\t\tlen = obm_fmt(buf, sizeof(buf) / 2, "%s(%d) in %s(): ",\n',
       '\t\tlen = obm_fmt(buf, sizeof(buf) - 1, "%s(%d) in %s(): ",\n')],
     'static:error_long_name', []),
    ('cancel_in_error', 'obsdmalloc.c',
     [('\t(void)obm_disable_cancel();\n\tobm_tset(obm_in_error, in_error + 1);',
       '\tobm_tset(obm_in_error, in_error + 1);')],
     'runner:cancel_during_error', []),
    ('conf_writable', 'obsdmalloc.c',
     [('\t    (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {', '\t    0) {')],
     'conf', []),
    ('aligned_zero', 'obsdmalloc.c',
     [('\tif (check_align && (alignment == 0 ||', '\tif (check_align && alignment != 0 && (0 ||')],
     'runner:free_aligned_sized_zero', []),
    ('hooks_shipped', 'obsdmalloc.c',
     # as if the shipped build defined OBM_TEST_HOOKS: every block from
     # the first hook state on (the hook functions use that state)
     [('static _Atomic(uintptr_t) obm_rwin;',
       'static int obm_noprot;\n#define OBM_TEST_HOOKS 1\n'
       'static _Atomic(uintptr_t) obm_rwin;')],
     'build', []),
    # bugs planted for the fuzzer
    ('fuzz_valloc', 'obsdmalloc.c',
     [('return OBM_NAME(memalign)(MALLOC_PAGESIZE, size);\n}\n\nOBM_EXPORT void *\n'
       'OBM_NAME(pvalloc)',
       'return OBM_NAME(memalign)(16, size);\n}\n\nOBM_EXPORT void *\n'
       'OBM_NAME(pvalloc)')], 'fuzz', []),
    ('fuzz_pvalloc', 'obsdmalloc.c',
     [('size = size == 0 ? MALLOC_PAGESIZE : PAGEROUND(size);', '')], 'fuzz', []),
    ('fuzz_reallocarray', 'obsdmalloc.c',
     [('return OBM_NAME(realloc)(optr, size * nmemb);',
       'return OBM_NAME(realloc)(optr, size);')], 'fuzz', []),
    ('fuzz_free_sized', 'obsdmalloc.c',
     [('ofree(&d, ptr, 0, 1, sz);', 'ofree(&d, ptr, 0, 1, sz + 1);')], 'fuzz', []),
    # OBM FIX (#11): usable size must be what realloc keeps
    ('usable_page_slack', 'obsdmalloc.c',
     [('		*usable = REQSIZE(r, sz);\n',
       '		*usable = PAGEROUND(sz) - mopts.malloc_guard;\n')],
     'runner:usable_realloc,usable_realloc_R,usable_realloc_G', []),
    ('usable_move_slack', 'obsdmalloc.c',
     [('		*usable = sz - mopts.malloc_guard;\n',
       '		*usable = (size_t)((char *)r->p + MALLOC_PAGESIZE - (char *)p);\n')],
     'runner:usable_realloc,usable_realloc_R', []),
    # ... and the fuzzer must find the same bugs on its own
    ('fuzz_usable_page_slack', 'obsdmalloc.c',
     [('		*usable = REQSIZE(r, sz);\n',
       '		*usable = PAGEROUND(sz) - mopts.malloc_guard;\n')], 'fuzz', []),
    ('fuzz_usable_move_slack', 'obsdmalloc.c',
     [('		*usable = sz - mopts.malloc_guard;\n',
       '		*usable = (size_t)((char *)r->p + MALLOC_PAGESIZE - (char *)p);\n')],
     'fuzz', []),
    # ... and the fuzzer whose mapping calls fail must find these (OBM FIX
    # #36 and #38; the unit tests have the same two).  Only bugs it finds at
    # once: shrink_failure_recalloc took it 2.8 s on average, up to 7 s
    ('fuzz_nomem_munmap', 'obsdmalloc.c',
     [('\tif (errno != ENOMEM)\n\t\twrterror(d, "munmap %p", p);',
       '\twrterror(d, "munmap %p", p);')], 'nomem:', []),
    ('fuzz_nomem_open', 'obsdmalloc.c',
     [('\t\t\t    mprotect(p, osz, PROT_READ | PROT_WRITE))\n'
       '\t\t\t\treturn MAP_FAILED;\n\t\t\tcache->',
       '\t\t\t    mprotect(p, osz, PROT_READ | PROT_WRITE) > 0)\n'
       '\t\t\t\treturn MAP_FAILED;\n\t\t\tcache->')],
     'nomem:U', []),
    # security over portability: no set-ID test, no OBSDMALLOC_OPTIONS
    ('setugid_guess', 'obsdmalloc.c',
     [('#else\n\treturn -1;\n#endif\n}',
       '#else\n\treturn getuid() != geteuid() || getgid() != getegid();\n'
       '#endif\n}')], 'env_failclosed', NOSETUGID),
    # OBM FIX #51 to #57, from the review of the whole library (2026-12-29)
    ('key_left_on_stack', 'obm_random.c',
     [('\tchacha_encrypt_blocks(x, m, c, bytes);\n\tchacha_clear_stack();\n',
       '\tchacha_encrypt_blocks(x, m, c, bytes);\n'
       '\tif (bytes == 0)\n\t\tchacha_clear_stack();\n')],
     'static:static_no_key_on_stack', []),
    ('generator_unguarded', 'obm_random.c',
     [('\tif (mprotect(area + pg, len, PROT_READ | PROT_WRITE) != 0) {',
       '\tif (mprotect(area, len + 2 * pg, PROT_READ | PROT_WRITE) != 0) {')],
     'static:static_generator_guarded', EMBRANDOM),
    ('generator_unsealed', 'obsdmalloc.c',
     [('\tif (area != NULL)\n\t\tobm_seal_guarded(area, sb);\n',
       '\t(void)area;\n')], 'static:static_sealed', EMBRANDOM),
    ('generator_count_unchecked', 'obm_random.c',
     [('\tif (g->have > sizeof(g->buf))\n\t\trng_corrupt();\n', '')],
     'static:static_generator_spoiled', []),
    ('random_buf_unchecked', 'obm_random.c',
     [('\t_rs_stir_if_needed(n);\n\tif (rs->rs_have > sizeof(rsx->rs_buf))\n'
       '\t\trng_corrupt();\n', '\t_rs_stir_if_needed(n);\n')], 'random', []),
    ('random_u32_unchecked', 'obm_random.c',
     [('\t_rs_stir_if_needed(sizeof(*val));\n'
       '\tif (rs->rs_have > sizeof(rsx->rs_buf))\n\t\trng_corrupt();\n',
       '\t_rs_stir_if_needed(sizeof(*val));\n')], 'random', []),
    ('random_left_unchecked', 'obsdmalloc.c',
     [('\tif (r->left > sizeof(r->rbytes))', '\tif (0)')],
     'static:static_random_spoiled', []),
    ('setid_env_passed_on', 'obsdmalloc.c',
     [('{\n\tobm_blank_environment();\n', '{\n\tif (0) obm_blank_environment();\n')],
     'static:static_setid_env', []),
    ('setid_env_first_only', 'obsdmalloc.c',
     [("\t\t\t(*e)[sizeof(name) - 1] = '\\0';\n",
       "\t\t{\n\t\t\t(*e)[sizeof(name) - 1] = '\\0';\n\t\t\tbreak;\n\t\t}\n")],
     'static:static_setid_env', []),
    ('setid_env_writes_empty', 'obsdmalloc.c',
     [("sizeof(name) - 1) == 0 &&\n\t\t    (*e)[sizeof(name) - 1] != '\\0')",
       "sizeof(name) - 1) == 0)")], 'static:static_setid_env_empty', []),
    ('setid_env_always', 'obsdmalloc.c',
     [('\tif (e == NULL || obm_issetugid() != 1)', '\tif (e == NULL)')],
     'static:static_setid_env', []),
    ('conf_setid_ignored', 'obsdmalloc.c',
     [('\t\t\t\tp = "S";\n', '\t\t\t\tcontinue;\n')], 'conf', []),
    ('conf_always_S', 'obsdmalloc.c',
     [('\t\t\tif (j == OBM_CONF_UNREADABLE && obm_issetugid() != 0)',
       '\t\t\tif (j != 0)')], 'conf', []),
    ('conf_unknown_setid_open', 'obsdmalloc.c',
     [('\t\t\tif (j == OBM_CONF_UNREADABLE && obm_issetugid() != 0)',
       '\t\t\tif (j == OBM_CONF_UNREADABLE && obm_issetugid() == 1)')],
     'conf', []),
    ('data_limit_whole_range', 'obsdmalloc.c',
     [('\tif (*hi > *lo && b > from && b - from > (*hi - *lo) / 2)',
       '\tif (0)')], 'static:static_data_limit', []),
    ('data_limit_always_half', 'obsdmalloc.c',
     [('\tif (*hi > *lo && b > from && b - from > (*hi - *lo) / 2)',
       '\tif (*hi > *lo)')], 'static:static_data_limit', []),
    ('setid_stale_errno', 'obsdmalloc.c',
     [('\terrno = 0;\n\tsecure = getauxval(at) != 0;',
       '\tsecure = getauxval(at) != 0;')],
     'static:static_setid_errno', []),
    ('setid_errno_changed', 'obsdmalloc.c',
     [('\terrno = saved_errno;\n\treturn missing ? -1 : secure;',
       '\t(void)saved_errno;\n\treturn missing ? -1 : secure;')],
     'static:static_setid_errno', []),
    ('options_page_dumped', 'obsdmalloc.c',
     [('\t\t\t(void)madvise(&malloc_readonly,\n'
       '\t\t\t    sizeof(malloc_readonly), MADV_DONTDUMP);\n', ''),
      ('\t\t\t(void)madvise((void *)&malloc_readonly,\n'
       '\t\t\t    sizeof(malloc_readonly), MADV_NOCORE);\n', ''),
      # a fork child would make good what is missing (OBM FIX #74)
      ('\t\t(void)madvise((void *)&malloc_readonly,\n'
       '\t\t    sizeof(malloc_readonly), MADV_DONTDUMP);\n',
       '\t\t(void)0;\n')],
     'static:static_secrets_nodump', []),
    ('nodump_not_again', 'obsdmalloc.c',
     [('\t\tobm_nodump_again(lost & 1);\n',
       '\t\tif (0) obm_nodump_again(lost & 1);\n')],
     'static:static_fork_nodump,static_secrets_nodump,conceal_nodump', []),
    ('conceal_nodump_not_again', 'obsdmalloc.c',
     [('\t\t(void)madvise(MASK_POINTER(p), len, MADV_DONTDUMP);\n',
       '\t\t(void)len;\n')],
     'static:static_fork_nodump,static_secrets_nodump,conceal_nodump', []),
    ('conceal_table_not_again', 'obsdmalloc.c',
     [('\tif (d->regions_total > 0)\n\t\t(void)madvise((void *)d->r,',
       '\tif (d->regions_total > 0 && len == 1)\n\t\t(void)madvise((void *)d->r,'),
      ('\tif (conceal_pool_lost)\n\t\tgoto done;\n',
       '\tif (conceal_pool_lost)\n\t\tgoto done;\n\tlen = 0;\n')],
     'static:static_fork_nodump,static_secrets_nodump,conceal_nodump', []),
    ('conceal_info_not_again', 'obsdmalloc.c',
     [('\t\t\t(void)madvise(MASK_POINTER(info), MALLOC_PAGESIZE,\n'
       '\t\t\t    MADV_DONTDUMP);\n', ''),
      ('\t\t\tif ((p = MASK_POINTER(info)) != last)\n',
       '\t\t\tif ((p = MASK_POINTER(info)) == NULL)\n')],
     'static:static_fork_nodump,static_secrets_nodump,conceal_nodump', []),
    ('conceal_new_records_not_again', 'obsdmalloc.c',
     [('\tif (d->chunk_pages != NULL && d->chunk_pages_used < CHUNK_INFO_PAGES)\n',
       '\tif (d->chunk_pages_used > CHUNK_INFO_PAGES)\n')],
     'static:static_fork_nodump,static_secrets_nodump,conceal_nodump', []),
    ('conceal_walk_unchecked', 'obsdmalloc.c',
     [('\t\tgoto done;\n\tif (mopts.malloc_canary != (d->canary1 ^ '
       '(uint32_t)(uintptr_t)d) ||\n\t    d->canary1 != ~d->canary2)\n',
       '\t\tgoto done;\n\tif (0)\n')],
     'static:static_fork_corrupt_pool', []),
    ('generator_nodump_not_again', 'obm_random.c',
     [(GENERATOR_FORKED + '\t\t_rs_nodump_again();\n', GENERATOR_FORKED)],
     'static:static_fork_nodump,static_secrets_nodump,conceal_nodump', []),
    # a child without fork handlers, on a kernel that cannot wipe
    ('keys_dumped_raw_fork', 'obsdmalloc.c',
     [('\t\t\tobm_nodump_again(1);\n', '')],
     'static:static_raw_fork_nodump', HINTONLY),
    ('generator_dumped_raw_fork', 'obm_random.c',
     [(GENERATOR_NOTICED + '\t\t_rs_nodump_again();\n', GENERATOR_NOTICED)],
     'static:static_raw_fork_nodump', HINTONLY + EMBRANDOM),
    ('at_secure_missing', 'obsdmalloc.c',
     [('\treturn missing ? -1 : secure;', '\t(void)missing;\n\treturn secure;')],
     'static:static_no_at_secure', []),
    # OBM FIX #58 to #61: memory running out, and the stack's growth space
    ('table_full_at_half', 'obsdmalloc.c',
     [('\t\tif (omalloc_grow(d) && (d->regions_total == 0 ||\n'
       '\t\t    d->regions_free * 4 < d->regions_total))\n',
       '\t\tif (omalloc_grow(d))\n')], 'static:static_table_nomem', []),
    ('chunk_info_lost', 'obsdmalloc.c',
     [('\tif (bp != NULL)\n\t\tOBM_LIST_INSERT_HEAD(&d->chunk_info_list'
       '[bucket], bp, entries);\n', '')], 'static:static_table_nomem', []),
    ('chunk_info_none', 'obsdmalloc.c',
     [('\tif (bp != NULL)\n\t\tOBM_LIST_INSERT_HEAD(&d->chunk_info_list'
       '[bucket], bp, entries);\n',
       '\tOBM_LIST_INSERT_HEAD(&d->chunk_info_list[bucket], bp, entries);\n')],
     'static:static_chunk_info_nomem', []),
    ('fork_reset_needs_caches', 'obsdmalloc.c',
     [('\t\t\tif (p == MAP_FAILED) {\n', '\t\t\tif (p == MAP_FAILED)\n'
       '\t\t\t\twrterror(NULL, "malloc_init mmap2 failed");\n'
       '\t\t\tif (0) {\n')], 'static:static_fork_reset_nomem', []),
    ('malloc0_lost_keeps_memory', 'obsdmalloc.c',
     [('\t\trelease(d, p, MALLOC_PAGESIZE, 0);\t/* OBM FIX (#61) */\n',
       '\t\tmunmap(p, MALLOC_PAGESIZE);\n')],
     'static:static_malloc0_lost_memory', []),
    ('randmap_stack_above_range', 'obsdmalloc.c',
     [('\tobm_range_avoid(lo, hi, a, here + 2 * wsz, wsz);\n',
       '\tif (here >= *lo && here < *hi)\n\t\tobm_range_avoid(lo, hi, a, '
       'here + 2 * wsz, wsz);\n')], 'static:static_stack_cut', []),
    # OBM FIX #68 to #71: threads, fork() and signal handlers
    ('fork_takes_init_lock', 'obsdmalloc.c',
     [('static void\nobm_atfork_prepare(void)\n{\n',
       'static void\nobm_atfork_parent(void)\n{\n'
       '\tobm_mutex_unlock(&obm_init_lock);\n}\n\n'
       'static void\nobm_atfork_prepare(void)\n{\n'),
      ('\t/*\n\t * Give pools in use a moment',
       '\tobm_mutex_lock(&obm_init_lock);\n\t/*\n\t * Give pools in use a '
       'moment'),
      ('pthread_atfork(obm_atfork_prepare, NULL, obm_atfork_child)',
       'pthread_atfork(obm_atfork_prepare, obm_atfork_parent,\n'
       '\t    obm_atfork_child)')],
     'static:static_raw_fork_forks,fork_in_fork_handler', []),
    ('raw_fork_in_malloc', 'obsdmalloc.c',
     [('\t/* made in a signal handler that interrupted malloc: as in fork() */'
       '\n\tif (obm_tget(obm_held) != 0 || obm_tget(obm_initialising))\n',
       '\tif (0)\n')], 'static:static_raw_fork_in_malloc', []),
    ('fork_early_child_waits', 'obsdmalloc.c',
     [('\tif (obm_is_new_child())\n\t\tobm_early_child();\n'
       '\tobm_lock_index(n);\n', '\tobm_lock_index(n);\n'),
      ('\tif (obm_is_new_child())\n\t\tobm_early_child();\n'
       '\tobm_lock_index(obm_pool_index(d));\n',
       '\tobm_lock_index(obm_pool_index(d));\n')], 'static:static_fork_early_child', []),
    ('raw_fork_child_waits', 'obsdmalloc.c',
     [('\tif (obm_is_new_child())\n\t\tobm_early_child();\n'
       '\tobm_lock_index(n);\n', '\tobm_lock_index(n);\n'),
      ('\tif (obm_is_new_child())\n\t\tobm_early_child();\n'
       '\tobm_lock_index(obm_pool_index(d));\n',
       '\tobm_lock_index(obm_pool_index(d));\n')], 'static:static_raw_fork_locked', []),
    ('fork_child_reset_twice', 'obsdmalloc.c',
     [('\telse if (mopts.settled == NULL || atomic_load_explicit(mopts.settled,'
       '\n\t    memory_order_relaxed) == OBM_SETTLED) {\n', '\telse {\n')],
     'static:static_fork_early_child', []),
    ('fork_child_trusts_wipe', 'obsdmalloc.c',
     [('\telse if (mopts.settled == NULL || atomic_load_explicit(mopts.settled,'
       '\n\t    memory_order_relaxed) == OBM_SETTLED) {\n',
       '\telse if (mopts.settled == NULL) {\n')],
     'static:static_fork_not_wiped', []),
    ('fork_early_all_reset', 'obsdmalloc.c',
     [('\t\tif (atomic_load_explicit(mopts.settled, memory_order_acquire) !=\n'
       '\t\t    OBM_NEW_CHILD) {\n', '\t\tif (0) {\n'),
      ('\t\tif (atomic_compare_exchange_strong_explicit(mopts.settled,\n'
       '\t\t    &expect, OBM_SETTLING, memory_order_acquire,\n'
       '\t\t    memory_order_acquire))\n', '\t\t(void)expect;\n')],
     'static:static_fork_early_threads', []),
    # a new child that a signal handler made here; waiting threads
    ('fork_early_only_once', 'obsdmalloc.c',
     [('\t} while (obm_is_new_child());\n\terrno = saved_errno;\n',
       '\t} while (0);\n\twhile (obm_is_new_child())\n'
       '\t\tobm_wait_for_reset(&rounds);\n\terrno = saved_errno;\n')],
     'static:static_raw_fork_again', []),
    ('fork_waiters_spin', 'obsdmalloc.c',
     [('\tif (*rounds < 100) {\n', '\tif (1) {\n')],
     'static:static_fork_early_threads,static_fork_early_pool', []),
    ('fork_waiters_spin_unslept', 'obsdmalloc.c',
     [('\tif (nanosleep(&ts, NULL) != 0 && errno != EINTR)\n'
       '\t\tobm_fork_yield();', '\t(void)nanosleep(&ts, NULL);')],
     'static:static_fork_wait_no_sleep', []),
    ('raw_fork_keeps_seed', 'obsdmalloc.c',
     [('\t */\n\tobm_reservoirs_forked();\n',
       '\t */\n\tif (!zeroed)\n\t\tobm_reservoirs_forked();\n')],
     'static:static_raw_fork_random', []),
    ('fork_early_index_first', 'obsdmalloc.c',
     [('\tif (obm_is_new_child())\n\t\tobm_early_child();\n'
       '\tobm_lock_index(obm_pool_index(d));\n',
       '\tint n = obm_pool_index(d);\n\n'
       '\tif (obm_is_new_child())\n\t\tobm_early_child();\n'
       '\tobm_lock_index(n);\n')],
     'static:static_fork_early_pool', []),
    ('fork_early_not_awaited', 'obsdmalloc.c',
     [('\tuint32_t lost = 0;\n\tint i, r;\n\n\tfor (i = 0; i < OBM_MAX_POOLS',
       '\tuint32_t lost = 0;\n\tint i, r;\n\n\tif (zeroed)\n'
       '\t\tatomic_store(mopts.settled, OBM_SETTLED_CHILD);\n'
       '\tfor (i = 0; i < OBM_MAX_POOLS')],
     'static:static_fork_early_threads', []),
    ('fork_early_reentry_waits', 'obsdmalloc.c',
     [('\tif (obm_tget(obm_settling))\n\t\twrterror(NULL, "recursive call");\n',
       '')], 'static:static_fork_settle_reentry', []),
    ('fork_busy_cleared_early', 'obsdmalloc.c',
     [('\t\t\tlost |= (uint32_t)1 << i;\n\t\t/*\n\t\t * Its owner',
       '\t\t\tlost |= (uint32_t)1 << i;\n'
       '\t\tatomic_store(&obm_mutexes[i].s.busy, 0);\n'
       '\t\t/*\n\t\t * Its owner')], 'static:static_fork_during_reset', []),
    ('fork_early_signals_open', 'obsdmalloc.c',
     [('\t\tblocked = obm_block_signals(&old);\n'
       '\t\tobm_tset(obm_settling, 1);',
       '\t\tblocked = 0;\n\t\t(void)old;\n\t\tobm_tset(obm_settling, 1);')],
     'static:static_fork_reset_signal,static_fork_reset_signal_forks', []),
    ('fork_handler_signals_open', 'obsdmalloc.c',
     [('\t\tblocked = obm_block_signals(&old);\n\t\tobm_child_reset(0);',
       '\t\tblocked = 0;\n\t\tobm_child_reset(0);')],
     'static:static_fork_reset_signal,static_fork_reset_signal_forks', []),
    ('fork_signals_stay_blocked', 'obsdmalloc.c',
     [('\t\tif (blocked)\n\t\t\tobm_restore_signals(&old);\n\t} while (',
       '\t\t(void)blocked;\n\t} while (')],
     'static:static_fork_reset_signal,static_fork_reset_signal_forks,'
     'static_fork_mask_fails', []),
    ('fork_mask_failure_ignored', 'obsdmalloc.c',
     [('\t/* before the threads library is ready there is one thread only */',
       '\tsigfillset(old);'),
      ('\t    sigprocmask(SIG_BLOCK, &all, old)) == 0;',
       '\t    sigprocmask(SIG_BLOCK, &all, old)) != -1;')],
     'static:static_fork_mask_fails', []),
    ('fork_faults_blocked', 'obsdmalloc.c',
     [('\tobm_most_signals(&all);\n\t(void)sigdelset(&all, SIGABRT);\n',
       '\t(void)sigfillset(&all);\n')],
     'static:static_fork_reset_fault', []),
    ('fork_late_init', 'obsdmalloc.c',
     [('\t\tif (!obm_threads_ready())\n\t\t\tcontinue;\n\t\tr = pthread_mutex_init',
       '\t\tr = pthread_mutex_init')], 'static:static_fork_threads_late', []),
    ('fork_late_mask', 'obsdmalloc.c',
     [('\treturn (obm_threads_ready() ? pthread_sigmask(',
       '\treturn (1 ? pthread_sigmask(')], 'static:static_fork_threads_late', []),
    ('fork_late_random_init', 'obm_random.c',
     [('\tif (obm_threads_ready() &&\n\t    pthread_mutex_init(',
       '\tif (pthread_mutex_init(')], 'static:static_fork_threads_late',
     ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    ('fork_word_cleared', 'obsdmalloc.c',
     [('\tif (w != NULL) {\n\t\tn = (size_t)(w - p);',
       '\tif (0) {\n\t\tn = (size_t)(w - p);')],
     'static:static_fork_not_wiped_threads', []),
    ('random_error_cancelled', 'obm_random.c',
     [('\t(void)obm_disable_cancel();\t\t/* see obm_abort() */\n', '')],
     'static:static_cancel_in_random', ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    ('lock_error_ignored', 'obsdmalloc.c',
     [('\t\tobm_lock_failed("cannot take a lock", r);\n', '\t\t(void)r;\n')],
     'static:static_lock_fails', []),
    ('fork_lock_error_ignored', 'obsdmalloc.c',
     [('\t\tif (r != 0)\n\t\t\tobm_lock_failed("cannot make a lock", r);\n',
       '\t\t(void)r;\n')], 'static:static_fork_lock_init_fails', []),
    ('random_lock_error_ignored', 'obm_random.c',
     [('\t\tRNG_ABORT("cannot take the random generator\'s lock");\n',
       '\t\t;\n')], 'static:static_random_lock_fails',
     ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    ('fork_random_lock_error_ignored', 'obm_random.c',
     [('\t\tRNG_ABORT("cannot make the random generator\'s lock");\n',
       '\t\t;\n')], 'static:static_fork_random_init_fails',
     ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    ('random_reentry_waits', 'obm_random.c',
     [('\tif (obm_tget(rs_entered))\n\t\tRNG_ABORT(', '\tif (0)\n\t\tRNG_ABORT(')],
     'static:static_random_reentry', ['-DOBM_SYSTEM_ARC4RANDOM=0']),
    # OBM FIX #62 to #67: realloc(), calloc() and canaries
    ('realloc_chunk_unchecked', 'obsdmalloc.c',
     [('\t\tinfo = (struct chunk_info *)r->size;\n'
       '\t\tchunknum = find_chunknum(pool, info, p, mopts.chunk_canaries);\n'
       '\t} else if',
       '\t\tinfo = (struct chunk_info *)r->size;\n'
       '\t\tif (mopts.chunk_canaries) chunknum = find_chunknum(pool, info, p, '
       '1);\n\t} else if')],
     'runner:realloc_freed_long_ago,realloc_chunk_interior,'
     'realloc_zero_interior', []),
    ('realloc_chunk_canary_unchecked', 'obsdmalloc.c',
     [('\t\tchunknum = find_chunknum(pool, info, p, mopts.chunk_canaries);\n'
       '\t} else if',
       '\t\tchunknum = find_chunknum(pool, info, p, 0);\n\t} else if')],
     'runner:realloc_canary_chunk', []),
    ('realloc_large_canary_unchecked', 'obsdmalloc.c',
     [('\t\t\tvalidate_canary(pool, p, REQSIZE(r, oldsz), oldend);\n',
       '\t\t\t(void)oldend;\n')],
     'runner:realloc_canary_same_pages,realloc_canary_shrink', []),
    ('calloc_slack_junk', 'obsdmalloc.c',
     [('\t\t\tmemset(p, 0, usable_end(sz));\n', '\t\t\tmemset(p, 0, sz);\n')],
     'runner:calloc_usable_zero', []),
    ('recallocarray_slack_junk', 'obsdmalloc.c',
     [('\tend = usable_end(newsize);\n', '\tend = newsize;\n')],
     'runner:calloc_usable_zero', []),
    ('shrink_not_recorded', 'obsdmalloc.c',
     [('\t\t\thide_canary(p, datasz, oldend);\n\t\t\tr->req = newsz + 1;\n'
       '\t\t\tif (mopts.chunk_canaries)\n\t\t\t\tfill_canary(p, newsz, oldend);'
       '\n', '')], 'runner:realloc_shrink_recorded', []),
    ('shrink_without_canary', 'obsdmalloc.c',
     [('\t\t\t\tfill_canary(p, newsz, oldend);\n', '\t\t\t\t;\n')],
     'runner:realloc_shrink_recorded_C', []),
    ('recallocarray_copies_first', 'obsdmalloc.c',
     [('\t    p != MALLOC_MOVE(r->p, sz))\n'
       '\t\twrterror(pool, "bogus pointer %p", p);\n\telse if',
       '\t    p != MALLOC_MOVE(r->p, sz))\n\t\t;\n\telse if')],
     'runner:recallocarray_interior_copy', []),
    ('recallocarray_canary_unchecked', 'obsdmalloc.c',
     [('\telse if (mopts.chunk_canaries)\n\t\tvalidate_canary(pool, p, '
       'REQSIZE(r, sz), large_end(r, p, sz));\n', '')],
     'runner:recallocarray_same_canary_large', []),
    ('recallocarray_chunk_canary_unchecked', 'obsdmalloc.c',
     [('\t\tfind_chunknum(pool, (struct chunk_info *)r->size, p,\n'
       '\t\t    mopts.chunk_canaries);\n',
       '\t\tfind_chunknum(pool, (struct chunk_info *)r->size, p, 0);\n')],
     'runner:recallocarray_same_canary', []),
    ('shifted_no_canary', 'obsdmalloc.c',
     [('\t\t\tif (mopts.chunk_canaries)\n'
       '\t\t\t\tfill_canary(p, sz - mopts.malloc_guard,\n'
       '\t\t\t\t    MALLOC_PAGESIZE -\n'
       '\t\t\t\t    ((uintptr_t)p & MALLOC_PAGEMASK));\n', '')],
     'runner:shifted_C', []),
    ('shifted_unchecked', 'obsdmalloc.c',
     [('\t\t\tvalidate_canary(pool, p, REQSIZE(r, sz),\n'
       '\t\t\t    large_end(r, p, sz));\n',
       '\t\t\tif (!MALLOC_MOVE_COND(sz))\n'
       '\t\t\t\tvalidate_canary(pool, p, REQSIZE(r, sz),\n'
       '\t\t\t\t    large_end(r, p, sz));\n')], 'runner:shifted_overflow', []),
    ('shifted_realloc_no_canary', 'obsdmalloc.c',
     [('\t\t\t */\n\t\t\tif (mopts.chunk_canaries)\n'
       '\t\t\t\tfill_canary(p, newsz, large_end(r, p, gnewsz));\n',
       '\t\t\t */\n\t\t\tif (mopts.chunk_canaries && !MALLOC_MOVE_COND(gnewsz))\n'
       '\t\t\t\tfill_canary(p, newsz, large_end(r, p, gnewsz));\n')],
     'runner:shifted_C', []),
    ('shifted_shrink_no_canary', 'obsdmalloc.c',
     [('\t\t\t}\n\t\t\tif (mopts.chunk_canaries)\n'
       '\t\t\t\tfill_canary(p, newsz, large_end(r, p, gnewsz));\n',
       '\t\t\t}\n\t\t\tif (mopts.chunk_canaries && !MALLOC_MOVE_COND(gnewsz))\n'
       '\t\t\t\tfill_canary(p, newsz, large_end(r, p, gnewsz));\n')],
     'runner:shifted_C', []),
    ('setugid_silent', 'obsdmalloc.c',
     [('\t\t\t\tif (j < 0 && getenv("OBSDMALLOC_OPTIONS") != NULL)\n',
       '\t\t\t\tif (0)\n')], 'env_failclosed', NOSETUGID),
    # the Darwin zone commit's helper name: it is the public free() once
    # OBM_PREFIX renames them, and the sanitizer builds did not compile
    ('prefix_clash', 'obsdmalloc.c',
     [('static void\nobm_free_own(void *ptr)\n',
       '#define obm_free_own obm_free\nstatic void\nobm_free(void *ptr)\n')],
     'prefix', []),
    # preloaded tests must link where libc lacks these (NetBSD)
    ('ext_linked_refs', 'tests/obm_ext.h',
     [('#ifdef OBM_EXT_LINKED\n#ifdef __cplusplus',
       '#if 1\n#ifdef __cplusplus'),
      ('#endif /* OBM_EXT_LINKED */', '#endif')], 'ext_refs', []),
]

# The malloc zone (OBM_MALLOC_ZONE: Darwin) is compiled nowhere else, so
# these mutants cannot be checked here: "make mutate" only makes sure each
# still applies (matches exactly once).  They are run on Darwin by a
# driver that builds each one, as for MUTANTS, and runs the named tests
# there ("runner:": the library inserted with DYLD_INSERT_LIBRARIES).
# Every one was caught there on 2026-12-06 (PureDarwin 26.5, arm64).
ZONE_MUTANTS = [
    # size() claims every pointer: libSystem's free() hands another
    # zone's block to the library, which aborts on it
    ('zone_claims_all', 'obsdmalloc.c',
     [('\t\tobm_unlock_pool(pool);\n\t}\n\treturn ret;\n}',
       '\t\tobm_unlock_pool(pool);\n\t}\n\treturn 1;\n}')],
     'runner:zone_foreign', []),
    # a pointer in a pool but not to a live block (and a zero-size block)
    # is left to libmalloc, which aborts with its own report, not the
    # library's diagnostics
    ('zone_bogus_unclaimed', 'obsdmalloc.c',
     [('\t\t\tret = 1;\n\t\t\tif (sz > MALLOC_MAXCHUNK) {',
       '\t\t\tif (sz > MALLOC_MAXCHUNK) {'),
      ('\t\t\tif (ret == 0)\n\t\t\t\tret = 1;\n', '')],
     'runner:free_interior_chunk,zone_malloc_size', []),
    # the library's own free() no longer returns other zones' blocks
    ('zone_other_none', 'obsdmalloc.c',
     [('\tif (p == NULL)\n\t\treturn NULL;\n\t/*\n\t * Not malloc_zone_from_ptr()',
       '\tif (1)\n\t\treturn NULL;\n\t/*\n\t * Not malloc_zone_from_ptr()')],
     'static:zone_foreign', []),
    # registered, but left behind the system's zone
    ('zone_not_first', 'obsdmalloc.c',
     [('\t\tif (front == z)\n\t\t\treturn;', '\t\tif (1)\n\t\t\treturn;')],
     'runner:zone_default,libc_uses_us', []),
    # fork() without the pool locks held
    ('zone_fork_nolocks', 'obsdmalloc.c',
     [('\tfor (i = 0; i < OBM_MAX_POOLS; i++)\n\t\tobm_mutex_lock(&obm_mutexes[i].s.m);\n'
       '\tobm_tset(obm_fork_owner, 1);',
       '\tobm_tset(obm_fork_owner, 1);'),
      ('\tfor (i = OBM_MAX_POOLS - 1; i >= 0; i--)\n'
       '\t\tobm_mutex_unlock(&obm_mutexes[i].s.m);\n', '')],
     'static:fork_threads', []),
    # the forking thread takes the locks it holds again
    ('zone_fork_owner_locks', 'obsdmalloc.c',
     [('\tif (!obm_fork_holds())\n\t\tobm_mutex_lock(',
       '\tif (1)\n\t\tobm_mutex_lock(')],
     'static:fork_handlers_allocate', []),
    # the child keeps the locks its parent's forking thread held
    ('zone_fork_child_locked', 'obsdmalloc.c',
     [('\tobm_tset(obm_fork_owner, 0);\n\tobm_atfork_child();\n',
       '\tobm_tset(obm_fork_owner, 0);\n')],
     'static:fork_handlers_allocate', []),
    # free() in a fork handler asks the system's zone, whose locks are held
    ('zone_fork_asks_others', 'obsdmalloc.c',
     [('\tif (obm_fork_holds() && obm_zone_owned(p) != 0)\n\t\treturn NULL;\n', '')],
     'static:fork_handlers_allocate', []),
    # an error in a thread with a cancellation request pending: the program's
    # handler, which another thread runs there, is cut short by SIGKILL
    ('zone_abort_cancelled', 'obm_random.c',
     [('\tfor (i = 0; i < 100 && (r == ESRCH || last); i++)\t/* a second */\n',
       '\tfor (i = 0; i < 0; i++)\n')],
     'runner:cancel_during_error_handler', []),
    # _Thread_local per-thread variables: the loader mallocs their block
    ('zone_tls', 'obm_port.h',
     [('#define OBM_TSD_KEYS\t\tOBM_MALLOC_ZONE', '#define OBM_TSD_KEYS\t\t0')],
     'runner:threads_stress', []),
]

# Mutants that some systems cannot catch, and how to measure that this is
# such a system.  Never by the system's name: a name would go stale, and
# would hide a test that stopped working.  Asked only about a mutant that
# was not caught.
#   ('unreached', edits, reason)  the mutant again, but aborting where the
#                   change makes a difference: if its test still passes, the
#                   changed code never acts here
#   ('notest', function or None, reason)  its test is not in this system's
#                   suite, or says when it runs that it is skipped here, and
#                   why; and function(), if there is one, says so too
#   ('probe', function, reason)   function() says so
# or a list of these, where systems have different reasons: one is enough
SEAL_WITNESS = [
    ('\tr = syscall(SYS_mseal, p, len, 0);\n',
     '\tr = syscall(SYS_mseal, p, len, 0);\n\tif (r == 0)\n\t\tabort();\n'),
    ('\t    PROT_READ));\n#else\n',
     '\t    PROT_READ));\n\tif (r == 0)\n\t\tabort();\n#else\n')]
SEAL_REASON = ('obsdmalloc cannot seal memory here, or a sandbox refuses it '
               '(it uses Linux 6.10+ mseal, or FreeBSD\'s PROT_MAX)')
# Where the library is a malloc zone (Darwin), the zone's lock hooks do
# the pthread_atfork() handlers' work; ZONE_MUTANTS has their mutants.
ATFORK_REASON = ('the pthread_atfork() handlers are not used here: the malloc '
                 'zone\'s lock hooks do their work')
ATFORK_WITNESS = [
    ('static void\nobm_atfork_prepare(void)\n{\n\tstruct timespec t0, t;\n'
     '\tint i, spin, timed;\n',
     'static void\nobm_atfork_prepare(void)\n{\n\tstruct timespec t0, t;\n'
     '\tint i, spin, timed;\n\n\tabort();\n')]
RAW_CHILD_WITNESS = [
    ('\t\tmopts.settled = &mopts.reservoir[0].settled;\n', '\t\tabort();\n')]
RAW_CHILD_REASON = ('the kernel cannot wipe memory in fork children, which is '
                    'how the library notices a child made past the C '
                    'library\'s fork()')
READS_REASON = 'there is no file here that opens but cannot be read'
SETID_REASON = ('no set-ID program can be made here without root: suid_setgid '
                'in make test says why')
NODUMP_WITNESS = [('\t\tobm_nodump_again(lost & 1);\n', '\t\tabort();\n')]
NODUMP_REASON = ('fork children inherit what stays out of core dumps here, or '
                 'nothing can be kept out')

LOST_REASON = ('not run: madvise() gives no memory back here, and "ulimit -v" '
               'does not work, so what the fuzzer loses on purpose would '
               'fill the machine')
NORMAL = {
    'atfork': ('unreached',
        [('\tif (pthread_atfork(obm_atfork_prepare, NULL, ',
          '\tabort();\n\tif (pthread_atfork(obm_atfork_prepare, NULL, ')],
        ATFORK_REASON),
    'fork_holds_locks': ('unreached', ATFORK_WITNESS, ATFORK_REASON),
    'fork_wait_unbounded': ('unreached', ATFORK_WITNESS, ATFORK_REASON),
    'conceal_madvise': ('notest', None,
        'the system has no way to keep a mapping out of core dumps'),
    'munmap_failure_keeps_memory': ('notest', None,
        'madvise() gives no memory back here, or the system does not show '
        'it'),
    'malloc0_lost_keeps_memory': ('notest', None,
        'madvise() gives no memory back here, or the system does not show '
        'it'),
    'fuzz_nomem_munmap': ('probe', lambda: fills_machine(),
                          LOST_REASON),
    'fuzz_nomem_open': ('probe', lambda: fills_machine(),
                          LOST_REASON),
    'pool_rng_nopid': ('notest', None,
        'the system has no fork call that skips the C library\'s fork '
        'handlers'),
    'seal_options_off': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_block_off': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_reservoir_off': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_inside_off': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_caches_off': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_library_off': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'generator_unsealed': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_old_headers': ('probe', lambda: no_mseal(),
        'the kernel has no mseal(2), or a sandbox refuses it, so there is '
        'no number to know'),
    'seal_library_all': ('unreached', SEAL_WITNESS, SEAL_REASON),
    'seal_library_data_gap': (
        'unreached',
        [('\t\tif (lo < o)\n\t\t\tobm_seal((void *)lo, o - lo, prot);\n',
          '\t\tif (lo < o) {\n\t\t\tobm_seal((void *)lo, o - lo, prot);\n'
          '\t\t\tif (!obm_seal_off)\n\t\t\t\tabort();\n\t\t}\n')],
        SEAL_REASON + ', or the library has no data before its options page'),
    'wipe_on_fork_off': ('unreached',
        [('#if defined(OBM_RANDOM_FALLBACK)\n\t(void)p;',
          '#if defined(MADV_WIPEONFORK) || defined(INHERIT_ZERO) || \\\n'
          '    defined(MAP_INHERIT_ZERO) || defined(MC_INHERIT_ZERO)\n'
          '\tabort();\n'
          '#elif defined(OBM_RANDOM_FALLBACK)\n\t(void)p;')],
        'the kernel cannot wipe memory in fork children, so there is '
        'nothing to turn off'),
    'fork_child_trusts_wipe': ('unreached',
        [('\t\tmopts.settled = &mopts.reservoir[0].settled;\n',
          '\t\tabort();\n')],
        'the kernel cannot wipe memory in fork children, so there is '
        'nothing to trust'),
    'abort_signals_only': ('notest', None, 'see its test'),
    'abort_refused_waits_pid1': ('notest', None, 'see its test'),
    'ignored_signal_kept': ('probe', lambda: ignoring_forgets(),
        'to ignore a signal that waits throws it away here, blocked or not'),
    'abort_from_outside_kept': ('probe', lambda: takes_no_signals() or
        signals_merge(),
        'a signal that waits cannot be taken here, only ignored, or two '
        'waiting SIGABRTs are one here'),
    'message_sigpipe_waits': ('probe', lambda: pipe_hangs_up(),
        'poll() here says of a pipe that nobody reads, and the message is not '
        'written'),
    'abort_trap_caught': ('notest', None, 'see its test'),
    'message_prefix_whole': ('notest', None, 'see its test'),
    'message_in_pieces': ('probe', lambda: no_packet_pipes(),
        'pipes have no packet mode here'),
    'message_to_socket_lost': ('probe', lambda: poll_knows_sockets(),
        'poll() here says that a socket takes data when it does'),
    'abort_refused_no_moment': ('probe', lambda: kill_is_at_once(),
        'a signal to the whole process arrives here before kill() returns'),
    'signals_forgotten_by_ignoring': ('probe', lambda: takes_no_signals() or
        signals_merge(),
        'sigtimedwait() leaves the signal waiting here, or there is none, so '
        'the other way is the only one; or two waiting SIGABRTs are one here'),
    'sigtimedwait_missing_ignored': ('probe', lambda: no_sigtimedwait(),
        'there is no sigtimedwait() here, so the other way is the only one'),
    'message_sigpipe_to_all': ('probe', lambda: sigpipe_to_thread(),
        'SIGPIPE goes to the thread that wrote here, or poll() says something '
        'else of a pipe that nobody reads'),
    'message_waits_poll_error': ('probe', lambda: no_poll_error(),
        'poll() here does not report an error for a full socket, or the '
        'library does not use send(2)'),
    'message_send_waits': ('probe', lambda: dontwait_is_enough(),
        'MSG_DONTWAIT is enough here, or the library does not use send(2)'),
    'poll_by_name': ('probe', lambda: no_number('SYS_poll', 'SYS_ppoll',
                                               'SYS_pollsys'),
        'this system has no number for poll(2)'),
    'send_by_name': ('probe', lambda: sends_by_name(),
        'the library does not use send(2) here, or this system has no number '
        'for it'),
    'raw_fork_error_to_parent': ('probe',
        lambda: raise_knows_children(),
        'the C library signals the right thread in a child that it did not '
        'make itself, or the system cannot signal by thread ID'),
    'raw_fork_error_unsent': ('probe',
        lambda: pthread_kill_knows_children(),
        'the system signals by thread ID, or pthread_kill() works or says '
        'that it does not in a child that the C library did not make itself'),
    # its test hangs without obsdmalloc too on some systems and is skipped, but
    # a threads library that refuses to lock twice ends the mutant before that
    'fork_takes_init_lock': ('notest', lambda: not relock_refused(),
        'see its test'),
    'fork_early_child_waits': ('notest', None, 'see its test'),
    'fork_early_all_reset': ('notest', None, 'see its test'),
    'fork_early_not_awaited': ('notest', None, 'see its test'),
    'fork_early_index_first': ('notest', None, 'see its test'),
    'fork_early_reentry_waits': ('unreached', RAW_CHILD_WITNESS,
        RAW_CHILD_REASON),
    'raw_fork_in_malloc': ('unreached', RAW_CHILD_WITNESS, RAW_CHILD_REASON),
    # Solaris, illumos: libc holds signals back meanwhile, the tests say
    'fork_early_signals_open': [('notest', None, 'see its test'),
        ('unreached', RAW_CHILD_WITNESS, RAW_CHILD_REASON)],
    'fork_signals_stay_blocked': ('unreached', RAW_CHILD_WITNESS,
        RAW_CHILD_REASON),
    'fork_busy_cleared_early': ('notest', None, 'see its test'),
    'fork_handler_signals_open': ('notest', None, 'see its test'),
    'fork_faults_blocked': ('notest', None, 'see its test'),
    'fork_word_cleared': ('notest', None, 'see its test'),
    'fork_early_only_once': ('notest', None, 'see its test'),
    'fork_waiters_spin': ('notest', None, 'see its test'),
    'fork_waiters_spin_unslept': ('notest', None, 'see its test'),
    'raw_fork_keeps_seed': ('unreached', RAW_CHILD_WITNESS, RAW_CHILD_REASON),
    'raw_fork_child_waits': ('notest', None, 'see its test'),
    'fork_child_reset_twice': ('notest', None, 'see its test'),
    'options_page_dumped': ('notest', None,
        'the system has no way to keep a mapping out of core dumps'),
    'nodump_not_again': ('unreached', NODUMP_WITNESS, NODUMP_REASON),
    'conceal_nodump_not_again': ('unreached', NODUMP_WITNESS, NODUMP_REASON),
    'conceal_table_not_again': ('unreached', NODUMP_WITNESS, NODUMP_REASON),
    'conceal_info_not_again': ('unreached', NODUMP_WITNESS, NODUMP_REASON),
    'conceal_new_records_not_again': ('unreached', NODUMP_WITNESS,
        NODUMP_REASON),
    'conceal_walk_unchecked': ('notest', None, NODUMP_REASON),
    'keys_dumped_raw_fork': ('unreached',
        [('\t\t\tobm_nodump_again(1);\n', '\t\t\tabort();\n')],
        NODUMP_REASON + ', or its test was skipped'),
    'generator_dumped_raw_fork': ('unreached',
        [(GENERATOR_NOTICED + '\t\t_rs_nodump_again();\n',
          GENERATOR_NOTICED + '#if OBM_NODUMP_AGAIN\n\t\tabort();\n#endif\n')],
        NODUMP_REASON + ', or its test was skipped'),
    'generator_nodump_not_again': ('unreached',
        [(GENERATOR_FORKED + '\t\t_rs_nodump_again();\n', GENERATOR_FORKED +
          '#if OBM_NODUMP_AGAIN\n\t\tif (rs_wipeonfork)\n\t\t\tabort();\n'
          '#endif\n')],
        NODUMP_REASON + ', or the generator is marked when it is next used, '
        'and is empty until then'),
    'setid_stale_errno': ('unreached',
        [('\terrno = 0;\n\tsecure = getauxval(at) != 0;',
          '\tabort();\n\tsecure = 0;')],
        'the C library has issetugid(), or no getauxval(), so the changed '
        'code is not built'),
    'setid_errno_changed': ('unreached',
        [('\terrno = saved_errno;\n\treturn missing ? -1 : secure;',
          '\tabort();\n\treturn missing ? -1 : secure;')],
        'the C library has issetugid(), or no getauxval(), so the changed '
        'code is not built'),
    'at_secure_missing': ('notest', None,
        'the C library has issetugid(), or no getauxval(), so the changed '
        'code is not built'),
    'randmap_above_cap': ('unreached',
        [('\tif (kmin > top)\n\t\tkmin = top;\n',
          '\tif (kmax >= top)\n\t\tabort();\n')],
        'the kernel places mappings below the limit this is about'),
    # the mutant's own range; then: is the stack in it?
    'randmap_stack_in_range': ('unreached',
        [('\tif (kmin - lo4 > top - kmin && kmin > lo4) {', '\tif (0) {'),
         (STACK_CUT, STACK_RANGE +
          '\tif (here >= lo && here < hi)\n\t\tabort();\n')],
        'the stack lies outside the range for random placement anyway'),
    'randmap_stack_growth': ('unreached',
        [(STACK_CUT, STACK_RANGE + STACK_CUT +
          '\tif (hi < here && hi > lo)\n\t\tabort();\n')],
        'the stack never cuts the range for random placement short'),
    'randmap_data_in_range': ('unreached',
        [('\tobm_range_avoid_data(&lo, &hi, da, db, wsz);\n',
          '\t{\n\t\tuintptr_t l = lo, h = hi;\n\n'
          '\t\tobm_range_avoid_data(&lo, &hi, da, db, wsz);\n'
          '\t\tif (l != lo || h != hi)\n\t\t\tabort();\n\t}\n')],
        'the data segment\'s space lies outside the range for random '
        'placement anyway'),
    'recursion': ('probe', lambda: relock_refused(),
        'the threads library refuses to lock a mutex twice (EDEADLK), so '
        'OpenBSD\'s own check stops most recursion with the same message '
        '(recursion_held tests the rest)'),
    'randmap_off': ('probe',
        lambda: kernel_scatters() and run(['sh', 'tests/noaslr.sh', 'true'])
        == 77,
        'the kernel scatters mappings by itself, which cannot be turned off '
        'for one program, so the test cannot tell who did'),
    'fork_in_malloc': [('notest', None, 'see its test'),
                       ('unreached', ATFORK_WITNESS, ATFORK_REASON)],
    'conf_read_failure_silent': ('probe', lambda: reads_every_file(),
                                 READS_REASON),
    'conf_read_failure_no_S': ('probe', lambda: reads_every_file(),
                               READS_REASON),
    'first_call_reallocarray': ('notest', None,
        'the library is set up before the test program\'s first code runs'),
    'first_call_pvalloc': ('notest', None,
        'the library is set up before the test program\'s first code runs'),
    'setid_not_seen': ('probe', lambda: no_set_id_program(), SETID_REASON),
    'setid_options_used': ('probe', lambda: no_set_id_program(), SETID_REASON),
    'setid_options_passed_on': ('probe', lambda: no_set_id_program(),
                                SETID_REASON),
    'pagesize_exit': ('probe', lambda: early_abort_exits(),
        'an abort() this early ends any program with exit status 127, as '
        'the mutant does'),
}

RELOCK_C = '''
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
int main(void) {
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
#ifdef ERRORCHECK
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
	pthread_mutex_init(&m, &a);
#endif
	alarm(3);			/* Linux: it deadlocks */
	pthread_mutex_lock(&m);
	return pthread_mutex_lock(&m) == EDEADLK ? 0 : 1;
}
'''

# as mmap_scattered in tests/obmtest.c counts, on the kernel's own mmap()
SCATTER_C = '''
#include <stdint.h>
#include <sys/mman.h>
int main(void) {
	uintptr_t a = 0, b;
	int i, close = 0;
	for (i = 0; i < 64; i++, a = b) {
		b = (uintptr_t)mmap(0, 256 * 1024, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (i > 0 && (a > b ? a - b : b - a) < 1024 * 1024)
			close++;
	}
	return close <= 16 ? 0 : 1;
}
'''


def probe(name, source, flags=()):
    """Exit status of a small C program without obsdmalloc."""
    src = os.path.join(OUT, name + '.c')
    exe = os.path.join(OUT, name)
    os.makedirs(OUT, exist_ok=True)
    with open(src, 'w') as f:
        f.write(source)
    sh(CC + TEST_FLAGS + list(flags) + ['-o', exe, src, '-lpthread'])
    return run([exe])


def relock_refused(flags=()):
    return probe('probe_relock', RELOCK_C, flags) == 0


def kernel_scatters():
    return probe('probe_scatter', SCATTER_C) == 0


MSEAL_C = '''
#include <sys/mman.h>
#include <unistd.h>
int
main(void)
{
#ifdef __linux__
	long pg = sysconf(_SC_PAGESIZE);
	void *p = mmap(0, pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p != MAP_FAILED && syscall(462, p, pg, 0) == 0;
#else
	return 0;
#endif
}
'''


def no_mseal():
    return probe('probe_mseal', MSEAL_C) == 0


PACKET_C = '''
#include <fcntl.h>
#include <unistd.h>
int main(void) {
#ifdef O_DIRECT
	char b[100];
	int fds[2];
	if (pipe2(fds, O_DIRECT) != 0 || write(fds[1], "ab", 2) != 2 ||
	    write(fds[1], "cd", 2) != 2)
		return 0;
	return read(fds[0], b, sizeof(b)) == 2;
#else
	return 0;
#endif
}
'''

SOCKET_C = '''
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
int main(void) {
	static char b[1000];
	struct pollfd p = { -1, POLLOUT, 0 };
	int fds[2], i, n = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
		return 0;
	(void)fcntl(fds[0], F_SETFL, O_NONBLOCK);
	(void)fcntl(fds[1], F_SETFL, O_NONBLOCK);
	while (write(fds[1], b, sizeof(b)) > 0)
		n++;
	while (read(fds[0], b, sizeof(b)) > 0)
		;
	for (i = 0; i < n / 3; i++)
		(void)!write(fds[1], b, sizeof(b));
	p.fd = fds[1];
	return poll(&p, 1, 0) != 1;
}
'''


KILL_NOW_C = '''
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "%s/tests/no_core.h"
static void *t(void *a) {
	kill(getpid(), SIGABRT);
	kill(getpid(), SIGKILL);
	return a;
}
int main(void) {
	int i, status;
	pthread_t p;
	for (i = 0; i < 100; i++) {
		pid_t pid = fork();
		if (pid == 0) {
			no_core();
			if (pthread_create(&p, NULL, t, NULL) == 0)
				for (;;)
					pause();
			_exit(1);
		}
		if (waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status) ||
		    WTERMSIG(status) != SIGABRT)
			return 1;
	}
	return 0;
}
''' % REPO

SIGPIPE_C = '''
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static void *t(void *a) { for (;;) pause(); return a; }
int main(void) {
	struct timespec ts = { 0, 200 * 1000 * 1000 };
	struct pollfd p = { -1, POLLOUT, 0 };
	int fds[2], status;
	pthread_t other;
	sigset_t s;
	pid_t pid;
	if (pipe(fds) != 0 || close(fds[0]) != 0)
		return 1;
	p.fd = fds[1];
	if (poll(&p, 1, 0) != 1 || (p.revents & POLLHUP) == 0)
		return 0;
	pid = fork();
	if (pid == 0) {
		signal(SIGPIPE, SIG_DFL);
		if (pthread_create(&other, NULL, t, NULL) != 0)
			_exit(1);
		(void)sigemptyset(&s);
		(void)sigaddset(&s, SIGPIPE);
		(void)pthread_sigmask(SIG_BLOCK, &s, NULL);
		(void)nanosleep(&ts, NULL);
		(void)!write(fds[1], "", 1);
		(void)nanosleep(&ts, NULL);
		_exit(0);
	}
	return waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0;
}
'''

# exits with 1 if poll() says POLLERR of a full socket, and not that it has room
POLL_ERROR_C = '''
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
int main(void) {
#ifdef SO_TIMESTAMPING
	static char b[4096];
	int i, when = 1 << 1 | 1 << 4 | 1 << 11;
	int in = socket(AF_INET, SOCK_STREAM, 0);
	int out = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in to;
	socklen_t n = sizeof(to);
	struct pollfd p = { -1, POLLOUT, 0 };
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(in, (struct sockaddr *)&to, n) != 0 || listen(in, 1) != 0 ||
	    getsockname(in, (struct sockaddr *)&to, &n) != 0 ||
	    connect(out, (struct sockaddr *)&to, n) != 0 ||
	    setsockopt(out, SOL_SOCKET, SO_TIMESTAMPING, &when, sizeof(when)))
		return 0;
	(void)fcntl(out, F_SETFL, O_NONBLOCK);
	for (i = 0; i < 10; i++) {
		while (write(out, b, sizeof(b)) > 0)
			;
		while (write(out, b, 1) > 0)
			;
		usleep(20000);
	}
	p.fd = out;
	return poll(&p, 1, 0) == 1 && (p.revents & POLLOUT) == 0;
#else
	return 0;
#endif
}
'''

# exits with 1, or is killed, if send(MSG_DONTWAIT) waits
DONTWAIT_C = '''
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
int main(void) {
	static char b[4096];
	int fds[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
		return 0;
	(void)fcntl(fds[1], F_SETFL, O_NONBLOCK);
	while (write(fds[1], b, sizeof(b)) > 0)
		;
	while (write(fds[1], b, 1) > 0)
		;
	(void)fcntl(fds[1], F_SETFL, 0);
	(void)alarm(2);
	return send(fds[1], b, 60, MSG_DONTWAIT | MSG_NOSIGNAL) != -1;
}
'''


def kill_is_at_once():
    return probe('probe_kill_now', KILL_NOW_C) == 0


def sigpipe_to_thread():
    return probe('probe_sigpipe', SIGPIPE_C) == 0


def no_send():
    """the library does not use send(2)"""
    return probe('probe_send', '#include "%s/obm_port.h"\n'
                 'int main(void) { return OBM_HAVE_SEND; }\n' % REPO) == 0


def no_sigtimedwait():
    return probe('probe_sigtimedwait', '#include "%s/obm_port.h"\n'
                 'int main(void) { return OBM_HAVE_SIGTIMEDWAIT; }\n'
                 % REPO) == 0


def takes_no_signals():
    return no_sigtimedwait() or probe('probe_takes', """
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
int main(void) {
	struct timespec none = { 0, 0 };
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR2);
	sigprocmask(SIG_BLOCK, &s, 0);
	kill(getpid(), SIGUSR2);
	if (sigtimedwait(&s, 0, &none) != SIGUSR2 || sigpending(&s) != 0)
		return 0;
	return !sigismember(&s, SIGUSR2);	/* GNU/Hurd leaves it there */
}
""") == 0


def signals_merge():
    """a signal that waits for the process and the same one for this thread
    are delivered as one (DragonFly)"""
    return probe('probe_merge', """
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
static volatile sig_atomic_t n;
static void count(int s) { (void)s; n++; }
int main(void) {
	struct sigaction sa;
	sigset_t s;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = count;
	sigaction(SIGUSR2, &sa, 0);
	sigemptyset(&s);
	sigaddset(&s, SIGUSR2);
	pthread_sigmask(SIG_BLOCK, &s, 0);
	kill(getpid(), SIGUSR2);
	raise(SIGUSR2);
	pthread_sigmask(SIG_UNBLOCK, &s, 0);
	return n != 1;
}
""") == 0


def ignoring_forgets():
    return probe('probe_ignores', """
#include <signal.h>
#include <unistd.h>
int main(void) {
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR2);
	sigprocmask(SIG_BLOCK, &s, 0);
	kill(getpid(), SIGUSR2);
	signal(SIGUSR2, SIG_IGN);
	return sigpending(&s) != 0 || sigismember(&s, SIGUSR2);
}
""") == 0


def pipe_hangs_up():
    return probe('probe_hangup', """
#include <poll.h>
#include <unistd.h>
int main(void) {
	struct pollfd p = { -1, POLLOUT, 0 };
	int fds[2];
	if (pipe(fds) != 0 || close(fds[0]) != 0)
		return 2;
	p.fd = fds[1];
	return poll(&p, 1, 0) != 1 || (p.revents & POLLHUP) == 0;
}
""") == 0


def no_poll_error():
    return no_send() or probe('probe_poll_error', POLL_ERROR_C) == 0


def dontwait_is_enough():
    return no_send() or probe('probe_dontwait', DONTWAIT_C) == 0


def no_packet_pipes():
    return probe('probe_packet', PACKET_C) == 0


def poll_knows_sockets():
    if no_send():
        return True                 # the change makes no difference
    return probe('probe_socket', SOCKET_C) == 0


def no_number(*names):
    """no such system call"""
    cond = ' || '.join('defined(%s)' % n for n in names)
    return probe('probe_number', '''
#include <sys/syscall.h>
int main(void) {
#if %s
	return 1;
#else
	return 0;
#endif
}
''' % cond) == 0


def sends_by_name():
    if no_send():
        return True                 # the change makes no difference
    return no_number('SYS_sendto')


RAISE_C = '''
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void) {
#if defined(SYS_tgkill) && defined(SYS_gettid) && defined(SYS_clone)
	int status;
	pid_t pid = (pid_t)syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
	if (pid == 0) {
		pthread_kill(pthread_self(), SIGTERM);	/* musl: the parent */
		_exit(1);
	}
	return waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status);
#else
	return 0;		/* the library uses pthread_kill() itself */
#endif
}
'''


KILL_C = '''
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "%s/tests/raw_fork.h"
int main(void) {
#if defined(SYS_tgkill) && defined(SYS_gettid)
	return 0;		/* the library uses these */
#elif defined(HAVE_RAW_FORK)
	int status;
	pid_t pid = raw_fork();
	if (pid == 0)		/* an honest error is good enough, too */
		_exit(pthread_kill(pthread_self(), SIGTERM) == 0);
	return waitpid(pid, &status, 0) != pid ||
	    (!WIFSIGNALED(status) && WEXITSTATUS(status) != 0);
#else
	return 0;		/* no such children here */
#endif
}
''' % REPO


def pthread_kill_knows_children():
    return probe('probe_kill', KILL_C) == 0


def raise_knows_children():
    return probe('probe_raise', RAISE_C) == 0


def no_set_id_program():
    """tests/check_suid.sh cannot make one: it says why"""
    r = subprocess.run(['sh', 'tests/check_suid.sh', suid_program(
        'real', build('real', 'obsdmalloc.c', [], []))], cwd=REPO,
        stdout=subprocess.PIPE, universal_newlines=True)
    return r.returncode == 0 and ' skipped (' in r.stdout


def reads_every_file():
    """no regular file that opens and cannot be read, as conf_test looks for
    one"""
    return probe('probe_mem', '''
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
int main(void) {
	struct stat st;
	char c;
	int fd = open("/proc/self/mem", O_RDONLY);
	return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == geteuid() && (st.st_mode & 022) == 0 &&
	    read(fd, &c, 1) < 0;
}
''') == 0


def early_abort_exits():
    return run(['./tests/pagesize_test'],
               {'LD_PRELOAD': os.path.abspath('tests/early_abort.so')}) == 127


def test_names():
    r = subprocess.run(['./tests/obmtest', '-l'], cwd=REPO,
                       stdout=subprocess.PIPE, universal_newlines=True)
    return set(r.stdout.split())


def skipped_here(test, static):
    """Why the runner skips this test on this machine, or None.  static: the
    static test program, for a test that needs the hooks, or None."""
    if static:
        cmd, env = static, {'OBM_TEST_STATIC': '1'}
    else:
        cmd, env = './tests/obmtest', {
            'LD_PRELOAD': os.path.join(REPO, 'libobsdmalloc.so')}
    r = subprocess.run([cmd, '-t', test], cwd=REPO,
                       env=dict(os.environ, **env),
                       stdout=subprocess.PIPE, universal_newlines=True)
    for line in r.stdout.splitlines():
        if line.startswith(test) and ' skipped (' in line:
            return line.split(' skipped (', 1)[1].rstrip(')')
    return None


LOST_LOCK = threading.Lock()
LOST = []


def lost_memory_stays():
    """Do pages that could not be unmapped keep their memory here, whatever
    the library does?  The fuzzer whose mapping calls fail then runs the
    machine out of memory and swap in seconds: on GNU/Hurd with 4 GB it died
    of SIGBUS, which counts as caught, or the whole system went down.
    static_munmap_fails_memory measures it; fuzz_long.sh asks it too."""
    with LOST_LOCK:			# mutate_test.py has threads
        if not LOST:
            exe = static_program('lost', '-obmtest', [], build(
                'lost', 'obsdmalloc.c', [], ['-DOBM_TEST_HOOKS']))
            LOST.append(skipped_here('static_munmap_fails_memory', exe)
                        is not None)
        return LOST[0]


def limit_works():
    """Does "ulimit -v" keep a program from mapping more here?"""
    exe = os.path.join(OUT, 'vm_limit')
    sh(CC + ['-o', exe, 'tests/vm_limit.c'])
    return run([exe]) == 1 and run(limited([exe], LOST_KB)) == 0


def fills_machine():
    """Would the fuzzer whose mapping calls fail run the machine out of
    memory, with nothing to stop it?  Then it is not run."""
    return lost_memory_stays() and not limit_works()


def normal_here(mutant):
    """Why no test can catch this mutant on this system, or None."""
    why = NORMAL.get(mutant[0], [])
    for w in why if isinstance(why, list) else [why]:
        reason = excused(mutant, *w)
        if reason:
            return reason
    return None


def excused(mutant, kind, arg, reason):
    """The reason, if this one holds on this system, or None."""
    name, path, _, how, extra = mutant
    if kind == 'unreached':
        holds = not check(name + '-reached', path, arg, how, extra)
    elif kind == 'notest':
        names = test_names()		# empty: obmtest does not even run
        mine = names & set(how.split(':')[1].split(','))
        static = None
        if how.startswith('static'):	# the unmutated library
            static = static_program('real', '-obmtest', [], build(
                'real', path, [], list(extra) + ['-DOBM_TEST_HOOKS']))
        said = [skipped_here(t, static) for t in sorted(mine)]
        holds = bool(names) and None not in said and (not arg or arg())
        if holds and said:
            reason = 'its test was skipped here: ' + '; '.join(said)
    else:
        holds = arg()
    return reason if holds else None


def sh(cmd, **kw):
    subprocess.check_call(cmd, cwd=REPO, **kw)


def run(cmd, env=None, timeout=180):
    try:
        r = subprocess.run(cmd, cwd=REPO, env=dict(os.environ, **(env or {})),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout)
        return r.returncode
    except subprocess.TimeoutExpired:
        return 'timeout'			# a hang also counts as caught


def read_file(path):
    with open(path) as f:
        return f.read()


def write_file(path, text):
    with open(path, 'w') as f:
        f.write(text)


def mutated(name, path, edits):
    """The text of path with the mutant's edits applied."""
    s = read_file(os.path.join(REPO, path))
    for old, new in edits:
        n = s.count(old)
        if n != 1:
            sys.exit('mutant %s: %r matches %d times in %s' % (name, old, n, path))
        s = s.replace(old, new)
    return s


def build(name, path, edits, extra, defs=()):
    """The mutated file and the other one, as objects; returns them."""
    s = mutated(name, path, edits)
    mut = os.path.join(OUT, '%s-%s' % (name, path))
    write_file(mut, s)
    # a mutated obm_port.h is read first (-include); its include guard
    # then makes the sources' own #include "obm_port.h" a no-op
    pre = ['-include', mut] if path == 'obm_port.h' else []
    objs = []
    for f in ('obsdmalloc.c', 'obm_random.c'):
        src = mut if f == path else os.path.join(REPO, f)
        o = os.path.join(OUT, '%s-%s.o' % (name, f[:-2]))
        sh(CC + LIB_FLAGS + pre + list(extra) + list(defs) +
           ['-c', src, '-o', o])
        objs.append(o)
    return objs


def shared(name, objs, tag='', ldflags=()):
    so = os.path.join(OUT, 'lib%s%s.so' % (name, tag))
    sh(CC + ['-shared', '-o', so] + list(ldflags) + objs + ['-lpthread'])
    return so


def ext_refs(name, path, edits):
    """obmtest.c, as run preloaded, with a mutated obm_ext.h: it must not
    refer to the library-only functions at all.  Caught if the program
    has such a reference (check_ext_refs.sh), or cannot even link for
    want of one -- the failure NetBSD showed.  Any other build error is
    a broken mutant and stops the run.

    The copies sit flat in tests/mutants/ ("make clean" removes only
    files there): obmtest.c finds the mutated "obm_ext.h" next to itself,
    and "../obsdmalloc.h" through -I tests."""
    write_file(os.path.join(OUT, 'obm_ext.h'), mutated(name, path, edits))
    src = os.path.join(OUT, name + '-obmtest.c')
    write_file(src, read_file(os.path.join(REPO, 'tests', 'obmtest.c')))
    exe = os.path.join(OUT, name + '-obmtest')
    r = subprocess.run(CC + TEST_FLAGS + ['-I' + os.path.join(REPO, 'tests'),
                       '-o', exe, src, '-lpthread'] + TEST_DL,
                       cwd=REPO, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, universal_newlines=True)
    if r.returncode != 0:
        # GNU ld, lld; Solaris ld ("ld: fatal: symbol referencing errors").
        # Only for a library-only function, which no libc has: an
        # undefined dlsym (a missing -ldl) must not pass as caught.
        if (('undefined reference' in r.stdout or 'undefined symbol' in r.stdout
                or 'symbol referencing errors' in r.stdout)
                and 'malloc_conceal' in r.stdout):
            return True
        sys.exit('mutant %s: obmtest.c does not build:\n%s' % (name, r.stdout))
    return run(['sh', 'tests/check_ext_refs.sh', exe]) != 0


def prefix(name, path, edits, nomem=None):
    """The mutant built with -DOBM_PREFIX and run under tests/fuzz_ops.c,
    as tests/fuzz_ops_prefix (as tests/fuzz_ops_nomem, 30 s, with the
    options nomem, if they are given).  Caught if it fails, or if the library
    does not compile there for a clash of names; any other build error
    is a broken mutant and stops the run."""
    mut = os.path.join(OUT, '%s-%s' % (name, path))
    write_file(mut, mutated(name, path, edits))
    objs = []
    inc = [] if nomem is None else ['-include', 'tests/nomem.h']
    for f in ('obsdmalloc.c', 'obm_random.c'):
        src = mut if f == path else os.path.join(REPO, f)
        o = os.path.join(OUT, '%s-prefix-%s.o' % (name, f[:-2]))
        r = subprocess.run(CC + LIB_FLAGS + inc + ['-DOBM_PREFIX', '-c', src,
                           '-o', o], cwd=REPO, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, universal_newlines=True)
        if r.returncode != 0:
            if 'redefinition of' in r.stdout:
                return True
            sys.exit('mutant %s: does not build with -DOBM_PREFIX:\n%s'
                     % (name, r.stdout))
        objs.append(o)
    exe = os.path.join(OUT, name + '-fuzz_ops_prefix')
    sh(CC + TEST_FLAGS + NOCONF + (['-DOBM_NOMEM'] if inc else []) +
       ['-DOBM_PREFIX', '-o', exe,
                                   'tests/fuzz_ops.c'] +
       objs + ['-lpthread'])
    crash = os.path.join(OUT, name + '-crash.bin')
    cmd = [exe, '-j', '2', '-t', '30' if inc else '2', '-o', crash]
    return run(capped(cmd) if inc else cmd,
               {'OBSDMALLOC_OPTIONS': nomem or ''}) != 0


SWAP_KB = 2000000
LOST_KB = 1000000	# tests/vm_limit.c asks for more than this


def limited(cmd, kb):
    return ['sh', '-c', 'ulimit -v %d && exec "$@"' % kb, 'sh'] + cmd


def capped(cmd):
    """The command, with a limit on its address space where it could use up
    the machine's memory or swap.  Then its own calls fail instead, as they
    may.  fuzz_long.sh does the same.
    Solaris and illumos take the memory of pages that could not be unmapped
    back, but keep swap space reserved for them.  With 8 GB of memory and 2
    GB of swap the fuzzer used up all of it in 30 seconds: no process could
    start, and Solaris hung.
    Where the memory itself stays (GNU/Hurd) the limit is lower: with
    SWAP_KB, less than 400 MB of 4 GB were left, with LOST_KB 2 GB."""
    if os.uname().sysname == 'SunOS':
        return limited(cmd, SWAP_KB)
    return limited(cmd, LOST_KB) if lost_memory_stays() else cmd


def static_program(name, tag, flags, objs):
    """tests/obmtest linked with these objects, which have the hooks."""
    exe = os.path.join(OUT, name + tag)
    sh(CC + TEST_FLAGS + flags + ['-DOBM_EXT_LINKED', '-o', exe,
                                  'tests/obmtest.c'] + objs + ['-lpthread'])
    return exe


def suid_program(name, objs):
    exe = os.path.join(OUT, name + '-suid')
    sh(CC + TEST_FLAGS + ['-o', exe, 'tests/suid.c'] + objs + ['-lpthread'])
    return exe


def check(name, path, edits, how, extra):
    if how == 'ext_refs':
        return ext_refs(name, path, edits)
    if how == 'prefix':
        return prefix(name, path, edits)
    if how.startswith('nomem:'):
        if fills_machine():
            return False		# not run: see NORMAL
        return prefix(name, path, edits, how[6:])
    if how.startswith('static'):
        extra = list(extra) + ['-DOBM_TEST_HOOKS']
    if how == 'conf':
        objs = build(name, path, edits, extra,
                     ['-UOBM_MALLOC_CONF', '-DOBM_TEST_SETID',
                      '-DOBM_MALLOC_CONF="tests/obmtest.conf"'])
        return run(['./tests/conf_test'],
                   {'LD_PRELOAD': shared(name, objs, '-conf')}) != 0
    if how == 'pagesize':
        objs = build(name, path, edits, extra,
                     ['-UOBM_PAGE_SHIFT', '-DOBM_PAGE_SHIFT=' + WRONG_SHIFT])
        so = shared(name, objs, '-wrongpage', WRONG_LDFLAGS)
        return run(['sh', 'tests/check_pagesize.sh', so,
                    './tests/pagesize_test',
                    os.path.abspath('tests/early_abort.so')]) != 0
    objs = build(name, path, edits, extra)
    if how.startswith('runner:'):
        so = shared(name, objs)
        return any(run(['./tests/obmtest', '-t', t], {'LD_PRELOAD': so}) != 0
                   for t in how[7:].split(','))
    if how.startswith('static'):
        kind, tests = how.split(':')
        builds = [('-obmtest', [])]
        if kind == 'static_nopie':
            # the flags of the Makefile's tests/obmtest_nopie
            builds.append(('-obmtest_nopie', ['-fno-pie', '-no-pie']))
        for tag, flags in builds:
            exe = static_program(name, tag, flags, objs)
            if any(run([exe, '-t', t], {'OBM_TEST_STATIC': '1'}) != 0
                   for t in tests.split(',')):
                return True
            # 77: randomisation cannot be turned off here
            if kind == 'static_noaslr' and any(
                    run(['sh', 'tests/noaslr.sh', exe, '-t', t],
                        {'OBM_TEST_STATIC': '1'}) not in (0, 77)
                    for t in tests.split(',')):
                return True
        return False
    if how == 'suid':
        return run(['sh', 'tests/check_suid.sh',
                    suid_program(name, objs)]) != 0
    if how == 'names':
        exe = os.path.join(OUT, name + '-own_names')
        sh(CC + TEST_FLAGS + ['-o', exe, 'tests/own_names.c'] + objs +
           ['-lpthread'])
        return run([exe], {}) != 0
    if how == 'fuzz':
        so = shared(name, objs)
        crash = os.path.join(OUT, name + '-crash.bin')
        return any(run(['./tests/fuzz_ops', '-j', '2', '-t', '8', '-o', crash],
                       {'LD_PRELOAD': so, 'OBSDMALLOC_OPTIONS': o}) != 0
                   for o in ('', 'C'))
    if how == 'opts_global':
        return run(['./tests/opts_global'],
                   {'LD_PRELOAD': shared(name, objs)}) != 0
    if how == 'build':
        a = os.path.join(OUT, 'lib%s.a' % name)
        sh(shlex.split(os.environ.get('AR', 'ar')) + ['rcs', a] + objs)
        return run(['sh', 'tests/check_build.sh', shared(name, objs), a, '0']) != 0
    if how == 'exports':
        # shared() uses no export list, so that visibility is what is
        # tested.  What the toolchain adds to every library then shows too
        # (clang on Solaris and illumos: __xpg4, __xpg6, _lib_version).
        src = os.path.join(OUT, name + '-empty.c')
        write_file(src, 'typedef int obm_empty;\n')
        empty = os.path.join(OUT, 'lib%s-empty.so' % name)
        sh(CC + ['-shared', '-fPIC', '-o', empty, src])
        return run(['sh', 'tests/check_exports.sh', shared(name, objs),
                    'check_exports', empty]) != 0
    if how == 'env_failclosed':
        return run(['sh', 'tests/check_env_failclosed.sh',
                    os.path.join(REPO, 'libobsdmalloc.so'),
                    shared(name, objs)]) != 0
    if how in ('random', 'random_fallback'):
        flags = ['-DOBM_RANDOM_FALLBACK'] if how == 'random_fallback' else []
        o = os.path.join(OUT, name + '-random.o')
        sh(CC + LIB_FLAGS + flags + ['-DOBM_SYSTEM_ARC4RANDOM=0', '-c',
           os.path.join(OUT, '%s-%s' % (name, path)), '-o', o])
        exe = os.path.join(OUT, name + '-random_test')
        sh(CC + TEST_FLAGS + ['-DOBM_SYSTEM_ARC4RANDOM=0', '-o', exe,
           'tests/random_test.c', o, '-lpthread'])
        return run([exe]) != 0
    sys.exit('mutant %s: unknown check %s' % (name, how))


# Caught by a hang where a second lock of a mutex deadlocks (Linux): say
# so before it, or the long silence looks like a problem.
SLOW = ('recursion', 'fork_holds_locks')


def main():
    only = os.environ.get('MUTANTS', '').split() or sys.argv[1:]
    os.makedirs(OUT, exist_ok=True)
    for name, path, edits, how, extra in ZONE_MUTANTS:
        mutated(name, path, edits)		# exits if it no longer applies
    missed = normal = done = 0
    for name, path, edits, how, extra in MUTANTS:
        if only and name not in only:
            continue
        done += 1
        # the name first: a stop or a hang then shows which one it was
        print('%-36s ' % ('mutant ' + name), end='')
        if name in SLOW:
            print('(may hang on purpose, up to 3 minutes) ', end='')
        sys.stdout.flush()
        if check(name, path, edits, how, extra):
            verdict = 'caught'
        else:
            why = normal_here((name, path, edits, how, extra))
            if why is None:
                missed += 1
                verdict = 'NOT CAUGHT'
            else:
                normal += 1
                verdict = 'ok (not caught, normal here): ' + why
        print(verdict)
        sys.stdout.flush()
    print('\n%d mutants: %d caught, %d not caught but normal on this system, '
          '%d failed' % (done, done - missed - normal, normal, missed))
    if missed:
        print('make mutate: FAILED.  Each NOT CAUGHT is a protection that no '
              'test guards here,\nfor no reason known: please report it with '
              'your system and compiler.')
    else:
        print('make mutate: passed.')
    return 1 if missed else 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (subprocess.CalledProcessError, SystemExit) as e:
        why = e.code if isinstance(e, SystemExit) else e
        if isinstance(why, (int, type(None))):
            raise
        print('\n%s\nmake mutate: FAILED: it stopped before the end, because '
              'of the error above.' % why)
        sys.exit(1)
