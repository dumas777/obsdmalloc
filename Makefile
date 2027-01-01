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
#                     option set.  musl too (Alpine: gcc as is, clang
#                     with the compiler-rt package); where LeakSanitizer
#                     cannot start (a sandbox without ptrace), run with
#                     ASAN_OPTIONS=detect_leaks=0
#   make fuzz-nomem   the same runs with mmap(), mprotect() and munmap()
#                     failing now and then, as they do when memory or the
#                     kernel's limit on mappings runs out
#   make tsan         the threaded fuzzer under ThreadSanitizer,
#                     FUZZ_M_SECS with the default options, then
#                     FUZZ_SECS under m (see the target) (on musl
#                     clang only: gcc's runtime aborts in any threaded
#                     program with initial-exec TLS)
#   make msan CC=clang     the runs of make fuzz under MemorySanitizer
#                     (clang only: gcc has none)
#   make fuzz-libfuzzer CC=clang     coverage-guided (clang only: gcc has
#                     no libFuzzer; on Alpine it needs compiler-rt);
#                     split as make tsan is
#   make mutate       break each protection in turn (tests/mutate.py) and
#                     check that a test notices; needs python3
#   make mutate-test  the tests of tests/mutate.py itself
#   (TESTING.md: what these print, and what is normal on which system)
#   make install      PREFIX=/usr/local, DESTDIR supported
#   make clean
#
# The allocator is compiled for one page size, which must equal the page
# size of the kernel it runs on (aarch64 kernels use 4K, 16K or 64K
# pages).  It is detected on the build machine; when cross-compiling, set
# it yourself:  make OBM_PAGE_SHIFT=14        # 16 KiB pages
#
# Random numbers come from the embedded copy of OpenBSD's arc4random(3),
# obm_random.c.  To use the C library's instead (glibc 2.36+, BSDs; not on
# FreeBSD, where a fork child can then hang):
#   make OBM_SYSTEM_ARC4RANDOM=1

CC ?=		cc
CXX ?=		c++
AR ?=		ar
# The checks need GNU or LLVM nm (-D, --defined-only): the first of nm,
# gnm and llvm-nm that answers --version (Solaris' own nm does not).
NM_FOUND !=	for n in nm gnm llvm-nm; do \
		    $$n --version >/dev/null 2>&1 && { echo $$n; exit 0; }; \
		done; echo nm
NM ?=		$(NM_FOUND)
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

# Compiler hardening for the library: each flag is used only if this
# compiler accepts it (-fstack-clash-protection: gcc 8, clang 11).
# Override with HARDEN_CFLAGS= on the command line to build without.
# Each is tried on a program that really uses it, compiled and linked:
# the stack protector needs __stack_chk_fail at link time, which some C
# libraries leave to libssp (Solaris).  -fcf-protection (x86_64) and
# -mbranch-protection (aarch64): landing pads for indirect branches, and
# return addresses kept on the CPU's shadow stack or signed (OBM FIX #34).
HARDEN_WANT =	-fstack-protector-strong -fstack-clash-protection \
		-fcf-protection=full -mbranch-protection=standard
OBM_SSP_PROG =	printf 'int f(char *);\nint g(void) { char b[64]; return f(b); }\nint f(char *p) { return p[0]; }\nint main(void) { return g(); }\n'
HARDEN_CFLAGS != for f in $(HARDEN_WANT); do \
		    $(OBM_SSP_PROG) | $(CC) -Werror $$f -x c - \
		    -o obm_ldprobe.out >/dev/null 2>&1 && printf '%s ' "$$f"; \
		done; rm -f obm_ldprobe.out; \
		echo '-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2'
# Where the protector links only when the flag is also given at link time
# (gcc and clang then add libssp), every link that takes the library's
# objects gets it too.  Programs that link libobsdmalloc.a must do the
# same there.
HARDEN_LINK !=	case "$(HARDEN_CFLAGS)" in *-fstack-protector-strong*) \
		    $(OBM_SSP_PROG) | $(CC) -fstack-protector-strong -x c -c - \
		    -o obm_ldprobe.o >/dev/null 2>&1; \
		    $(CC) obm_ldprobe.o -o obm_ldprobe.out >/dev/null 2>&1 || \
		    echo -fstack-protector-strong; \
		    rm -f obm_ldprobe.o obm_ldprobe.out;; esac
HARDEN_ON !=	case "$(HARDEN_CFLAGS)" in *-fstack-protector*) echo 1;; \
		*) echo 0;; esac

# The allocator type-puns pointers, hence no strict aliasing.
OBM_CFLAGS =	-std=gnu11 -fPIC -fvisibility=hidden -fno-strict-aliasing \
		-fno-builtin -Wall -DOBM_PAGE_SHIFT=$(OBM_PAGE_SHIFT) \
		$(OBM_RANDOM_DEF) $(HARDEN_CFLAGS)
# variants built with the other generator forced
SYSRANDOM =	-UOBM_SYSTEM_ARC4RANDOM -DOBM_SYSTEM_ARC4RANDOM=1
EMBRANDOM =	-UOBM_SYSTEM_ARC4RANDOM -DOBM_SYSTEM_ARC4RANDOM=0
# ... and the linker's: read-only relocations, bound at load time.  Each
# only where this linker accepts it.
HARDEN_LDFLAGS != for f in -Wl,-z,relro -Wl,-z,now; do \
		    echo 'int obm_x;' | $(CC) -shared -fPIC $$f -x c \
		    -o obm_ldprobe.out - >/dev/null 2>&1 && printf '%s ' "$$f"; \
		done; rm -f obm_ldprobe.out
# The shared library's version script (obm_exports.map, below): GNU ld
# and lld take it as is, Solaris ld only with -z gnu-version-script-compat,
# illumos ld (which has neither) as a mapfile with -M: its old mapfile
# syntax is the same text.  Mach-O linkers (Darwin's ld and ld64.lld) take
# none of these, but a plain list of symbols (obm_exports.sym, below).
# Last, and tried with a real list: GNU ld reads that option as -e and a
# file to link.  Where none works, the exports rest on visibility alone.
OBM_EXPORT_LDFLAGS != echo '{ global: obm_x; local: *; };' > obm_ldprobe.map; \
		echo _obm_x > obm_ldprobe.sym; \
		for f in -Wl,--version-script= \
		    '-Wl,-z,gnu-version-script-compat -Wl,--version-script=' \
		    -Wl,-M, -Wl,-exported_symbols_list,; do \
		    case $$f in *symbols_list*) x=sym;; *) x=map;; esac; \
		    echo 'int obm_x;' | $(CC) $(LDFLAGS) -shared -fPIC \
		    $${f}obm_ldprobe.$$x -x c \
		    -o obm_ldprobe.out - >/dev/null 2>&1 && \
		    { echo "$${f}obm_exports.$$x"; break; }; \
		done; rm -f obm_ldprobe.map obm_ldprobe.sym obm_ldprobe.out
# The shared library's own name: -h (ELF linkers), else -install_name
# (Mach-O: Darwin's ld64 and ld64.lld have no -h).
OBM_SONAME_LDFLAG != for f in -Wl,-h, -Wl,-install_name,; do \
		    echo 'int obm_x;' | $(CC) $(LDFLAGS) -shared -fPIC \
		    $${f}obm_x -x c -o obm_ldprobe.out - >/dev/null 2>&1 && \
		    { echo "$$f"; break; }; \
		done; rm -f obm_ldprobe.out
