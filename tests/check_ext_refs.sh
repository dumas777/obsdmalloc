#!/bin/sh
# Test programs that run with the library preloaded must not refer, at
# link time, to any function that some C library lacks: they find those
# with dlsym (tests/obm_ext.h).  A strong reference does not link where
# libc lacks the function (NetBSD has neither malloc_usable_size, which
# its <malloc.h> declares but only jemalloc's __je_malloc_usable_size
# exists, nor memalign; Darwin has no reallocarray).  A weak one links, but fails elsewhere: FreeBSD's
# linker resolves it to 0 in a program that is not PIE, and Solaris'
# loader cannot fit the preloaded address into the 32-bit relocation
# non-PIC code uses for it ("R_AMD64_32 ... does not fit").
#   check_ext_refs.sh <program> ...

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
NM=${NM:-nm}
ext="malloc_usable_size memalign pvalloc free_sized free_aligned_sized
freezero recallocarray reallocarray malloc_conceal calloc_conceal"
rc=0
bad=

for prog in "$@"; do
	# Undefined symbols, strong ("U") or weak ("w", "v"; Solaris' nm
	# shows both as "U"), maybe with a symbol version
	# (name@GLIBC_2.2.5).  nm's POSIX format ("name type value size"):
	# the default formats differ, and a line no pattern matched would
	# pass every program (Solaris' table did).
	strong=$($NM -P -g "$prog" 2>/dev/null |
	    awk '$2 == "U" || $2 == "w" || $2 == "v" {
		sub(/@.*/, "", $1); print $1 }')
	if [ -z "$strong" ]; then
		bad="$bad ${prog##*/}:(no undefined symbols read: is $NM an nm?)"
	fi
	# Mach-O (Darwin) names C symbols with a leading underscore
	# (_malloc_conceal): compared with the bare name only, every
	# program passed there (until 2026-12-23).  ELF never adds one.
	for f in $ext; do
		for s in $strong; do
			[ "$s" = "$f" ] || [ "$s" = "_$f" ] &&
			    bad="$bad ${prog##*/}:$f"
		done
	done
done

if [ -z "$bad" ]; then
	printf '%-24s ok\n' check_ext_refs
else
	printf '%-24s FAIL\n' check_ext_refs
	echo "    references (they fail where libc lacks the function):$bad"
	rc=1
fi
exit $rc
