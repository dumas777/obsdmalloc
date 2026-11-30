# obsdmalloc: OpenBSD's malloc(3) as a replacement for the system malloc.
# Works with BSD make and GNU make 4.0 or later.
#
#   make              libobsdmalloc.so and libobsdmalloc.a
#   make test         build and run the tests (LD_PRELOAD and static)
#   make gnu-test     clean, then the tests with GNU only: gcc, g++,
#                     ld.bfd, ar, nm
#   make llvm-test    clean, then the tests with LLVM only: clang,
#                     clang++, ld.lld, llvm-ar, llvm-nm
#   (both toolchains are supported equally; CC, CXX, AR, NM, LDFLAGS
#    can be overridden)
#   make fuzz         op-sequence fuzzer under ASan+UBSan, FUZZ_SECS per
#                     option set (glibc; musl has no ASan)
#   make tsan         the threaded fuzzer under ThreadSanitizer
#   make fuzz-libfuzzer CC=clang     coverage-guided (clang only: gcc has
#                     no libFuzzer)
#   make mutate       break each protection in turn (tests/mutate.py) and
#                     check that a test notices; needs python3
#   make install      PREFIX=/usr/local, DESTDIR supported
#   make clean
#
# The allocator is compiled for one page size, which must equal the page
# size of the kernel it runs on (aarch64 kernels use 4K, 16K or 64K
# pages).  It is detected on the build machine; when cross-compiling, set
# it yourself:  make OBM_PAGE_SHIFT=14        # 16 KiB pages
#
# Random numbers come from the C library's arc4random(3) on FreeBSD, and
# from the embedded copy of OpenBSD's (obm_random.c) elsewhere.  Choose:
#   make OBM_SYSTEM_ARC4RANDOM=1    # the C library's (glibc 2.36+, BSDs)
#   make OBM_SYSTEM_ARC4RANDOM=0    # the embedded one

CC ?=		cc
CXX ?=		c++
AR ?=		ar
NM ?=		nm
CFLAGS ?=	-O2 -g
CXXFLAGS ?=	-O2 -g
PREFIX ?=	/usr/local
SOVERSION =	0

PAGE_SHIFT_CMD = (getconf PAGESIZE 2>/dev/null || getconf PAGE_SIZE \
		2>/dev/null || echo 4096) | awk '{ s = 0; p = $$1; \
		while (p > 1) { p /= 2; s++ } print s }'
OBM_PAGE_SHIFT != $(PAGE_SHIFT_CMD)
# For the test that a library built for the wrong page size refuses to
# run.  Plain sh, no awk: FreeBSD's awk rejected the earlier
# "print $1 == 12 ? 13 : 12" (an unparenthesised comparison in print).
OBM_WRONG_SHIFT != [ "$(OBM_PAGE_SHIFT)" = 12 ] && echo 13 || echo 12

OBM_RANDOM_DEF != [ -n "$(OBM_SYSTEM_ARC4RANDOM)" ] && \
		echo "-DOBM_SYSTEM_ARC4RANDOM=$(OBM_SYSTEM_ARC4RANDOM)" || true

# Compiler hardening for the library (gcc and clang both have these).
# Override with HARDEN_CFLAGS= to build without.
HARDEN_CFLAGS ?= -fstack-protector-strong -fstack-clash-protection \
		-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
HARDEN_ON !=	[ -n "$(HARDEN_CFLAGS)" ] && echo 1 || echo 0

# The allocator type-puns pointers, hence no strict aliasing.
OBM_CFLAGS =	-std=gnu11 -fPIC -fvisibility=hidden -fno-strict-aliasing \
		-fno-builtin -Wall -DOBM_PAGE_SHIFT=$(OBM_PAGE_SHIFT) \
		$(OBM_RANDOM_DEF) $(HARDEN_CFLAGS)
# variants built with the other generator forced
SYSRANDOM =	-UOBM_SYSTEM_ARC4RANDOM -DOBM_SYSTEM_ARC4RANDOM=1
EMBRANDOM =	-UOBM_SYSTEM_ARC4RANDOM -DOBM_SYSTEM_ARC4RANDOM=0
HARDEN_LDFLAGS = -Wl,-z,relro -Wl,-z,now
LIBS =		-lpthread

SRCS =		obsdmalloc.c obm_random.c obm_port.h obsdmalloc.h
OBJS =		obsdmalloc.o obm_random.o

