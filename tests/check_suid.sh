#!/bin/sh
# OBSDMALLOC_OPTIONS in a set-ID program (tests/suid.c): a real one, which
# this makes without root, as a copy that is set-group-ID to another of the
# user's groups.  Then the wrong ways to run it by hand: it must say that the
# run is invalid (exit 2), never "ok".
#   check_suid.sh <tests/suid built normally, not set-ID>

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

# Only this user and members of the group, who gain nothing, can run the copy.
# root may give a file to any group, and need not be in a second one.
own=$(id -g)
groups=$(id -G)
[ "$(id -u)" -eq 0 ] && groups="$groups 1"
name=suid_setgid
found=
rm -f tests/suid_setgid
if ! cp "$prog" tests/suid_setgid; then
	printf '%-24s FAIL (no copy to test)\n' $name
	exit 1
fi
for g in $groups; do
	[ "$g" = "$own" ] && continue
	chgrp "$g" tests/suid_setgid 2>/dev/null || continue
	chmod 2710 tests/suid_setgid 2>/dev/null || continue
	found=$g
	break
done
if [ -z "$found" ]; then
	printf '%-24s skipped (%s)\n' $name \
	    "this user has no second group to give a file to"
else
	out=$(OBSDMALLOC_OPTIONS=X ./tests/suid_setgid 2>&1)
	st=$?
	if [ "$st" -eq 0 ] && echo "$out" | grep -q '^suid ok'; then
		printf '%-24s ok\n' $name
	elif [ "$st" -eq 77 ]; then
		printf '%-24s skipped (%s)\n' $name \
		    "$(echo "$out" | sed -n 's/^suid skipped: //p')"
	elif [ "$st" -eq 2 ] && echo "$out" | grep -q 'INVALID: not set-ID'; then
		printf '%-24s skipped (%s)\n' $name \
		    "this file system ignores set-group-ID"
	else
		printf '%-24s FAIL\n' $name
		echo "    exit status $st, output: $out"
		rc=1
	fi
fi
rm -f tests/suid_setgid
exit $rc
