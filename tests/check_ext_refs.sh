#!/bin/sh
# Test programs that run with the library preloaded must not need, at link
# time, any function that some C library lacks: they reach those only
# through tests/obm_ext.h (weak reference, else dlsym).  A strong undefined
# reference links on Linux but not on NetBSD, whose libc has neither
# malloc_usable_size (<malloc.h> declares it, but libc exports only
# jemalloc's __je_malloc_usable_size) nor memalign.
#   check_ext_refs.sh <program> ...
NM=${NM:-nm}
ext="malloc_usable_size memalign pvalloc free_sized free_aligned_sized
freezero recallocarray malloc_conceal calloc_conceal"
rc=0
bad=

for prog in "$@"; do
	# undefined symbols: "U name" (strong) or "w name" (weak), maybe
	# with a symbol version (name@GLIBC_2.2.5)
	strong=$($NM "$prog" 2>/dev/null |
	    awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }')
	for f in $ext; do
		for s in $strong; do
			[ "$s" = "$f" ] && bad="$bad ${prog##*/}:$f"
		done
	done
done

if [ -z "$bad" ]; then
	printf '%-24s ok\n' check_ext_refs
else
	printf '%-24s FAIL\n' check_ext_refs
	echo "    strong references (fail to link where libc lacks them):$bad"
	rc=1
fi
exit $rc
