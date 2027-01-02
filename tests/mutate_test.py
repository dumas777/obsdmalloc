#!/usr/bin/env python3
"""Tests of tests/mutate.py's own verdicts ("make mutate-test").

A mutant that no test catches is reported as normal only where a
measurement shows why (mutate.NORMAL); any other one must stay a failure.
Systems without a feature are imitated by hiding its macro from the
compiler.  Run from the top of the checkout, as mutate.py is.
"""
import concurrent.futures
import contextlib
import io
import os
import subprocess
import sys
import types
import unittest

sys.path.insert(0, os.path.join(os.getcwd(), 'tests'))
import mutate                                               # noqa: E402

HIDE = '''#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/syscall.h>
'''


def verdicts(names, mutants=None):
    """mutate.main() on these mutants: (exit status, output)."""
    out = io.StringIO()
    old_env, old = os.environ.get('MUTANTS'), mutate.MUTANTS
    os.environ['MUTANTS'] = names
    if mutants is not None:
        mutate.MUTANTS = mutants
    try:
        with contextlib.redirect_stdout(out):
            rc = mutate.main()
    finally:
        mutate.MUTANTS = old
        if old_env is None:
            del os.environ['MUTANTS']
        else:
            os.environ['MUTANTS'] = old_env
    return rc, out.getvalue()


@contextlib.contextmanager
def hidden(*macros, then=''):
    """Compile everything as on a system that lacks these macros; then is
    C to add after that."""
    os.makedirs(mutate.OUT, exist_ok=True)
    h = os.path.join(mutate.OUT, 'hide.h')
    with open(h, 'w') as f:
        f.write(HIDE + ''.join('#undef %s\n' % m for m in macros) + then)
    old = mutate.CC
    mutate.CC = old + ['-include', h]
    try:
        yield
    finally:
        mutate.CC = old


