#!/bin/sh
# Security over portability: on a system with neither issetugid(2) nor
# getauxval(AT_SECURE), the library cannot tell whether a program is (or
# was) set-user-ID, so it must ignore OBSDMALLOC_OPTIONS -- and say so --
# rather than guess from the current IDs (a program that has dropped its
# privileges looks harmless).
#   check_env_failclosed.sh <normal lib.so> <lib.so built without either>

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=$1
nosrc=$2
rc=0

# control: the normal library honours the variable
out=$(OBSDMALLOC_OPTIONS=Z LD_PRELOAD=$lib ./tests/obmtest unknown_option 2>&1)
if echo "$out" | grep -q "unknown option 'Z'"; then
	printf '%-24s ok\n' env_options_honoured
else
	printf '%-24s FAIL\n' env_options_honoured
	echo "    $out"
	rc=1
fi

# without a set-ID test: ignored, with a note why
out=$(OBSDMALLOC_OPTIONS=Z LD_PRELOAD=$nosrc ./tests/obmtest unknown_option 2>&1)
if echo "$out" | grep -q "unknown option 'Z'"; then
	printf '%-24s FAIL\n' env_options_failclosed
	echo "    OBSDMALLOC_OPTIONS was used without a set-ID test"
	rc=1
elif echo "$out" | grep -q 'OBSDMALLOC_OPTIONS ignored'; then
	printf '%-24s ok\n' env_options_failclosed
else
	printf '%-24s FAIL\n' env_options_failclosed
	echo "    ignored silently: $out"
	rc=1
fi
exit $rc