LIBS =		-lpthread $(HARDEN_LINK)
# A library built for pages larger than 4K gets its segments aligned to
# that size, where the linker takes -z max-page-size.  Otherwise a
# page-aligned bss can end up in a LOAD segment of its own with no file
# data, which DragonFly's loader rejects ("mmap of data failed") before
# the library can say anything.  Only for larger pages: the linker's own
# default (64K on aarch64) is never lowered.
OBM_PAGE_LDPROBE = >/dev/null 2>&1 && echo "$$f"; rm -f obm_ldprobe.out
OBM_PAGE_LDFLAGS != s=$(OBM_PAGE_SHIFT); [ "$$s" -gt 12 ] && \
		f="-Wl,-z,max-page-size=$$((1 << s))" && \
		echo 'int obm_x;' | $(CC) -shared -fPIC $$f -x c \
		-o obm_ldprobe.out - $(OBM_PAGE_LDPROBE)
OBM_WRONG_LDFLAGS != s=$(OBM_WRONG_SHIFT); [ "$$s" -gt 12 ] && \
		f="-Wl,-z,max-page-size=$$((1 << s))" && \
		echo 'int obm_x;' | $(CC) -shared -fPIC $$f -x c \
		-o obm_ldprobe.out - $(OBM_PAGE_LDPROBE)

SRCS =		obsdmalloc.c obm_random.c obm_port.h obsdmalloc.h obm_config.h
OBJS =		obsdmalloc.o obm_random.o
# The shared library's obsdmalloc.o is compiled apart: only there may the
# library seal the segments it is in (OBM FIX #33; every test library that
# is linked -shared gets the flag too).
OBM_SHARED =	-DOBM_SHARED_LIB
SO_OBJS =	obsdmalloc_so.o obm_random.o

all: libobsdmalloc.so libobsdmalloc.a

# What the C library has that no header can tell (functions): each
# OBM_PROBE_<name> in obm_port.h is a tiny program, and obm_config.h
# records which of them this compiler can build and link.  NONE must
# work, or the probes mean nothing.
OBM_PROBES =	SEND SIGTIMEDWAIT ISSETUGID GETAUXVAL GETPROGNAME \
		INVOCATION_NAME PROGNAME ARC4RANDOM USABLE_CONST SBRK DL_ITERATE_PHDR HURD_IO
OBM_PROBE_CC =	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) \
		-Werror=implicit-function-declaration -DOBM_PROBE

obm_config.h: obm_port.h Makefile
	@$(OBM_PROBE_CC) -DOBM_PROBE_NONE -x c obm_port.h -o obm_probe.out \
	    $(LIBS) || { echo "obsdmalloc: $(CC) cannot build a program" \
	    "from obm_port.h (OBM_PROBE_NONE)" >&2; exit 1; }
	@{ echo '/* generated by make from the OBM_PROBE_* in obm_port.h */'; \
	echo '#define OBM_CONFIGURED 1'; \
	for p in $(OBM_PROBES); do \
	    if $(OBM_PROBE_CC) -DOBM_PROBE_$$p -x c obm_port.h \
	        -o obm_probe.out $(LIBS) >/dev/null 2>&1; \
	    then v=1; else v=0; fi; \
	    echo "#ifndef OBM_HAVE_$$p"; \
	    echo "#define OBM_HAVE_$$p $$v"; \
	    echo "#endif"; \
	done; } > obm_config.h.tmp
	@rm -f obm_probe.out
	@mv obm_config.h.tmp obm_config.h
	@echo "obm_config.h:" $$(sed -n 's/^#define OBM_HAVE_//p' obm_config.h | \
	    tr ' ' '=')

obsdmalloc.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -c obsdmalloc.c -o $@

obsdmalloc_so.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(OBM_SHARED) \
	    -c obsdmalloc.c -o $@

obm_random.o: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -c obm_random.c -o $@

libobsdmalloc.a: $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

libobsdmalloc.so.$(SOVERSION): $(SO_OBJS) obm_exports.map obm_exports.sym
	$(CC) $(CFLAGS) $(LDFLAGS) $(HARDEN_LDFLAGS) $(OBM_PAGE_LDFLAGS) \
	    $(OBM_EXPORT_LDFLAGS) -shared \
	    $(OBM_SONAME_LDFLAG)libobsdmalloc.so.$(SOVERSION) -o $@ \
	    $(SO_OBJS) $(LIBS)

libobsdmalloc.so: libobsdmalloc.so.$(SOVERSION)
	ln -sf libobsdmalloc.so.$(SOVERSION) $@

# The library's exports, enforced by the linker as well as by visibility
# (OBM FIX #20):
# a toolchain can link objects of its own into every shared library, and
# their symbols are exported (clang on Solaris adds values-Xa.o and
# values-xpg6.o: __xpg4, __xpg6, _lib_version, which pick libc's
# standards mode).  tests/check_exports.sh holds the same list.
OBM_API =	aligned_alloc calloc calloc_conceal free free_aligned_sized \
		free_sized freezero malloc malloc_conceal malloc_options \
		malloc_usable_size memalign posix_memalign pvalloc realloc \
		reallocarray recallocarray valloc
obm_exports.map: Makefile
	{ echo '{'; echo '  global:'; \
	  for s in $(OBM_API); do echo "    $$s;"; done; \
	  echo '  local: *;'; echo '};'; } > $@
# the same for Mach-O, where C names have a leading underscore
obm_exports.sym: Makefile
	for s in $(OBM_API); do echo "_$$s"; done > $@

# --- tests ---------------------------------------------------------------
#
# The test programs are not linked with the library (except *_static):
# they run with LD_PRELOAD, the way the library is meant to be used.
# -fno-builtin stops the compiler from optimising malloc/free pairs away.

# The tests overflow blocks on purpose: a fortified C library would stop
# them before the allocator could (Darwin's headers fortify by default
# when optimising: canary_uniform_overwrite died in __memset_chk).
# _POSIX_PTHREAD_SEMANTICS: illumos' headers declare the draft-POSIX
# getpwnam_r()/getpwuid_r() (4 arguments) without it, even with
# __EXTENSIONS__ (Solaris 11.4 made POSIX the default); others ignore it.
# _REENTRANT: without it illumos' errno is one for all threads (OBM FIX #48).
TEST_CFLAGS =	-std=gnu11 -fno-builtin -Wall -D_GNU_SOURCE -D_DEFAULT_SOURCE \
		-D__EXTENSIONS__ -D_POSIX_PTHREAD_SEMANTICS -D_REENTRANT \
		-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
# dlsym() is in libdl before glibc 2.34; link it wherever it exists
TEST_DL !=	echo 'int main(void) { return 0; }' | $(CC) -x c - -ldl \
		    -o obm_ldprobe.out >/dev/null 2>&1 && echo -ldl; \
		rm -f obm_ldprobe.out
