#!/bin/sh
# Run ordinary programs with the library preloaded: shells, coreutils,
# compilers, interpreters, whatever of them this system has.  Each must
# exit 0 with no diagnostic from the allocator.
#   preload_programs.sh <path to libobsdmalloc.so>
# Scratch files go to tests/preload-tmp (overwritten on each run, removed
# by "make clean").

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
rc=0
tmp=$(pwd)/tests/preload-tmp
mkdir -p "$tmp" || exit 1
ulimit -c 0

have() { command -v "$1" >/dev/null 2>&1; }

run() {
	name=$1
	shift
	if LD_PRELOAD="$lib" "$@" >"$tmp/out" 2>"$tmp/err" </dev/null &&
	    ! grep -q ' in [[:lower:]_]*(): ' "$tmp/err"; then
		printf '%-24s ok\n' "$name"
	else
		printf '%-24s FAIL\n' "$name"
		dd bs=600 count=1 <"$tmp/err" 2>/dev/null | sed 's/^/    /'
		rc=1
	fi
}

# Is the library really in use?  An unknown option letter is reported.
if OBSDMALLOC_OPTIONS=Z LD_PRELOAD="$lib" sh -c 'echo x' 2>&1 |
    grep -q "unknown option 'Z'"; then
	printf '%-24s ok\n' preload_active
else
	printf '%-24s FAIL\n' preload_active
	rc=1
fi

awk 'BEGIN { for (i = 1; i <= 200000; i++) print (i * 7919) % 100003 }' \
    >"$tmp/nums"
run sh			sh -c 'i=0; while [ $i -lt 200 ]; do i=$((i+1)); done; echo $i'
run ls			ls -laR /usr/include
run sort		sort -n "$tmp/nums"
run awk			awk '{ a[$1] = $0 } END { print length(a) }' "$tmp/nums"
# POSIX options only (Solaris' grep has no -r, its tar no -z or -C)
run grep		sh -c "find /usr/include -name '*.h' -exec cat {} + | grep -c include"
have tar &&	run tar	sh -c "cd /usr/include && tar -cf '$tmp/inc.tar' stdio.h stdlib.h && tar -tf '$tmp/inc.tar'"
have find &&	run find	find /usr/include -name '*.h'
have perl &&	run perl	perl -e 'my %h; $h{$_} = "x" x ($_ % 100) for 1..200000; print scalar(keys %h), "\n"'
have python3 &&	run python3	python3 -c '
import threading, json
def work(n):
    d = {i: str(i) * (i % 50) for i in range(n)}
    json.loads(json.dumps(d))
t = [threading.Thread(target=work, args=(30000,)) for _ in range(8)]
[x.start() for x in t]; [x.join() for x in t]'
# No repository needed (the source tree may be a copy without .git, and
# this script creates no directories): hash and diff plain files.
have git &&	run git		sh -c "sort -n '$tmp/nums' >'$tmp/nums.sorted' && git hash-object '$tmp/nums' && git diff --no-index --stat '$tmp/nums' '$tmp/nums.sorted'; [ \$? -eq 1 ]"
have cc &&	run cc		sh -c "printf '#include <stdio.h>\nint main(void){puts(\"hi\");return 0;}\n' > '$tmp/h.c' && cc -O2 -o '$tmp/h' '$tmp/h.c' && '$tmp/h'"
exit $rc
