#!/bin/sh
# A library built for a different page size than the running kernel's must
# refuse to run (abort with a clear message) rather than corrupt memory.
#   check_pagesize.sh <library built for the wrong page size> <program> \
#       [control library]
# The control (tests/early_abort.so) aborts at the same moment; with it,
# the library's exit status must equal the control's.  Without it, it
# must be 128 + SIGABRT.  They differ on GNU/Hurd: there the first
# allocation comes before glibc can deliver signals, and abort() ends with
# _exit(127).

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=$1
prog=$2
ctl=$3
ulimit -c 0

# 134 = 128 + SIGABRT; ksh (Solaris' sh) reports 262 = 256 + SIGABRT
want="134 262"
if [ -n "$ctl" ]; then
	cout=$(LD_PRELOAD="$ctl" "$prog" 2>&1)
	want=$?
	if [ "$want" -eq 0 ] || ! echo "$cout" | grep -q 'early_abort'; then
		printf '%-24s FAIL\n' check_pagesize
		echo "    control did not stop the program: status $want," \
		    "output: $cout"
		exit 1
	fi
fi
out=$(LD_PRELOAD="$lib" "$prog" 2>&1)
rc=$?
ok=
for w in $want; do
	[ "$rc" -eq "$w" ] && ok=1
done
if [ -n "$ok" ] && echo "$out" | grep -q 'OBM_PAGE_SHIFT' &&
    ! echo "$out" | grep -q 'library started'; then
	printf '%-24s ok\n' check_pagesize
	exit 0
fi
printf '%-24s FAIL\n' check_pagesize
echo "    exit status $rc (want $want), output: $out"
exit 1