TEST_LIBS =	-lpthread $(TEST_DL) $(HARDEN_LINK)
# The suite refers weakly to the test hooks, which only the static suites
# link.  ELF linkers leave such a reference at 0; Mach-O's refuses it
# unless told to leave undefined symbols to the loader (which binds a
# missing weak one to 0 as well).  Empty wherever the plain link works.
OBM_WEAK_PROG =	printf 'int obm_w(void);\n\043pragma weak obm_w\nint main(void) { return obm_w ? obm_w() : 0; }\n'
TEST_WEAK_LDFLAGS != $(OBM_WEAK_PROG) | $(CC) $(LDFLAGS) -x c - \
		    -o obm_ldprobe.out >/dev/null 2>&1 || \
		    { f=-Wl,-undefined,dynamic_lookup; $(OBM_WEAK_PROG) | \
		    $(CC) $(LDFLAGS) $$f -x c - -o obm_ldprobe.out \
		    >/dev/null 2>&1 && echo $$f; }; rm -f obm_ldprobe.out
TEST_CONF =	tests/obmtest.conf
# The test builds read no options file: the unit tests expect the
# defaults, and the machine's /etc/obsdmalloc.conf (the owner's has
# CFGSU) made four of them fail.  A path that cannot exist (/dev/null is
# not a directory).  -U first, so a -D in CPPFLAGS cannot win.
TEST_NOCONF =	-UOBM_MALLOC_CONF \
		-DOBM_MALLOC_CONF='"/dev/null/obsdmalloc.conf"'

# The library under test: the installed one, without the options file.
tests/libobm_test.so: $(SRCS) obm_random.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(OBM_SHARED) \
	    $(TEST_NOCONF) -c obsdmalloc.c -o tests/obsdmalloc_test.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(HARDEN_LDFLAGS) $(OBM_PAGE_LDFLAGS) \
	    -shared -o $@ tests/obsdmalloc_test.o obm_random.o $(LIBS)

# Variants of the library: another options file, the wrong page size, and
# every uninitialised local filled with a garbage pattern.
tests/libobm_conf.so: $(SRCS) obm_random.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(OBM_SHARED) \
	    -DOBM_MALLOC_CONF='"$(TEST_CONF)"' -DOBM_TEST_SETID \
	    -c obsdmalloc.c -o tests/obsdmalloc_conf.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ tests/obsdmalloc_conf.o \
	    obm_random.o $(LIBS)

tests/libobm_wrongpage.so: $(SRCS) obm_random.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(OBM_SHARED) \
	    -UOBM_PAGE_SHIFT -DOBM_PAGE_SHIFT=$(OBM_WRONG_SHIFT) \
	    -c obsdmalloc.c -o tests/obsdmalloc_wrongpage.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(OBM_WRONG_LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_wrongpage.o obm_random.o $(LIBS)

# As on a kernel that can neither refuse to replace a mapping nor wipe
# memory in fork children (older kernels): the fallback paths.
HINTONLY =	-DOBM_NO_NOREPLACE -DOBM_RANDOM_FALLBACK
tests/libobm_hintonly.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(HINTONLY) $(TEST_NOCONF) \
	    $(OBM_SHARED) -c obsdmalloc.c -o tests/obsdmalloc_hintonly.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(HINTONLY) $(TEST_NOCONF) \
	    -c obm_random.c -o tests/obm_random_hintonly.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_hintonly.o tests/obm_random_hintonly.o $(LIBS)

# The library as if built on a system it has never heard of: the OS
# macros are hidden from its own code (OBM_TEST_UNKNOWN_OS), so only
# feature tests and the build's probes may decide anything.
# Option M's search stops at 2^45 here (OBM_VA_MAX_SHIFT), so on x86_64
# (47-bit) and ppc64 with 4K pages (46-bit: mappings just under 2^46) the
# kernel maps above it, as 48-bit aarch64 kernels do above 2^47.
UNKNOWNOS =	-DOBM_TEST_UNKNOWN_OS -DOBM_VA_MAX_SHIFT=45
tests/libobm_unknownos.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(UNKNOWNOS) $(TEST_NOCONF) \
	    $(OBM_SHARED) -c obsdmalloc.c -o tests/obsdmalloc_unknownos.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(UNKNOWNOS) $(TEST_NOCONF) \
	    -c obm_random.c -o tests/obm_random_unknownos.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_unknownos.o tests/obm_random_unknownos.o $(LIBS)

# ... and on a system with no trustworthy set-ID test (neither issetugid
# nor getauxval(AT_SECURE)): OBSDMALLOC_OPTIONS must be ignored.
NOSETUGID =	-DOBM_TEST_UNKNOWN_OS -DOBM_HAVE_ISSETUGID=0 \
		-DOBM_HAVE_GETAUXVAL=0
tests/libobm_nosetugid.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(NOSETUGID) $(TEST_NOCONF) \
	    $(OBM_SHARED) -c obsdmalloc.c -o tests/obsdmalloc_nosetugid.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(NOSETUGID) $(TEST_NOCONF) \
	    -c obm_random.c -o tests/obm_random_nosetugid.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_nosetugid.o tests/obm_random_nosetugid.o $(LIBS)

tests/libobm_pattern.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    $(OBM_SHARED) -ftrivial-auto-var-init=pattern -c obsdmalloc.c \
	    -o tests/obsdmalloc_pattern.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -ftrivial-auto-var-init=pattern -c obm_random.c \
	    -o tests/obm_random_pattern.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ tests/obsdmalloc_pattern.o \
	    tests/obm_random_pattern.o $(LIBS)

tests/obmtest: tests/obmtest.c tests/obm_ext.h tests/no_core.h \
	    tests/raw_fork.h obsdmalloc.h obm_config.h \
	    tests/fork_handler_control
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) $(TEST_WEAK_LDFLAGS) -o $@ \
	    tests/obmtest.c $(TEST_LIBS)

# The suite as a program that is not PIE (FreeBSD's default), where weak
# references to the library's own functions resolve to 0 at link time:
# tests/obm_ext.h must still find them in the preloaded library.
tests/obmtest_nopie: tests/obmtest.c tests/obm_ext.h tests/no_core.h \
	    tests/raw_fork.h obsdmalloc.h obm_config.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -fno-pie $(LDFLAGS) -no-pie \
	    $(TEST_WEAK_LDFLAGS) -o $@ tests/obmtest.c $(TEST_LIBS)

# the same suite with the library linked in: static replacement
# The test hooks (obm_test_*) exist only in this archive, never in the
# installed library.
tests/libobm_hooks.a: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -DOBM_TEST_HOOKS \
	    $(TEST_NOCONF) -c obsdmalloc.c -o tests/obsdmalloc_hooks.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) -DOBM_TEST_HOOKS \
	    -c obm_random.c -o tests/obm_random_hooks.o
	rm -f $@
	$(AR) rcs $@ tests/obsdmalloc_hooks.o tests/obm_random_hooks.o

tests/obmtest_static: tests/obmtest.c obsdmalloc.h tests/obm_ext.h \
	    tests/no_core.h tests/raw_fork.h \
	    tests/fork_handler_control \
	    tests/libobm_hooks.a obm_config.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -DOBM_EXT_LINKED $(LDFLAGS) -o $@ \
	    tests/obmtest.c tests/libobm_hooks.a $(TEST_LIBS)

