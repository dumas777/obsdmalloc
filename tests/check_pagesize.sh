#!/bin/sh
# A library built for a different page size than the running kernel's must
# refuse to run (abort with a clear message) rather than corrupt memory.
#   check_pagesize.sh <library built for the wrong page size> <program>

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=$1
prog=$2
ulimit -c 0

out=$(LD_PRELOAD="$lib" "$prog" 2>&1)
rc=$?
# 134 = 128 + SIGABRT; ksh (Solaris' sh) reports 262 = 256 + SIGABRT
if { [ "$rc" -eq 134 ] || [ "$rc" -eq 262 ]; } &&
    echo "$out" | grep -q 'OBM_PAGE_SHIFT'; then
	printf '%-24s ok\n' check_pagesize
	exit 0
fi
printf '%-24s FAIL\n' check_pagesize
echo "    exit status $rc, output: $out"
exit 1