class RealCode(unittest.TestCase):
    """"Caught" means something only if the same check passes without the
    mutation.  Until 2026-12-23 both page-size mutants were built for the
    right page size, so check_pagesize.sh failed whatever they changed."""

    def test_every_check_passes(self):
        checks = []
        for _, path, _, how, extra in mutate.MUTANTS:
            c = (path if path not in ('obsdmalloc.c', 'obm_random.c')
                 else 'obsdmalloc.c', how, tuple(extra))
            if how.startswith('random'):
                c = (path,) + c[1:]
            if c not in checks:
                checks.append(c)
        os.makedirs(mutate.OUT, exist_ok=True)

        def fails(i):
            path, how, extra = checks[i]
            return mutate.check('real%d' % i, path, [], how, list(extra))

        n = max(1, min(4, (os.cpu_count() or 1) // 2))
        with concurrent.futures.ThreadPoolExecutor(n) as pool:
            bad = [checks[i][1] for i, f in
                   enumerate(pool.map(fails, range(len(checks)))) if f]
        self.assertEqual(bad, [], 'these fail on the real code too')


class Verdicts(unittest.TestCase):
    def normal(self, names):
        rc, out = verdicts(names)
        self.assertEqual(rc, 0, out)
        self.assertNotIn('NOT CAUGHT', out)
        self.assertEqual(out.count('not caught, normal here'),
                         len(names.split()), out)

    def test_no_sealing(self):
        # Without the headers' number the library uses its own (OBM FIX
        # #37), so on Linux: a kernel that does not have the call.
        with hidden('SYS_mseal', 'PROT_MAX',
                    then='#ifdef __linux__\n#define SYS_mseal (-1)\n'
                         '#endif\n'):
            self.normal('seal_options_off seal_block_off')

    def test_no_wipe_on_fork(self):
        with hidden('MADV_WIPEONFORK', 'INHERIT_ZERO', 'MAP_INHERIT_ZERO',
                    'MC_INHERIT_ZERO'):
            self.normal('wipe_on_fork_off')

    def test_test_not_built(self):
        old = mutate.test_names
        mutate.test_names = lambda: {'mmap_scattered'}
        old_check, mutate.check = mutate.check, lambda *a: False
        try:
            self.normal('conceal_madvise pool_rng_nopid')
        finally:
            mutate.test_names, mutate.check = old, old_check

    def test_test_skipped(self):
        """A test that says it cannot check anything here is an excuse, in
        its own words; one that ran is none."""
        old_check, mutate.check = mutate.check, lambda *a: False
        old = mutate.skipped_here
        mutate.skipped_here = lambda t, static: 'core dumps are off'
        try:
            rc, out = verdicts('conceal_madvise')
            mutate.skipped_here = lambda t, static: None
            rc2, out2 = verdicts('conceal_madvise')
        finally:
            mutate.check, mutate.skipped_here = old_check, old
        if 'conceal_nodump' in mutate.test_names():
            self.assertEqual(rc, 0, out)
            self.assertIn('core dumps are off', out)
            self.assertEqual(rc2, 1, out2)

    def test_fills_machine(self):
        """The fuzzer whose mapping calls fail is not run where that would
        fill the machine, and is run everywhere else."""
        ran = []
        old = mutate.lost_memory_stays, mutate.limit_works, mutate.prefix
        mutate.prefix = lambda *a: ran.append(a) or True
        try:
            mutate.lost_memory_stays = lambda: True
            mutate.limit_works = lambda: False
            self.normal('fuzz_nomem_munmap fuzz_nomem_open')
            self.assertEqual(ran, [])
            for stays, works in (True, True), (False, False):
                mutate.lost_memory_stays = lambda: stays
                mutate.limit_works = lambda: works
                rc, out = verdicts('fuzz_nomem_munmap fuzz_nomem_open')
                self.assertEqual((rc, len(ran)), (0, 2), out)
                self.assertNotIn('normal here', out)
                del ran[:]
        finally:
            mutate.lost_memory_stays, mutate.limit_works, mutate.prefix = old

    def test_limit_works(self):
        """It is asked with a program that wants more than the limit: one
        that always gets it, or never, is no proof."""
        os.makedirs(mutate.OUT, exist_ok=True)
        if os.uname().sysname == 'Linux':
            self.assertTrue(mutate.limit_works())
        old = mutate.run
        try:
            for free, limited in (1, 0), (1, 1), (0, 0), (0, 1):
                mutate.run = lambda c: limited if 'ulimit' in str(c) else free
                self.assertEqual(mutate.limit_works(),
                                 (free, limited) == (1, 0))
        finally:
            mutate.run = old

    def test_capped(self):
        """The limit is there where the fuzzer could use up the memory or
        the swap space, the command still gets its arguments, and nothing
        changes elsewhere."""
        show = ['sh', '-c', 'echo "$1 $(ulimit -v)"', 'sh', 'a b']
        uname, old = mutate.os.uname, mutate.lost_memory_stays
        try:
            for name, stays, kb in (('SunOS', False, mutate.SWAP_KB),
                                    ('GNU', True, mutate.LOST_KB),
                                    ('Linux', False, None)):
                mutate.os.uname = lambda: types.SimpleNamespace(sysname=name)
                mutate.lost_memory_stays = lambda: stays
                cmd = mutate.capped(show)
                if kb is None:
                    self.assertEqual(cmd, show)
                else:
                    self.assertEqual(subprocess.check_output(
                        cmd, universal_newlines=True), 'a b %d\n' % kb)
        finally:
            mutate.os.uname, mutate.lost_memory_stays = uname, old

    def test_unexplained_survivor_fails(self):
        """A test that notices nothing: still a failure."""
        m = [(n, p, e, 'runner:message_format', x)
             for n, p, e, h, x in mutate.MUTANTS if n == 'free_sized_nocheck']
        rc, out = verdicts('free_sized_nocheck', m)
        self.assertEqual(rc, 1, out)
        self.assertIn('NOT CAUGHT', out)

    def test_stopped_early_says_failed(self):
        """A compiler that fails: a verdict all the same, no traceback."""
        r = subprocess.run([sys.executable, 'tests/mutate.py'],
                           env=dict(os.environ, CC='false', MUTANTS='msgfmt'),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           universal_newlines=True)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('make mutate: FAILED', r.stdout)
        self.assertNotIn('Traceback', r.stdout)

    def test_reason_never_covers_a_caught_mutant(self):
        """Where a mutant is caught, its excuse must not hold: else it
        would also hide the test rotting.  (recursion is left to its
        probe: catching it takes a 60 s hang.)"""
        for m in mutate.MUTANTS:
            if m[0] not in mutate.NORMAL or m[0] == 'recursion':
                continue
            with self.subTest(m[0]):
                self.assertNotEqual(mutate.check(*m),
                                    mutate.normal_here(m) is not None)

    def test_static_test_skipped(self):
        """Only the static program can say whether a static_* test is
        skipped here: the preloaded one always skips them.  (This one is
        skipped under option S.)"""
        m = ('excuse', 'obsdmalloc.c', [],
             'static:static_fork_freezero_bogus', [])
        mutate.NORMAL['excuse'] = ('notest', None, 'none')
        try:
            self.assertIsNone(mutate.normal_here(m))
            os.environ['OBM_TEST_OPTIONS'] = 'S'
            self.assertIsNotNone(mutate.normal_here(m))
        finally:
            os.environ.pop('OBM_TEST_OPTIONS', None)
            del mutate.NORMAL['excuse']

    def test_relock_probe(self):
        """Linux's default mutex deadlocks; an error-checking one is what
        the BSDs' and Solaris' default does."""
        if sys.platform.startswith('linux'):
            self.assertFalse(mutate.relock_refused())
        self.assertTrue(mutate.relock_refused(['-DERRORCHECK']))


if __name__ == '__main__':
    unittest.main(verbosity=2)
