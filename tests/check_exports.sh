#!/bin/sh
# The shared library must export exactly the allocator API: the standard
# functions it replaces, OpenBSD's extensions, and malloc_options.
# Anything else (the internal arc4random, helpers) must stay hidden.
#
# check_exports.sh [library [name [empty library]]]
# What the empty library exports is the toolchain's own and left out:
# mutate.py links without the export list, which hides that in the real one.

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=${1:-libobsdmalloc.so}
name=${2:-check_exports}
NM=${NM:-nm}

expected="aligned_alloc calloc calloc_conceal free free_aligned_sized
free_sized freezero malloc malloc_conceal malloc_options
malloc_usable_size memalign posix_memalign pvalloc realloc reallocarray
recallocarray valloc"

# Defined, global symbols in the dynamic symbol table (text or data), in
# nm's POSIX format ("name type value size"), which every nm prints the
# same way (GNU, LLVM, BSD, Solaris).  Leave out what linkers define
# (the __bss_*__ and __end__ markers: GNU ld on NetBSD aarch64, ARM).
# [[:upper:]], not [A-Z]: in some locales (Solaris') that range also
# matches lowercase letters, the weak undefined "w" and "v".
defined() {
	awk 'NF >= 2 && $2 ~ /^[[:upper:]]$/ && $2 != "U" { print $1 }'
}
exports() {
	n=$($NM -P -g -D "$1" 2>/dev/null | defined | sed 's/@.*//')
	# Mach-O (Darwin) has no dynamic symbol table for -D to read: its
	# external symbols are the exports.  C names have a leading
	# underscore there; one without it is marked, so that it never
	# passes for an expected name.
	[ -n "$n" ] || n=$($NM -P -g "$1" 2>/dev/null | defined |
	    sed -e 's/^[^_]/(no underscore)&/' -e 's/^_//')
	printf '%s\n' "$n"
}
names=$(exports "$lib")
[ -z "$3" ] || names=$(printf '%s\n' "$names" | grep -vxF -e "$(exports "$3")")
actual=$(printf '%s\n' "$names" |
    grep -v -e '^_init$' -e '^_fini$' -e '^_edata$' -e '^_end$' \
        -e '^__bss_start$' -e '^_etext$' -e '^_DYNAMIC$' \
        -e '^_GLOBAL_OFFSET_TABLE_$' -e '^_PROCEDURE_LINKAGE_TABLE_$' \
        -e '^__bss_start__$' -e '^__bss_end__$' -e '^_bss_end__$' \
        -e '^__end__$' |
    sort -u | tr '\n' ' ')
want=$(echo $expected | tr ' ' '\n' | sort | tr '\n' ' ')

if [ "$actual" = "$want" ]; then
	printf '%-24s ok\n' "$name"
	exit 0
fi
printf '%-24s FAIL\n' "$name"
echo "    expected: $want"
echo "    actual:   $actual"
exit 1
