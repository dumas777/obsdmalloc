#!/bin/sh
# tests/fuzz_long.sh runs for hours with nobody watching, so what it says at
# the end must be right: a failure stops everything and is kept, a run that
# the system killed is no failure, a run that hangs is one, and nothing goes
# on running after an interrupt.  The fuzzers are stand-ins: seconds, not
# hours, and no sanitizer needed.
#   check_fuzz_long.sh <directory for temporary files>
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
tmp=$1
[ -d "$tmp" ] || mkdir "$tmp" || exit 1
tmp=$(cd "$tmp" && pwd)

# stand-in <case> <name> <what it does>
standin() {
	{
		echo '#!/bin/sh'
		echo "echo \"\$OBSDMALLOC_OPTIONS \$*\" >> '$tmp/$1/ran-$2'"
		echo 'echo "fuzz_ops: seed 0x123, 1 thread(s)"'
		echo "$3"
	} > "$tmp/$1/bin/$2"
	chmod 755 "$tmp/$1/bin/$2"
}
crash='while [ $# -gt 1 ]; do [ "$1" = -o ] && echo input > "$2"; shift; done
echo "obsdmalloc: chunk canary corrupted"; kill -ABRT $$'
for k in pass find killed nomem hang stop; do
	mkdir -p "$tmp/$k/bin" || exit 1
	rm -f "$tmp/$k"/ran-* "$tmp/$k/say" "$tmp/$k/status"
	for f in asan-gcc trap-clang tsan-clang libfuzzer-clang nomem-gcc \
	    real-gcc; do standin $k $f 'sleep 1'; done
	# without this option, a finding would not save its input
	standin $k msan-clang 'case $MSAN_OPTIONS in *abort_on_error=1*) sleep 1 ;;
		*) echo "MSAN_OPTIONS: $MSAN_OPTIONS"; exit 1 ;; esac'
done
# a limit that the build found necessary
standin pass nomem-gcc "ulimit -v >> '$tmp/pass/ran-limit'; sleep 1"
echo 1000000 > "$tmp/pass/bin/nomem-gcc.limit"
standin find nomem-gcc "$crash"
standin find asan-gcc 'exec sleep 300'		# must be stopped
standin killed asan-gcc 'kill -9 $$'
standin nomem asan-gcc \
    'echo "ERROR: AddressSanitizer failed to allocate 0x1000 bytes"; exit 1'
standin hang tsan-clang 'exec sleep 300'
for f in asan-gcc trap-clang real-gcc; do standin stop $f 'exec sleep 300'; done

# go <case> <time>: the script with that case's programs, in the background
go() {
	(
		FUZZ_LONG_BIN=$tmp/$1/bin JOBS=2 SECS=1 GRACE=${GRACE:-250} \
		    OBSDMALLOC_OPTIONS=CGM sh tests/fuzz_long.sh $2 \
		    "$tmp/$1/out" > "$tmp/$1/say" 2>&1 &
		echo $! > "$tmp/$1/pid"
		wait $!
		echo $? > "$tmp/$1/status"
	) &
}
for k in pass find killed nomem hang stop; do	# left by an earlier check
	[ -d "$tmp/$k/out" ] && rm -f "$tmp/$k/out"/* 2>/dev/null
done
go pass 20s
go find 200s
go killed 5s
go nomem 5s
GRACE=3 go hang 200s
go stop 200s
n=0
while [ $n -lt 60 ] && [ ! -s "$tmp/stop/ran-asan-gcc" ]; do
	sleep 1; n=$((n + 1))
done
kill -TERM "$(cat "$tmp/stop/pid")"
ended() { # case ...: wait for all of them
	n=0
	for k; do
		while [ $n -lt 100 ] && [ ! -f "$tmp/$k/status" ]; do
			sleep 1; n=$((n + 1))
		done
		[ -f "$tmp/$k/status" ] || kill "$(cat "$tmp/$k/pid")"
	done
}
ended pass find killed nomem hang stop
all_ran() {
	for f in asan-gcc msan-clang trap-clang tsan-clang libfuzzer-clang \
	    nomem-gcc real-gcc; do
		[ -s "$tmp/pass/ran-$f" ] || { echo "$f"; return 1; }
	done
}
if ! all_ran >/dev/null; then		# a slow machine: give it more time
	rm -f "$tmp/pass/out"/* "$tmp/pass/status" 2>/dev/null
	go pass 90s
	ended pass
fi

bad=0
# want <case> <status> <text>
want() {
	if [ "$(cat "$tmp/$1/status" 2>/dev/null)" != "$2" ] ||
	    ! grep -q "$3" "$tmp/$1/say"; then
		bad=1
		echo "    $1: status $(cat "$tmp/$1/status" 2>&1) (want $2," \
		    "\"$3\"); it said:"
		sed 's/^/        /' "$tmp/$1/say"
	fi
}
no() { bad=1; echo "    $*"; }
want pass 0 '^fuzz_long: passed'
want find 1 '^fuzz_long: FAILED'
want killed 3 'killed'
want nomem 3 'killed'
want hang 1 'HUNG'
want stop 130 'stopped'
for k in killed nomem stop; do
	grep -q FAILED "$tmp/$k/say" && no "$k: called a failure"
done
# every kind of program had its turn, sanitizers never with random placement
f=$(all_ran) || no "$f never ran"
for f in asan-gcc msan-clang tsan-clang libfuzzer-clang; do
	grep -v '^[^ ]*m -' "$tmp/pass/ran-$f" && no "$f ran without option m"
done
grep -q '^[^ ]*m -' "$tmp/pass/ran-trap-clang" && no "trap-clang ran with m"
grep -q '^CGM ' "$tmp/pass/ran-trap-clang" || no "the user's options never ran"
[ "$(sort -u "$tmp/pass/ran-limit")" = 1000000 ] ||
    no "nomem-gcc ran with the limit $(sort -u "$tmp/pass/ran-limit")"
# what is needed to repeat a failure
cat "$tmp"/find/out/crash-*.bin 2>/dev/null | grep -q input ||
    no "find: the input is lost"
cat "$tmp"/find/out/*.txt 2>/dev/null | grep -q 'canary corrupted' ||
    no "find: the message is lost"
grep -q 'crash-.*bin' "$tmp/find/say" || no "find: the input is not named"
# the one that hangs is left for a debugger, and named; nothing else is
h=$(sed -n 's/.*HUNG.*process \([0-9][0-9]*\)$/\1/p' "$tmp/hang/say" | head -1)
if [ -n "$h" ] && kill -0 "$h" 2>/dev/null; then kill -9 "$h"
else no "hang: the process is gone (${h:-not named})"; fi
for k in find stop; do
	for f in "$tmp/$k/out"/*.pid; do
		[ -f "$f" ] && kill -0 "$(cat "$f")" 2>/dev/null || continue
		no "$k: still running: $f"; kill -9 "$(cat "$f")"
	done
done

for k in pass find killed nomem hang stop; do
	rm -f "$tmp/$k"/bin/*-* "$tmp/$k"/ran-* "$tmp/$k/say" \
	    "$tmp/$k/status" "$tmp/$k/pid" "$tmp/$k/out"/* 2>/dev/null
	rmdir "$tmp/$k/bin" "$tmp/$k/out/corpus" "$tmp/$k/out" "$tmp/$k" \
	    2>/dev/null
done
rmdir "$tmp" 2>/dev/null
[ $bad -eq 0 ] && r=ok || r=FAIL
printf '%-24s %s\n' check_fuzz_long $r
exit $bad
