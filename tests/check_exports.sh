#!/bin/sh
# The shared library must export exactly the allocator API: the standard
# functions it replaces, OpenBSD's extensions, and malloc_options.
# Anything else (the internal arc4random, helpers) must stay hidden.

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=${1:-libobsdmalloc.so}
NM=${NM:-nm}

expected="aligned_alloc calloc calloc_conceal free free_aligned_sized
free_sized freezero malloc malloc_conceal malloc_options
malloc_usable_size memalign posix_memalign pvalloc realloc reallocarray
recallocarray valloc"

# defined, global symbols in the dynamic symbol table (text or data)
actual=$($NM -D --defined-only "$lib" 2>/dev/null |
    awk 'NF >= 3 && $2 ~ /^[A-Z]$/ && $2 != "U" { print $3 }' |
    sed 's/@.*//' |
    grep -v -e '^_init$' -e '^_fini$' -e '^_edata$' -e '^_end$' \
        -e '^__bss_start$' |
    sort -u | tr '\n' ' ')
want=$(echo $expected | tr ' ' '\n' | sort | tr '\n' ' ')

if [ "$actual" = "$want" ]; then
	printf '%-24s ok\n' check_exports
	exit 0
fi
printf '%-24s FAIL\n' check_exports
echo "    expected: $want"
echo "    actual:   $actual"
exit 1