all: libobsdmalloc.so libobsdmalloc.a

obsdmalloc.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -c obsdmalloc.c -o $@

obm_random.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -c obm_random.c -o $@

libobsdmalloc.a: $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

libobsdmalloc.so.$(SOVERSION): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $(HARDEN_LDFLAGS) -shared \
	    -Wl,-soname,libobsdmalloc.so.$(SOVERSION) -o $@ $(OBJS) $(LIBS)

libobsdmalloc.so: libobsdmalloc.so.$(SOVERSION)
	ln -sf libobsdmalloc.so.$(SOVERSION) $@

# --- tests ---------------------------------------------------------------
#
# The test programs are not linked with the library (except *_static):
# they run with LD_PRELOAD, the way the library is meant to be used.
# -fno-builtin stops the compiler from optimising malloc/free pairs away.

TEST_CFLAGS =	-std=gnu11 -fno-builtin -Wall -D_GNU_SOURCE
TEST_LIBS =	-lpthread
TEST_CONF =	tests/obmtest.conf

# Variants of the library: another options file, the wrong page size, and
# every uninitialised local filled with a garbage pattern.
tests/libobm_conf.so: $(SRCS) obm_random.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) \
	    -DOBM_MALLOC_CONF='"$(TEST_CONF)"' -c obsdmalloc.c \
	    -o tests/obsdmalloc_conf.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ tests/obsdmalloc_conf.o \
	    obm_random.o $(LIBS)

tests/libobm_wrongpage.so: $(SRCS) obm_random.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) \
	    -UOBM_PAGE_SHIFT -DOBM_PAGE_SHIFT=$(OBM_WRONG_SHIFT) \
	    -c obsdmalloc.c -o tests/obsdmalloc_wrongpage.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_wrongpage.o obm_random.o $(LIBS)

# As on a kernel that can neither refuse to replace a mapping nor wipe
# memory in fork children (Cygwin, older kernels): the fallback paths.
HINTONLY =	-DOBM_NO_NOREPLACE -DOBM_RANDOM_FALLBACK
tests/libobm_hintonly.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(HINTONLY) \
	    -c obsdmalloc.c -o tests/obsdmalloc_hintonly.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(HINTONLY) \
	    -c obm_random.c -o tests/obm_random_hintonly.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_hintonly.o tests/obm_random_hintonly.o $(LIBS)

tests/libobm_pattern.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) \
	    -ftrivial-auto-var-init=pattern -c obsdmalloc.c \
	    -o tests/obsdmalloc_pattern.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) \
	    -ftrivial-auto-var-init=pattern -c obm_random.c \
	    -o tests/obm_random_pattern.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ tests/obsdmalloc_pattern.o \
	    tests/obm_random_pattern.o $(LIBS)

tests/obmtest: tests/obmtest.c tests/obm_ext.h obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/obmtest.c \
	    $(TEST_LIBS)

# The suite as a program that is not PIE (FreeBSD's default), where weak
# references to the library's own functions resolve to 0 at link time:
# tests/obm_ext.h must still find them in the preloaded library.
tests/obmtest_nopie: tests/obmtest.c tests/obm_ext.h obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -fno-pie $(LDFLAGS) -no-pie -o $@ \
	    tests/obmtest.c $(TEST_LIBS)

# the same suite with the library linked in: static replacement
# The test hooks (obm_test_*) exist only in this archive, never in the
# installed library.
tests/libobm_hooks.a: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -DOBM_TEST_HOOKS \
	    -c obsdmalloc.c -o tests/obsdmalloc_hooks.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -DOBM_TEST_HOOKS \
	    -c obm_random.c -o tests/obm_random_hooks.o
	rm -f $@
	$(AR) rcs $@ tests/obsdmalloc_hooks.o tests/obm_random_hooks.o

tests/obmtest_static: tests/obmtest.c obsdmalloc.h tests/libobm_hooks.a
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/obmtest.c \
	    tests/libobm_hooks.a $(TEST_LIBS)

# ... and in a fully static program (-static), where the toolchain can
tests/obmtest_fullstatic: tests/obmtest.c obsdmalloc.h tests/libobm_hooks.a
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -static -o $@ \
	    tests/obmtest.c tests/libobm_hooks.a $(TEST_LIBS)