# ... and in a fully static program (-static), where the toolchain can,
# and where its static programs run: on GNU/Hurd (glibc 2.43, clang 23,
# GNU ld) every static program clang links is killed (SIGKILL) at once,
# whatever the malloc, while gcc's run; a trivial one is tried first.
# Where a static program crashes calling pthread_atfork() from an early
# constructor (DragonFly 6.4, whatever the malloc), the test registers its
# fork handlers itself (tests/static_atfork_probe.c, run without cores).
tests/obmtest_fullstatic: tests/obmtest.c obsdmalloc.h tests/obm_ext.h \
	    tests/no_core.h tests/raw_fork.h \
	    tests/libobm_hooks.a tests/static_atfork_probe.c
	@echo 'int main(void) { return 0; }' | $(CC) $(CFLAGS) $(LDFLAGS) \
	    -static -x c -o obm_probe_static.out - $(TEST_LIBS) \
	    >/dev/null 2>&1 || exit 1; \
	if ! (ulimit -c 0; ./obm_probe_static.out) >/dev/null 2>&1; then \
	    rm -f obm_probe_static.out; \
	    echo "a static program from $(CC) does not run here"; exit 1; \
	fi; rm -f obm_probe_static.out
	@early=; if $(CC) $(CFLAGS) $(LDFLAGS) -static -o obm_probe_static.out \
	    tests/static_atfork_probe.c $(TEST_LIBS) >/dev/null 2>&1 && \
	    ! (ulimit -c 0; ./obm_probe_static.out) >/dev/null 2>&1; then \
	    early=-DOBM_TEST_NO_EARLY_ATFORK; \
	    echo "static pthread_atfork() crashes in an early constructor:" \
	        "$@ registers its fork handlers in the test"; \
	fi; rm -f obm_probe_static.out; \
	echo $(CC) $(CFLAGS) $(TEST_CFLAGS) -DOBM_EXT_LINKED $$early \
	    $(LDFLAGS) -static -o $@ tests/obmtest.c tests/libobm_hooks.a \
	    $(TEST_LIBS); \
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -DOBM_EXT_LINKED $$early $(LDFLAGS) \
	    -static -o $@ tests/obmtest.c tests/libobm_hooks.a $(TEST_LIBS)

# -rdynamic: export malloc_options although no linked library refers to it
tests/opts_global: tests/opts_global.c tests/no_core.h obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -rdynamic -o $@ \
	    tests/opts_global.c

tests/conf_test: tests/conf_test.c tests/no_core.h obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) \
	    -DOBM_MALLOC_CONF='"$(TEST_CONF)"' -o $@ tests/conf_test.c

# the control for check_pagesize.sh
tests/early_abort.so: tests/early_abort.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -fPIC -shared $(LDFLAGS) -o $@ \
	    tests/early_abort.c

tests/pagesize_test: tests/pagesize_test.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/pagesize_test.c

