#!/bin/sh
# Checks on the library as installed:
#  - no test hooks (obm_test_*): they read and change internals;
#  - built with stack protection, unless the build turned it off
#    (HARDEN_CFLAGS empty): it must call __stack_chk_fail.
#   check_build.sh <lib.so> <lib.a> <expect hardening: 1 or 0>

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
so=$1
a=$2
hard=${3:-1}
NM=${NM:-nm}
rc=0

if $NM "$a" 2>/dev/null | grep -q 'obm_test_' ||
    $NM "$so" 2>/dev/null | grep -q 'obm_test_'; then
	printf '%-24s FAIL\n' check_no_test_hooks
	$NM "$a" "$so" 2>/dev/null | grep 'obm_test_' | sed 's/^/    /' | head -5
	rc=1
else
	printf '%-24s ok\n' check_no_test_hooks
fi

if [ "$hard" = 1 ]; then
	want=__stack_chk_fail
	undef=$($NM -P -g -D "$so" 2>/dev/null |
	    awk '$2 == "U" { sub(/@.*/, "", $1); print $1 }')
	if [ -z "$undef" ]; then
		# Mach-O (Darwin) has no dynamic symbol table for -D to
		# read, and names C symbols with a leading underscore.
		want=_$want
		undef=$($NM -P -g "$so" 2>/dev/null |
		    awk '$2 == "U" { print $1 }')
	fi
	if printf '%s\n' "$undef" | grep -q "^$want\$"; then
		printf '%-24s ok\n' check_stack_protector
	else
		printf '%-24s FAIL\n' check_stack_protector
		echo "    $so does not call __stack_chk_fail"
		rc=1
	fi
fi
exit $rc