# -rdynamic: export malloc_options although no linked library refers to it
tests/opts_global: tests/opts_global.c obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -rdynamic -o $@ \
	    tests/opts_global.c

tests/conf_test: tests/conf_test.c obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) \
	    -DOBM_MALLOC_CONF='"$(TEST_CONF)"' -o $@ tests/conf_test.c

tests/pagesize_test: tests/pagesize_test.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/pagesize_test.c

tests/cxx_test: tests/cxx_test.cc tests/obm_ext.h
	$(CXX) $(CXXFLAGS) -std=c++17 -fno-builtin -Wall $(LDFLAGS) -o $@ \
	    tests/cxx_test.cc $(TEST_LIBS)

tests/fuzz_ops: tests/fuzz_ops.c tests/obm_ext.h obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/fuzz_ops.c \
	    $(TEST_LIBS)

# The allocator's random numbers, as this build gets them (obm_random.o is
# empty when they come from libc).  The _fallback copy is the embedded
# generator with the fork detection used where the kernel cannot wipe
# state in fork children; the _sys copy is the C library's arc4random.
tests/random_test: tests/random_test.c obm_random.o
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(OBM_RANDOM_DEF) $(LDFLAGS) -o $@ \
	    tests/random_test.c obm_random.o $(TEST_LIBS)

tests/random_test_fallback: tests/random_test.c $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(EMBRANDOM) \
	    -DOBM_RANDOM_FALLBACK -c obm_random.c \
	    -o tests/obm_random_fallback.o
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(EMBRANDOM) $(LDFLAGS) -o $@ \
	    tests/random_test.c tests/obm_random_fallback.o $(TEST_LIBS)

tests/random_test_sys: tests/random_test.c $(SRCS)
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(SYSRANDOM) $(LDFLAGS) -o $@ \
	    tests/random_test.c $(TEST_LIBS)

# which generator obm_port.h picks for this build
tests/random_mode: tests/random_mode.c obm_port.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(OBM_RANDOM_DEF) $(LDFLAGS) -o $@ \
	    tests/random_mode.c

# the library with the C library's arc4random, where libc has one
tests/libobm_sysrandom.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(SYSRANDOM) \
	    -c obsdmalloc.c -o tests/obsdmalloc_sysrandom.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(SYSRANDOM) \
	    -c obm_random.c -o tests/obm_random_sysrandom.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_sysrandom.o tests/obm_random_sysrandom.o $(LIBS)

# manual (needs root): see tests/suid.c.  tests/suid_check is the same
# program, which make test runs unprivileged (tests/check_suid.sh).
tests/suid tests/suid_check: tests/suid.c libobsdmalloc.a
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -o $@ tests/suid.c libobsdmalloc.a \
	    $(TEST_LIBS)

TESTS =		tests/obmtest tests/obmtest_static tests/opts_global \
		tests/conf_test tests/pagesize_test tests/cxx_test \
		tests/fuzz_ops tests/random_test tests/random_test_fallback \
		tests/random_mode tests/obmtest_nopie tests/suid_check
TEST_SOS =	tests/libobm_conf.so tests/libobm_wrongpage.so \
		tests/libobm_pattern.so tests/libobm_hintonly.so