# C++ exceptions that run destructors need _Unwind_Resume.  Some compiler
# drivers leave its library to an indirect dependency, which lld does not
# search (NetBSD's clang++ with lld): add -lgcc_s or -lunwind, whichever
# this toolchain needs.  The program must also run: a compiler installed
# apart from the system (FreeBSD's ports gcc) links its own libstdc++,
# which then finds the system's older libgcc_s at run time ("version
# GCC_4.5.0 ... not found" on FreeBSD arm64), so failing that, add a run
# path to the directory of the compiler's libstdc++.  (\043 is '#': a
# literal one would start a comment.)
CXX_EH_LIBS !=	d=$$($(CXX) -print-file-name=libstdc++.so 2>/dev/null); \
		case "$$d" in /*) d="-Wl,-rpath,$${d%/*}" ;; *) d= ;; esac; \
		for r in '' "$$d"; do for l in '' -lgcc_s -lunwind; do \
		    printf '\043include <string>\nstatic void f(const char *s) \
		    { std::string a(s); if (*s == 0) throw 1; }\nint main(int c, \
		    char **v) { try { f(v[0]); } catch (int) { return 1; } \
		    return c - 1; }\n' | $(CXX) $(LDFLAGS) -x c++ - $$l $$r \
		    -o obm_ldprobe.out >/dev/null 2>&1 && \
		    ./obm_ldprobe.out >/dev/null 2>&1 && \
		    { echo "$$l $$r"; break 2; }; \
		done; done; rm -f obm_ldprobe.out

# posix_spawn() with many libraries loaded (tests/check_spawn_libs.sh)
# -ldl only where dlopen() needs it: on FreeBSD 15.1, LD_BIND_NOW=1 does not
# bind libc's own calls in a program linked with -ldl (measured; the test
# relies on LD_BIND_NOW).
SPAWN_DL !=	echo 'void *dlopen(const char *, int); int main(void) { return dlopen(0, 1) == 0; }' | \
		$(CC) -x c - -o obm_ldprobe.out >/dev/null 2>&1 || echo "$(TEST_DL)"; \
		rm -f obm_ldprobe.out
SPAWN_LIBS =	-lpthread $(SPAWN_DL) $(HARDEN_LINK)

tests/spawn_test: tests/spawn_test.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/spawn_test.c \
	    $(SPAWN_LIBS)

tests/spawn_control: tests/spawn_test.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -DSPAWN_CONTROL $(LDFLAGS) -o $@ \
	    tests/spawn_test.c $(SPAWN_LIBS)

tests/spawnlib.so: tests/spawn_test.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -DSPAWN_LIB -fPIC -shared $(LDFLAGS) \
	    -o $@ tests/spawn_test.c $(HARDEN_LINK)

# linked with the library: its calls must not reach the program's functions
tests/own_names: tests/own_names.c tests/no_core.h tests/libobm_hooks.a
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/own_names.c \
	    tests/libobm_hooks.a $(TEST_LIBS)

tests/cxx_test: tests/cxx_test.cc tests/obm_ext.h tests/no_core.h
	$(CXX) $(CXXFLAGS) -std=c++17 -fno-builtin -Wall $(LDFLAGS) -o $@ \
	    tests/cxx_test.cc $(TEST_LIBS) $(CXX_EH_LIBS)

tests/fuzz_ops: tests/fuzz_ops.c tests/obm_ext.h obsdmalloc.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ tests/fuzz_ops.c \
	    $(TEST_LIBS)

# The fuzzer linked with the library built as the sanitizer builds are
# (-DOBM_PREFIX), without a sanitizer: the one test build with the
# prefix, so "make test" fails where it no longer compiles.  Before it,
# the Darwin zone code's own obm_free() and obm_realloc() clashed with
# the prefixed free() and realloc(), and only "make fuzz" could show it.
# Compiled, then linked without the compiler's flags, as the library is:
# clang on illumos adds gcc's libssp, with no run path, to a link given
# -fstack-protector-strong (illumos' libc has __stack_chk_fail itself),
# and the program could not start ("libssp.so.0: open failed").
tests/fuzz_ops_prefix: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	for s in tests/fuzz_ops.c $(PREFIX_SRCS); do \
	    $(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -DOBM_PREFIX -c $$s -o tests/prefix_$$(basename $$s .c).o || \
	    exit 1; \
	done
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/prefix_fuzz_ops.o \
	    tests/prefix_obsdmalloc.o tests/prefix_obm_random.o $(LIBS)

# The same with mapping calls that fail now and then (tests/nomem.h, which
# only the library's files get).
NOMEM_INC =	-include tests/nomem.h
tests/fuzz_ops_nomem: tests/fuzz_ops.c tests/obm_prefix.h tests/nomem.h $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -DOBM_PREFIX -DOBM_NOMEM -c tests/fuzz_ops.c -o tests/nomem_fuzz_ops.o
	for s in $(PREFIX_SRCS); do \
	    $(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -DOBM_PREFIX $(NOMEM_INC) -c $$s \
	    -o tests/nomem_$$(basename $$s .c).o || exit 1; \
	done
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/nomem_fuzz_ops.o \
	    tests/nomem_obsdmalloc.o tests/nomem_obm_random.o $(LIBS)

# The allocator's random numbers, as this build gets them (obm_random.o is
# empty when they come from libc).  The _fallback copy is the embedded
# generator with the fork detection used where the kernel cannot wipe
# state in fork children; the _sys copy is the C library's arc4random.
tests/random_test: tests/random_test.c tests/raw_fork.h tests/no_core.h \
	    obm_random.o
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(OBM_RANDOM_DEF) $(LDFLAGS) -o $@ \
	    tests/random_test.c obm_random.o $(TEST_LIBS)

tests/random_test_fallback: tests/random_test.c tests/raw_fork.h $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(EMBRANDOM) \
	    -DOBM_RANDOM_FALLBACK -c obm_random.c \
	    -o tests/obm_random_fallback.o
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(EMBRANDOM) $(LDFLAGS) -o $@ \
	    tests/random_test.c tests/obm_random_fallback.o $(TEST_LIBS)

tests/random_test_sys: tests/random_test.c tests/raw_fork.h $(SRCS)
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(SYSRANDOM) $(LDFLAGS) -o $@ \
	    tests/random_test.c $(TEST_LIBS)

# Does fork() in a signal handler that interrupted fork() come back, with the
# system's malloc?  No: NetBSD.  The test fork_handler_forks asks it.
tests/fork_handler_control: tests/fork_handler_control.c tests/raw_fork.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ \
	    tests/fork_handler_control.c $(TEST_LIBS)

# Does libc's own arc4random() work in a fork child of a threaded
# program?  No: GNU/Hurd's glibc 2.44, FreeBSD's libc.  Then the libc
# variant of make test skips the tests that fork while other threads run,
# with a note (see the program).
tests/arc4_fork_control: tests/arc4_fork_control.c
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(LDFLAGS) -o $@ \
	    tests/arc4_fork_control.c $(TEST_LIBS)

# which generator obm_port.h picks for this build
tests/random_mode: tests/random_mode.c obm_port.h
	$(CC) $(CFLAGS) $(TEST_CFLAGS) $(OBM_RANDOM_DEF) $(LDFLAGS) -o $@ \
	    tests/random_mode.c

# the library with the C library's arc4random, where libc has one
tests/libobm_sysrandom.so: $(SRCS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(SYSRANDOM) $(TEST_NOCONF) \
	    $(OBM_SHARED) -c obsdmalloc.c -o tests/obsdmalloc_sysrandom.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(SYSRANDOM) $(TEST_NOCONF) \
	    -c obm_random.c -o tests/obm_random_sysrandom.o
	$(CC) $(CFLAGS) $(LDFLAGS) -shared -o $@ \
	    tests/obsdmalloc_sysrandom.o tests/obm_random_sysrandom.o $(LIBS)

# Linked as libobsdmalloc.so is, plus an object that exports a symbol of
# its own, as a toolchain's start-up objects can: check_exports must not
# see it.
tests/libobm_leak.so: $(SO_OBJS) obm_exports.map obm_exports.sym
	echo 'int obm_export_leak = 1;' | $(CC) $(CFLAGS) -fPIC -x c -c - \
	    -o tests/export_leak.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(HARDEN_LDFLAGS) $(OBM_PAGE_LDFLAGS) \
	    $(OBM_EXPORT_LDFLAGS) -shared -o $@ $(SO_OBJS) tests/export_leak.o \
	    $(LIBS)

# tests/suid_check: run by make test as a set-group-ID program
# (tests/check_suid.sh).  tests/suid is the same, for a run as a set-user-ID
# one, by hand, which needs root: see tests/suid.c.
tests/suid tests/suid_check: tests/suid.c $(SRCS) obm_random.o
	$(CC) $(CFLAGS) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -c obsdmalloc.c -o $@.o
	$(CC) $(CFLAGS) $(TEST_CFLAGS) -o $@ tests/suid.c $@.o obm_random.o \
	    $(TEST_LIBS)

TESTS =		tests/obmtest tests/obmtest_static tests/opts_global \
		tests/conf_test tests/pagesize_test tests/cxx_test \
		tests/fuzz_ops tests/random_test tests/random_test_fallback \
		tests/random_mode tests/obmtest_nopie tests/suid_check \
		tests/spawn_test tests/spawn_control tests/fuzz_ops_prefix \
		tests/fuzz_ops_nomem tests/own_names
# Options users set (an administrator's /etc/obsdmalloc.conf): the suite
# once with every security option on (S = CFGJ, no cache; U), tests that
# check a default skipped; and a short fuzz under each set.  make fuzz
# runs longer ones, under the sanitizers.
TEST_OPTS_ALL =	SU
TEST_FUZZ_OPTS = C F G J U R S CFGSU
TEST_NOMEM_OPTS = none G CFGSU
TEST_SOS =	tests/libobm_test.so tests/libobm_conf.so \
		tests/libobm_wrongpage.so \
		tests/libobm_hintonly.so \
		tests/libobm_unknownos.so tests/libobm_nosetugid.so \
		tests/spawnlib.so tests/libobm_leak.so tests/early_abort.so
# built only where the compiler has -ftrivial-auto-var-init (gcc 12,
# clang 8): see the test target
TEST_SOS_OPT =	tests/libobm_pattern.so

test: all $(TESTS) $(TEST_SOS)
	@rc=0; lib=$$(pwd)/tests/libobm_test.so; \
	shipped=$$(pwd)/libobsdmalloc.so; \
	run() { \
	    n=$$1; shift; \
	    if "$$@" > tests/log-$$n.txt 2>&1; then r=0; else r=$$?; fi; \
	    if [ "$$n" = preload ]; then cat tests/log-$$n.txt; else \
	    grep -v ' ok$$' tests/log-$$n.txt | \
	        grep -v 'skipped (assumes' || true; fi; \
	    [ $$r = 0 ] || { rc=1; echo "*** $$n: exit status $$r;" \
	        "full output in tests/log-$$n.txt"; }; \
	}; \
	run preload env LD_PRELOAD=$$lib ./tests/obmtest; \
	echo "--- the library as installed: are its own segments sealed?"; \
	run installed env LD_PRELOAD=$$shipped ./tests/obmtest \
	    -t library_sealed; \
	echo "--- the functions only the library has, in a non-PIE program"; \
	run nopie env LD_PRELOAD=$$lib ./tests/obmtest_nopie -t conceal \
	    freezero free_sized recallocarray legacy_aligned \
	    aligned_canary_sizes; \
	echo "--- linked in (static replacement)"; \
	run static env OBM_TEST_STATIC=1 ./tests/obmtest_static; \
	if sh tests/noaslr.sh true; then \
	    echo "--- option M again, without address randomisation"; \
	    run noaslr env OBM_TEST_STATIC=1 sh tests/noaslr.sh \
	        ./tests/obmtest_static -t static_randmap_range mmap_scattered; \
	else \
	    echo "--- address randomisation cannot be turned off here: run" \
	        "without it skipped"; \
	fi; \
	if $(MAKE) tests/obmtest_fullstatic >tests/log-static-build.txt 2>&1; \
	then \
	    echo "--- fully static program (-static)"; \
	    run fullstatic env OBM_TEST_STATIC=1 ./tests/obmtest_fullstatic; \
	elif why=$$(sh tests/why_no_static.sh "$(CC) $(CFLAGS) $(LDFLAGS)" \
	    "$(TEST_LIBS)"); then \
	    echo "--- $$why: fully static run skipped"; \
	else \
	    rc=1; cat tests/log-static-build.txt; \
	    echo "*** tests/obmtest_fullstatic could not be built"; \
	fi; \
	if $(MAKE) tests/libobm_pattern.so >/dev/null 2>&1; then \
	    echo "--- again, uninitialised locals filled with a pattern"; \
	    run pattern env LD_PRELOAD=$$(pwd)/tests/libobm_pattern.so \
	        ./tests/obmtest; \
	else \
	    echo "--- no -ftrivial-auto-var-init in $(CC): pattern run skipped"; \
	fi; \
	echo "--- again, as if mmap could not refuse to replace a mapping"; \
	run hintonly env OBM_TEST_HINT_ONLY=1 \
	    LD_PRELOAD=$$(pwd)/tests/libobm_hintonly.so ./tests/obmtest; \
	echo "--- again, built as for an unknown POSIX system"; \
	run unknownos env LD_PRELOAD=$$(pwd)/tests/libobm_unknownos.so \
	    ./tests/obmtest; \
	if $(MAKE) tests/libobm_sysrandom.so tests/random_test_sys \
	    tests/arc4_fork_control >/dev/null 2>&1; then \
	    sys=$$(pwd)/tests/libobm_sysrandom.so; \
	    echo "--- again, with the C library's arc4random"; \
	    hangs=; ./tests/arc4_fork_control || hangs=1; \
	    run sysrandom env OBM_TEST_LIBC_FORK_HANGS=$$hangs \
	        LD_PRELOAD=$$sys ./tests/obmtest; \
	    NM="$(NM)" sh tests/check_random_source.sh $$sys system \
	        check_random_system || rc=1; \
	    OBM_TEST_LABEL="libc: " ./tests/random_test_sys || rc=1; \
	else \
	    echo "--- no arc4random in the C library: libc variant skipped"; \
	fi; \
	echo "--- again, with every security option on ($(TEST_OPTS_ALL))"; \
	run options env OBM_TEST_OPTIONS=$(TEST_OPTS_ALL) LD_PRELOAD=$$lib \
	    ./tests/obmtest; \
	echo "---"; \
	NM="$(NM)" sh tests/check_random_source.sh libobsdmalloc.so \
	    $$(./tests/random_mode) || rc=1; \
	./tests/random_test || rc=1; \
	OBM_TEST_LABEL="fallback: " ./tests/random_test_fallback || rc=1; \
	LD_PRELOAD=$$lib ./tests/opts_global || rc=1; \
	LD_PRELOAD=$$(pwd)/tests/libobm_conf.so ./tests/conf_test || rc=1; \
	sh tests/check_pagesize.sh $$(pwd)/tests/libobm_wrongpage.so \
	    ./tests/pagesize_test $$(pwd)/tests/early_abort.so || rc=1; \
	NM="$(NM)" sh tests/check_exports.sh libobsdmalloc.so || rc=1; \
	NM="$(NM)" sh tests/check_exports.sh tests/libobm_leak.so \
	    check_exports_leak || rc=1; \
	NM="$(NM)" sh tests/check_ext_refs.sh tests/obmtest \
	    tests/obmtest_nopie tests/fuzz_ops tests/cxx_test || rc=1; \
	sh tests/check_suid.sh ./tests/suid_check || rc=1; \
	sh tests/check_env_failclosed.sh $$shipped \
	    $$(pwd)/tests/libobm_nosetugid.so || rc=1; \
	NM="$(NM)" sh tests/check_build.sh libobsdmalloc.so libobsdmalloc.a \
	    $(HARDEN_ON) || rc=1; \
	sh tests/check_branch.sh libobsdmalloc.so \
	    "$(CC) $(CFLAGS) $(LDFLAGS)" $(HARDEN_ON) || rc=1; \
	LD_PRELOAD=$$lib ./tests/cxx_test || rc=1; \
	./tests/own_names || rc=1; \
	if LD_PRELOAD=$$lib ./tests/fuzz_ops -j 4 -t 3 \
	    -o tests/fuzz-crash-preload.bin >/dev/null 2>&1; \
	then printf '%-24s ok\n' fuzz_ops_preload; \
	else printf '%-24s FAIL\n' fuzz_ops_preload; rc=1; fi; \
	for o in $(TEST_FUZZ_OPTS); do \
	    if OBSDMALLOC_OPTIONS=$$o LD_PRELOAD=$$lib ./tests/fuzz_ops -j 2 \
	        -t 2 -o tests/fuzz-crash-preload-$$o.bin >/dev/null 2>&1; \
	    then printf '%-24s ok\n' fuzz_ops_$$o; \
	    else printf '%-24s FAIL\n' fuzz_ops_$$o; rc=1; fi; \
	done; \
	if ./tests/fuzz_ops_prefix -j 2 -t 2 \
	    -o tests/fuzz-crash-prefix.bin >/dev/null 2>&1; \
	then printf '%-24s ok\n' fuzz_ops_prefix; \
	else printf '%-24s FAIL\n' fuzz_ops_prefix; rc=1; fi; \
	for o in $(TEST_NOMEM_OPTS); do \
	    [ $$o = none ] && v= || v=$$o; \
	    if OBSDMALLOC_OPTIONS=$$v ./tests/fuzz_ops_nomem -j 2 -t 2 \
	        -o tests/fuzz-crash-nomem-$$o.bin \
	        >tests/log-nomem-$$o.txt 2>&1; \
	    then printf '%-24s ok\n' fuzz_ops_nomem_$$o; \
	    else printf '%-24s FAIL\n' fuzz_ops_nomem_$$o; rc=1; fi; \
	done; \
	sh tests/replay.sh tests/fuzz_ops $$lib || rc=1; \
	sh tests/preload_programs.sh libobsdmalloc.so || rc=1; \
	sh tests/check_install.sh "$(MAKE)" libobsdmalloc.so.$(SOVERSION) || rc=1; \
	sh tests/check_spawn_libs.sh $$lib ./tests/spawn_test \
	    ./tests/spawn_control tests/spawnlib.so || rc=1; \
	sh tests/check_no_static.sh tests/static-tmp || rc=1; \
	sh tests/check_san_run.sh tests/san-tmp || rc=1; \
	sh tests/check_fuzz_long.sh tests/long-tmp || rc=1; \
	echo; \
	if [ $$rc = 0 ]; then \
	    echo "make test: passed.  (Runs and tests marked skipped do not" \
	        "apply to this system.)"; \
	else \
	    echo "make test: FAILED: see the lines with FAIL or *** above, and" \
	        "TESTING.md."; \
	fi; \
	exit $$rc

# Mutation checks: break one protection at a time (tests/mutate.py lists
# them) and require a test to fail.  MUTANTS="name ..." picks some.
PYTHON ?=	python3
MUTANTS ?=

mutate: all tests/obmtest tests/conf_test tests/opts_global \
	    tests/pagesize_test tests/fuzz_ops tests/early_abort.so
	CC="$(CC)" NM="$(NM)" OBM_PAGE_SHIFT="$(OBM_PAGE_SHIFT)" \
	    OBM_WRONG_LDFLAGS="$(OBM_WRONG_LDFLAGS)" \
	    TEST_DL="$(TEST_DL)" MUTANTS="$(MUTANTS)" \
	    $(PYTHON) tests/mutate.py

# the tests of mutate.py's own verdicts (up to 20 minutes)
mutate-test: all tests/obmtest tests/conf_test tests/opts_global \
	    tests/pagesize_test tests/fuzz_ops tests/early_abort.so
	CC="$(CC)" NM="$(NM)" OBM_PAGE_SHIFT="$(OBM_PAGE_SHIFT)" \
	    OBM_WRONG_LDFLAGS="$(OBM_WRONG_LDFLAGS)" \
	    TEST_DL="$(TEST_DL)" $(PYTHON) tests/mutate_test.py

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
# Like every test build they read no options file (TEST_NOCONF; without
# it tests/fuzz_ops.c does not compile): the options of the machine's
# /etc/obsdmalloc.conf were added to every set in FUZZ_OPTS, unseen.

# Every build with a sanitizer turns _FORTIFY_SOURCE off, after
# OBM_CFLAGS, which turns it on: with it, clang's AddressSanitizer does
# not check a small memset() or memcpy() of a fixed size.
# tests/check_san_run.sh looks at the order.
SAN =		-fsanitize=address,undefined \
		-fno-sanitize-recover=all \
		-fno-omit-frame-pointer
FUZZ_SECS =	30
FUZZ_M_SECS =	20
FUZZ_OPTS =	none C F G J JJ S R U CFGJ "<<<<<<" ">>>>" "++++" "--"
PREFIX_SRCS =	obsdmalloc.c obm_random.c

tests/fuzz_ops_san: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	$(CC) -O1 -g $(SAN) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOBM_PREFIX \
	    -o $@ tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS) || \
	    sh tests/san_run.sh build "$(CC)" "$(SAN)"

# mapping calls fail now and then (tests/nomem.h): make fuzz-nomem
tests/fuzz_ops_nomem_san: tests/fuzz_ops.c tests/obm_prefix.h tests/nomem.h \
	    $(SRCS)
	for s in $(PREFIX_SRCS); do \
	    $(CC) -O1 -g $(SAN) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOBM_PREFIX $(NOMEM_INC) -c $$s \
	    -o tests/nomem_san_$$(basename $$s .c).o || exit 1; \
	done
	$(CC) -O1 -g $(SAN) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOBM_PREFIX -DOBM_NOMEM \
	    -o $@ tests/fuzz_ops.c \
	    tests/nomem_san_obsdmalloc.o tests/nomem_san_obm_random.o \
	    $(LIBS) || sh tests/san_run.sh build "$(CC)" "$(SAN)"

fuzz-nomem:
	$(MAKE) fuzz FUZZ_PROG=tests/fuzz_ops_nomem_san FUZZ_NAME=fuzz-nomem

# which fuzzer "make fuzz" runs, what it calls itself, and options to add
# to every set
FUZZ_PROG =	tests/fuzz_ops_san
FUZZ_NAME =	fuzz
FUZZ_ADD =

fuzz: $(FUZZ_PROG)
	@bad=0; killed=0; for o in $(FUZZ_OPTS); do \
	    [ "$$o" = none ] && v= || v=$$o; \
	    v="$${v}$(FUZZ_ADD)"; \
	    for j in 1 4; do \
	        OBSDMALLOC_OPTIONS="$$v" sh tests/san_run.sh run "$(CC)" \
	            "$(SAN)" ./$(FUZZ_PROG) -j $$j -t $(FUZZ_SECS) \
	            -o "tests/$(FUZZ_NAME)-crash-$$o-j$$j.bin"; r=$$?; \
	        case $$r in 0) continue;; \
	        2) echo "make $(FUZZ_NAME): FAILED: the sanitizer does not work here"; \
	            exit 1;; \
	        3) killed=$$((killed + 1));; *) bad=$$((bad + 1));; esac; \
	        echo "    (options '$$v', $$j thread(s))"; \
	    done; \
	done; \
	if [ $$bad != 0 ]; then \
	    echo "make $(FUZZ_NAME): FAILED: $$bad run(s) failed, $$killed killed"; \
	elif [ $$killed != 0 ]; then \
	    echo "make $(FUZZ_NAME): no errors found, but $$killed run(s) were killed" \
	        "before the end (see TESTING.md)"; \
	else echo "make $(FUZZ_NAME): passed"; fi; \
	[ $$bad = 0 ] && [ $$killed = 0 ]

# MemorySanitizer (clang only) finds the use of uninitialised variables,
# which ASan does not look for.  Memory from mmap() counts as initialised,
# so what a program reads from a new block is not reported.
# -O0: with -O1 clang decides what an uninitialised variable holds before
# MemorySanitizer looks, and OTTO FIX (#6), taken out, went unnoticed.
# Option M gets five inputs only: the shadow memory grows by about 100 MB
# for each (Linux x86_64), so all other runs are under m.
# abort_on_error: only then does the fuzzer save the input.
# To see where a reported value came from, repeat the input with a build
# that has -fsanitize-memory-track-origins too.  It is not the default: on
# NetBSD 11.1 the fuzzer hangs with it, and so does tests/san_control.c.
MSAN =		-fsanitize=memory -fno-omit-frame-pointer
tests/fuzz_ops_msan: tests/fuzz_ops.c tests/obm_prefix.h tests/msan.h $(SRCS)
	$(CC) -O0 -g $(MSAN) $(CPPFLAGS) $(OBM_CFLAGS) $(TEST_NOCONF) \
	    -U_FORTIFY_SOURCE -DOBM_PREFIX -include tests/msan.h \
	    -o $@ tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS) || \
	    sh tests/san_run.sh build "$(CC)" "$(MSAN)"

msan: tests/fuzz_ops_msan
	MSAN_OPTIONS="abort_on_error=1:$$MSAN_OPTIONS" OBSDMALLOC_OPTIONS=M \
	    sh tests/san_run.sh run "$(CC)" "$(MSAN)" \
	    ./tests/fuzz_ops_msan -j 1 -n 5 -o tests/msan-crash-M.bin
	MSAN_OPTIONS="abort_on_error=1:$$MSAN_OPTIONS" \
	    $(MAKE) fuzz FUZZ_PROG=tests/fuzz_ops_msan FUZZ_NAME=msan \
	    FUZZ_ADD=m SAN="$(MSAN)"

tests/fuzz_ops_tsan: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	$(CC) -O1 -g -fsanitize=thread $(CPPFLAGS) $(OBM_CFLAGS) \
	    $(TEST_NOCONF) -U_FORTIFY_SOURCE -DOBM_PREFIX \
	    -o $@ tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS) || \
	    sh tests/san_run.sh build "$(CC)" -fsanitize=thread

# Option M (random placement) only for FUZZ_M_SECS: TSan maps shadow
# memory for every region the program maps and never unmaps it, and
# scattered regions' shadow never merges, so under M the process gains
# about 1,100 mappings a second until vm.max_map_count (65530 on Linux)
# stops TSan's own mmap (ENOMEM, about 50 s in; without TSan the fuzzer
# stays near 2,300).  The rest of the run is under m; any options in
# OBSDMALLOC_OPTIONS apply to both parts.
tsan: tests/fuzz_ops_tsan
	sh tests/san_run.sh run "$(CC)" -fsanitize=thread \
	    ./tests/fuzz_ops_tsan -j 4 -t $(FUZZ_M_SECS)
	OBSDMALLOC_OPTIONS="$${OBSDMALLOC_OPTIONS}m" \
	    sh tests/san_run.sh run "$(CC)" -fsanitize=thread \
	    ./tests/fuzz_ops_tsan -j 4 -t $(FUZZ_SECS)
	@echo "make tsan: passed"

LIBFUZZER =	-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all
tests/fuzz_ops_libfuzzer: tests/fuzz_ops.c tests/obm_prefix.h $(SRCS)
	$(CC) -O1 -g $(LIBFUZZER) $(CPPFLAGS) \
	    $(OBM_CFLAGS) $(TEST_NOCONF) -U_FORTIFY_SOURCE -DOBM_PREFIX \
	    -DOBM_LIBFUZZER -o $@ tests/fuzz_ops.c $(PREFIX_SRCS) $(LIBS) || \
	    sh tests/san_run.sh build "$(CC)" "$(LIBFUZZER)"

# The same split as make tsan, for ASan's shadow: under M, RSS grew by
# about 25 MB per 1,000 inputs and passed libFuzzer's 2 GB limit after
# about 80,000 (75 s); under m, 377 MB after 200,000.  The library
# alone, replaying the corpus without sanitizers, levels off at 48 MB.
fuzz-libfuzzer: tests/fuzz_ops_libfuzzer
	mkdir -p tests/corpus
	sh tests/san_run.sh run "$(CC)" "$(LIBFUZZER)" \
	    ./tests/fuzz_ops_libfuzzer -max_total_time=$(FUZZ_M_SECS) tests/corpus
	OBSDMALLOC_OPTIONS="$${OBSDMALLOC_OPTIONS}m" \
	    sh tests/san_run.sh run "$(CC)" "$(LIBFUZZER)" \
	    ./tests/fuzz_ops_libfuzzer -max_total_time=$(FUZZ_SECS) tests/corpus
	@echo "make fuzz-libfuzzer: passed"

# --- benchmark -----------------------------------------------------------
#
# Not part of make test: it measures (checking only the blocks' contents).
# tests/bench.sh runs tests/bench with the system's malloc and with
# tests/libobm_test.so preloaded (the installed library without the
# options file: the defaults), alternately, and prints the medians and
# the ratios.  BENCH_OPTS="default S" adds option sets; BENCH_REPS,
# BENCH_THREADS, BENCH_WORK and BENCH_SCALE are described in the script.
tests/bench: tests/bench.c
	$(CC) $(CFLAGS) -std=gnu11 -Wall -D_GNU_SOURCE -D_DEFAULT_SOURCE \
	    -D__EXTENSIONS__ $(LDFLAGS) -o $@ tests/bench.c $(TEST_LIBS)

bench: tests/bench tests/libobm_test.so
	BENCH_REPS="$(BENCH_REPS)" BENCH_THREADS="$(BENCH_THREADS)" \
	    BENCH_WORK="$(BENCH_WORK)" BENCH_OPTS="$(BENCH_OPTS)" \
	    BENCH_SCALE="$(BENCH_SCALE)" sh tests/bench.sh tests/libobm_test.so

# --- install -------------------------------------------------------------

# POSIX tools only: install(1) takes different options on different
# systems (Solaris).  The library is renamed into place, never written over
# the old one: programs that use it have that file mapped and would crash,
# cp too where every program is preloaded (tests/check_install.sh).
install: all
	mkdir -p $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib
	cp obsdmalloc.h $(DESTDIR)$(PREFIX)/include/
	chmod 644 $(DESTDIR)$(PREFIX)/include/obsdmalloc.h
	cp libobsdmalloc.a $(DESTDIR)$(PREFIX)/lib/
	chmod 644 $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.a
	cp libobsdmalloc.so.$(SOVERSION) \
	    $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.so.$(SOVERSION).new
	chmod 755 $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.so.$(SOVERSION).new
	mv -f $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.so.$(SOVERSION).new \
	    $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.so.$(SOVERSION)
	ln -sf libobsdmalloc.so.$(SOVERSION) \
	    $(DESTDIR)$(PREFIX)/lib/libobsdmalloc.so

clean:
	rm -f obm_config.h obm_config.h.tmp obm_probe.out obm_ldprobe.out \
	    obm_ldprobe.o obm_probe_static.out obm_exports.map obm_ldprobe.map \
	    obm_exports.sym obm_ldprobe.sym
	rm -f $(OBJS) $(SO_OBJS) libobsdmalloc.a libobsdmalloc.so \
	    libobsdmalloc.so.$(SOVERSION) tests/*.o $(TESTS) $(TEST_SOS) $(TEST_SOS_OPT) \
	    tests/suid tests/suid_setgid tests/fuzz_ops_san \
	    tests/fuzz_ops_nomem_san \
	    tests/fuzz_ops_msan tests/fuzz_ops_tsan \
	    tests/fuzz_ops_libfuzzer $(TEST_CONF) tests/preload-tmp/* \
	    tests/random_test_sys tests/libobm_sysrandom.so tests/obmtest_fullstatic \
	    tests/arc4_fork_control tests/fork_handler_control \
	    tests/bench tests/entry_marks \
	    tests/libobm_hooks.a tests/log-*.txt tests/obmtest_static.noaslr \
	    tests/sh.noaslr
	rm -rf *.dSYM tests/*.dSYM
	if [ -d tests/preload-tmp ]; then rmdir tests/preload-tmp; fi
	rm -f tests/install-tmp/in-use tests/install-tmp/log \
	    tests/install-tmp/p/lib/libobsdmalloc.* \
	    tests/install-tmp/p/include/obsdmalloc.h
	for d in tests/install-tmp/p/include tests/install-tmp/p/lib \
	    tests/install-tmp/p tests/install-tmp; do \
	    if [ -d $$d ]; then rmdir $$d; fi; done
	rm -f tests/mutants/*
	if [ -d tests/mutants ]; then rmdir tests/mutants; fi

.PHONY: all test mutate mutate-test gnu-test llvm-test fuzz fuzz-nomem msan tsan \
	fuzz-libfuzzer bench install clean
