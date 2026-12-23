#!/bin/sh
# tests/suid.c is a manual test: it means something only when run
# set-user-ID with OBSDMALLOC_OPTIONS=X.  Run any other way, it must say
# the run is invalid (exit 2), never "ok".  This runs it the wrong ways.
#   check_suid.sh <tests/suid built normally, not set-user-ID>

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
prog=$1
ulimit -c 0
rc=0

check() {	# name, then the environment to run with ("-u NAME": without it)
	name=$1
	shift
	# POSIX env has no -u, nor has illumos': unset it in the subshell
	if [ "$1" = -u ]; then
		out=$(unset "$2"; shift 2; env "$@" "$prog" 2>&1)
	else
		out=$(env "$@" "$prog" 2>&1)
	fi
	st=$?
	if [ "$st" -eq 2 ] && echo "$out" | grep -q 'INVALID'; then
		printf '%-24s ok\n' "$name"
	else
		printf '%-24s FAIL\n' "$name"
		echo "    exit status $st, output: $out"
		rc=1
	fi
}

# not set-user-ID: X is honoured, so it would abort (or, without the
# check, a reader might take an abort for the test's verdict)
check suid_not_setuid OBSDMALLOC_OPTIONS=X
# X missing: the allocation fails either way, proving nothing
check suid_without_x -u OBSDMALLOC_OPTIONS
check suid_other_opts OBSDMALLOC_OPTIONS=J
exit $rc