test: all $(TESTS) $(TEST_SOS)
	@rc=0; lib=$$(pwd)/libobsdmalloc.so; \
	LD_PRELOAD=$$lib ./tests/obmtest || rc=1; \
	echo "--- the functions only the library has, in a non-PIE program"; \
	LD_PRELOAD=$$lib ./tests/obmtest_nopie -t conceal freezero \
	    free_sized recallocarray legacy_aligned aligned_canary_sizes \
	    | grep -v ' ok$$' || true; \
	LD_PRELOAD=$$lib ./tests/obmtest_nopie -t conceal freezero \
	    free_sized recallocarray legacy_aligned aligned_canary_sizes \
	    >/dev/null || rc=1; \
	echo "--- linked in (static replacement)"; \
	OBM_TEST_STATIC=1 ./tests/obmtest_static | grep -v ' ok$$' || true; \
	OBM_TEST_STATIC=1 ./tests/obmtest_static >/dev/null || rc=1; \
	if $(MAKE) tests/obmtest_fullstatic >/dev/null 2>&1; then \
	    echo "--- fully static program (-static)"; \
	    OBM_TEST_STATIC=1 ./tests/obmtest_fullstatic | \
	        grep -v ' ok$$' || true; \
	    OBM_TEST_STATIC=1 ./tests/obmtest_fullstatic >/dev/null || rc=1; \
	else \
	    echo "--- no static C library: fully static run skipped"; \
	fi; \
	echo "--- again, uninitialised locals filled with a pattern"; \
	LD_PRELOAD=$$(pwd)/tests/libobm_pattern.so ./tests/obmtest | \
	    grep -v ' ok$$' || true; \
	LD_PRELOAD=$$(pwd)/tests/libobm_pattern.so ./tests/obmtest \
	    >/dev/null || rc=1; \
	echo "--- again, as if mmap could not refuse to replace a mapping"; \
	OBM_TEST_HINT_ONLY=1 LD_PRELOAD=$$(pwd)/tests/libobm_hintonly.so \
	    ./tests/obmtest | grep -v ' ok$$' || true; \
	OBM_TEST_HINT_ONLY=1 LD_PRELOAD=$$(pwd)/tests/libobm_hintonly.so \
	    ./tests/obmtest >/dev/null || rc=1; \
	if $(MAKE) tests/libobm_sysrandom.so tests/random_test_sys \
	    >/dev/null 2>&1; then \
	    sys=$$(pwd)/tests/libobm_sysrandom.so; \
	    echo "--- again, with the C library's arc4random"; \
	    LD_PRELOAD=$$sys ./tests/obmtest | grep -v ' ok$$' || true; \
	    LD_PRELOAD=$$sys ./tests/obmtest >/dev/null || rc=1; \
	    NM="$(NM)" sh tests/check_random_source.sh $$sys system \
	        check_random_system || rc=1; \
	    OBM_TEST_LABEL="libc: " ./tests/random_test_sys || rc=1; \
	else \
	    echo "--- no arc4random in the C library: libc variant skipped"; \
	fi; \
	echo "---"; \
	NM="$(NM)" sh tests/check_random_source.sh libobsdmalloc.so \
	    $$(./tests/random_mode) || rc=1; \
	./tests/random_test || rc=1; \
	OBM_TEST_LABEL="fallback: " ./tests/random_test_fallback || rc=1; \
	LD_PRELOAD=$$lib ./tests/opts_global || rc=1; \
	LD_PRELOAD=$$(pwd)/tests/libobm_conf.so ./tests/conf_test || rc=1; \
	sh tests/check_pagesize.sh $$(pwd)/tests/libobm_wrongpage.so \
	    ./tests/pagesize_test || rc=1; \
	NM="$(NM)" sh tests/check_exports.sh libobsdmalloc.so || rc=1; \
	NM="$(NM)" sh tests/check_ext_refs.sh tests/obmtest \
	    tests/obmtest_nopie tests/fuzz_ops tests/cxx_test || rc=1; \
	sh tests/check_suid.sh ./tests/suid_check || rc=1; \
	NM="$(NM)" sh tests/check_build.sh libobsdmalloc.so libobsdmalloc.a \
	    $(HARDEN_ON) || rc=1; \
	LD_PRELOAD=$$lib ./tests/cxx_test || rc=1; \
	if LD_PRELOAD=$$lib ./tests/fuzz_ops -j 4 -t 3 \
	    -o tests/fuzz-crash-preload.bin >/dev/null 2>&1; \
	then printf '%-24s ok\n' fuzz_ops_preload; \
	else printf '%-24s FAIL\n' fuzz_ops_preload; rc=1; fi; \
	sh tests/replay.sh tests/fuzz_ops $$lib || rc=1; \
	sh tests/preload_programs.sh libobsdmalloc.so || rc=1; \
	exit $$rc

# Mutation checks: break one protection at a time (tests/mutate.py lists
# them) and require a test to fail.  MUTANTS="name ..." picks some.
PYTHON ?=	python3
MUTANTS ?=

mutate: all tests/obmtest tests/conf_test tests/opts_global \
	    tests/pagesize_test tests/fuzz_ops
	CC="$(CC)" NM="$(NM)" OBM_PAGE_SHIFT="$(OBM_PAGE_SHIFT)" \
	    MUTANTS="$(MUTANTS)" \
	    $(PYTHON) tests/mutate.py

