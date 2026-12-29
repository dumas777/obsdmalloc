#!/bin/sh
# Is the installed library built with the CPU's branch protection, where the
# compiler has it (tests/entry_marks.c says what that is)?  The flags are
# this script's own list: were they dropped from the Makefile's
# HARDEN_WANT, this must fail, not skip.
#   check_branch.sh <lib.so> <compile command> <expect hardening: 1 or 0>

# POSIX utilities first (see check_build.sh), but the compiler from the
# caller's own PATH.
userpath=$PATH
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
case $1 in /*) so=$1;; *) so=$(pwd)/$1;; esac
cc=$2
hard=${3:-1}
name=check_branch_protection
compile() { (PATH=$userpath; $cc "$@"); }

if [ "$hard" != 1 ]; then
	printf '%-24s skipped (this build was asked for no hardening: %s)\n' \
	    $name "HARDEN_CFLAGS"
	exit 0
fi
# The compiler itself must work, or "no branch protection" means nothing.
if ! echo 'int main(void) { return 0; }' | compile -x c - \
    -o tests/entry_marks >/dev/null 2>&1; then
	printf '%-24s FAIL (cannot compile anything with: %s)\n' $name "$cc"
	exit 1
fi
flag=
for f in -fcf-protection=full -mbranch-protection=standard; do
	echo 'int main(void) { return 0; }' | compile -Werror $f -x c - \
	    -o tests/entry_marks >/dev/null 2>&1 && { flag=$f; break; }
done
if [ -z "$flag" ]; then
	printf '%-24s skipped (%s)\n' $name \
	    "this compiler has no branch protection for this processor"
	exit 0
fi
dl=
echo 'int main(void) { return 0; }' | compile -x c - -ldl -o tests/entry_marks \
    >/dev/null 2>&1 && dl=-ldl
if ! compile $flag -o tests/entry_marks tests/entry_marks.c $dl; then
	printf '%-24s FAIL (tests/entry_marks.c does not build)\n' $name
	exit 1
fi
out=$(LD_PRELOAD=$so ./tests/entry_marks 2>&1)
r=$?
case $r in
0)	printf '%-24s ok\n' $name;;
3)	printf '%-24s ok (%s)\n' $name "only within the library: this \
system's own start-up files are not marked for it, so nothing linked here is";;
77)	printf '%-24s skipped (%s)\n' $name \
	    "this test does not know this processor's landing pads";;
78)	printf '%-24s skipped (%s)\n' $name \
	    "this compiler accepts $flag, but makes no landing pads";;
*)	printf '%-24s FAIL\n' $name
	echo "    $1, compiler flag $flag:"
	echo "$out" | sed 20q
	exit 1;;
esac
exit 0