gnu-test:
	$(MAKE) clean
	$(MAKE) test CC=gcc CXX=g++ AR=ar NM=nm \
	    LDFLAGS="$(LDFLAGS) -fuse-ld=bfd"

llvm-test:
	$(MAKE) clean
	$(MAKE) test CC=clang CXX=clang++ AR=llvm-ar NM=llvm-nm \
	    LDFLAGS="$(LDFLAGS) -fuse-ld=lld"

# --- fuzzing -------------------------------------------------------------
#
# Sanitizers bring their own malloc, so these builds compile the library
# with -DOBM_PREFIX: it then exports obm_malloc() and so on, and the
# fuzzer calls those (tests/obm_prefix.h).  A failing input is saved as
# tests/fuzz-crash-<options>-j<threads>.bin; replay it with
#   OBSDMALLOC_OPTIONS=<options> ./tests/fuzz_ops_san <file>
# Inputs that ever found a bug go into tests/regressions/.

SAN =		-U_FORTIFY_SOURCE -fsanitize=address,undefined \
		-fno-sanitize-recover=all \
		-fno-omit-frame-pointer
FUZZ_SECS =	30
FUZZ_OPTS =	none C F G J JJ S R U CFGJ "<<<<<<" ">>>>" "++++" "--"
PREFIX_SRCS =	obsdmalloc.c obm_random.c

tests/fuzz_ops_san: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	$(CC) -O1 -g $(SAN) $(CPPFLAGS) $(OBM_CFLAGS) -DOBM_PREFIX -o $@ \
	    tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS)

fuzz: tests/fuzz_ops_san
	@rc=0; for o in $(FUZZ_OPTS); do \
	    [ "$$o" = none ] && v= || v=$$o; \
	    for j in 1 4; do \
	        OBSDMALLOC_OPTIONS="$$v" ./tests/fuzz_ops_san -j $$j \
	            -t $(FUZZ_SECS) -o "tests/fuzz-crash-$$o-j$$j.bin" \
	            || { echo "FAILED: options '$$v', $$j thread(s)"; rc=1; }; \
	    done; \
	done; exit $$rc

tests/fuzz_ops_tsan: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	$(CC) -O1 -g -fsanitize=thread $(CPPFLAGS) $(OBM_CFLAGS) \
	    -U_FORTIFY_SOURCE -DOBM_PREFIX \
	    -o $@ tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS)

tsan: tests/fuzz_ops_tsan
	./tests/fuzz_ops_tsan -j 4 -t $(FUZZ_SECS)

tests/fuzz_ops_libfuzzer: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	$(CC) -O1 -g -fsanitize=fuzzer,address,undefined $(CPPFLAGS) \
	    $(OBM_CFLAGS) -U_FORTIFY_SOURCE -DOBM_PREFIX -DOBM_LIBFUZZER -o $@ \
	    tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS)

fuzz-libfuzzer: tests/fuzz_ops_libfuzzer
	mkdir -p tests/corpus
	./tests/fuzz_ops_libfuzzer -max_total_time=$(FUZZ_SECS) tests/corpus

# --- install -------------------------------------------------------------

install: all
	install -d -m 755 $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib
	install -m 644 obsdmalloc.h $(DESTDIR)$(PREFIX)/include/
	install -m 644 libobsdmalloc.a $(DESTDIR)$(PREFIX)/lib/
	install -m 755 libobsdmalloc.so.$(SOVERSION) $(DESTDIR)$(PREFIX)/lib/
	ln -sf libobsdmalloc.so.$(SOVERSION) \
	    $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.so

clean:
	rm -f $(OBJS) libobsdmalloc.a libobsdmalloc.so \
	    libobsdmalloc.so.$(SOVERSION) tests/*.o $(TESTS) $(TEST_SOS) \
	    tests/suid tests/fuzz_ops_san tests/fuzz_ops_tsan \
	    tests/fuzz_ops_libfuzzer $(TEST_CONF) tests/preload-tmp/* \
	    tests/random_test_sys tests/libobm_sysrandom.so tests/obmtest_fullstatic \
	    tests/libobm_hooks.a
	if [ -d tests/preload-tmp ]; then rmdir tests/preload-tmp; fi
	rm -f tests/mutants/*
	if [ -d tests/mutants ]; then rmdir tests/mutants; fi

.PHONY: all test mutate gnu-test llvm-test fuzz tsan fuzz-libfuzzer install clean
