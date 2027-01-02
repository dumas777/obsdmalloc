#!/bin/sh
# A long fuzz run, for a night on a real machine: every kind of fuzzer that
# works here, one after the other with changing options, until the time is up.
# It stops at the first failure and keeps what is needed to repeat it.
#   sh tests/fuzz_long.sh [time] [directory for the results]
# time: 8h (the default), 30m, 90s.  Needs no root.  From the environment:
#   OBSDMALLOC_OPTIONS  your own options, tested too (else those in
#                       /etc/obsdmalloc.conf)
#   COMPILERS           default: gcc and clang, those that are there
#   JOBS                runs at the same time (default: by processors, memory)
#   SECS                seconds for each run (120)
# Exit status: 0 nothing found, 1 a failure, 2 nothing could run, 3 nothing
# found but the system killed runs, 130 stopped.
#
# What runs (tests/fuzz_ops.c each time):
#   asan, msan, tsan, libfuzzer   under the sanitizers.  Always with option m:
#               their own memory grows without end under M (Makefile)
#   trap        UBSan that stops at an error; needs no runtime, so M is tested
#   nomem       the same, and mmap(), mprotect() and munmap() fail at times
#   real        the library preloaded, no sanitizer.  One more of these runs
#               from the start to the end: its memory must not keep growing
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
HOURS=${1:-8h}
OUT=${2:-fuzz-long-$(date +%Y%m%d-%H%M)}
SECS=${SECS:-120}
GRACE=${GRACE:-600}		# a run that takes this much longer hangs
CONF=/etc/obsdmalloc.conf
say() { echo "fuzz_long: $*"; }

case $HOURS in
*[!0-9hms]* | [hms]* | *[hms]?*) n= ;;
*h) n=$((${HOURS%h} * 3600)) ;;
*m) n=$((${HOURS%m} * 60)) ;;
*s) n=${HOURS%s} ;;
*) n= ;;
esac
[ -n "$n" ] || { say "not a time: $HOURS (8h, 30m or 90s)"; exit 2; }
[ -f tests/fuzz_ops.c ] || { say "run it from obsdmalloc's directory"; exit 2; }

# The user's own options, before anything hides them.
own=${OBSDMALLOC_OPTIONS-}
[ -n "$own" ] || [ ! -r $CONF ] || own=$(sed -n 1p $CONF)
own=$(printf %s "$own" | tr -cd 'A-Za-z<>+-')
unset OBSDMALLOC_OPTIONS LD_PRELOAD LD_PRELOAD_64 MAKEFLAGS

# An obsdmalloc installed for every program would be in the fuzzers too, and
# gcc's ASan does not start then (TESTING.md, "Before you start").
if [ -s /etc/ld.so.preload ] && [ -z "$FUZZ_LONG_HIDDEN" ] &&
    unshare -r -m true 2>/dev/null; then
	FUZZ_LONG_HIDDEN=1 OBSDMALLOC_OPTIONS=$own
	export FUZZ_LONG_HIDDEN OBSDMALLOC_OPTIONS
	# until it is hidden, it complains that in here nobody owns its
	# options file
	exec 3>&2
	exec unshare -r -m sh -c '
		mount --bind /dev/null /etc/ld.so.preload
		exec sh "$@" 2>&3 3>&-' sh "$0" "$HOURS" "$OUT" 2>/dev/null
fi

ulimit -S -c 0
mkdir -p "$OUT/corpus" && OUT=$(cd "$OUT" && pwd) || exit 2
for f in "$OUT"/*; do
	[ "$f" = "$OUT/corpus" ] || { say "not empty: $OUT"; exit 2; }
done
now() { date +%s; }

# ------------------------------------------------------------- the programs

BIN=${FUZZ_LONG_BIN:-$OUT/bin}
UB="-fsanitize=undefined"
UB="$UB -fsanitize-undefined-trap-on-error -fno-omit-frame-pointer"
AS="-fsanitize=address,undefined -fno-sanitize-recover=all"
MK=make
command -v gmake >/dev/null 2>&1 && MK=gmake

# Does this sanitizer work here?  Some start only without address
# randomisation for the program: then $post turns it off.
works() { # compiler flags
	for post in : "elfctl -e +noaslr" "paxctl +a"; do
		command -v ${post%% *} >/dev/null 2>&1 || continue
		$1 -O1 -g $2 tests/san_control.c -lpthread -o san.out &&
		    $post san.out && ./san.out && return 0
	done
	return 1
}

# Does "ulimit -v" keep a program from mapping more here?
limit_works() {
	$cc -o vm_limit.out tests/vm_limit.c && ! ./vm_limit.out &&
	    (ulimit -v 1000000 && ./vm_limit.out)
}

# build <name> <what make builds> [make's arguments]: into $BIN
build() {
	name=$1 file=$2
	shift 2
	rm -f "$file"
	if ! { $MK "$file" CC="$cc" "$@" && $post "$file"; }; then
		echo "$name: does not build (build-$c.txt)" >> "$OUT/left-out"
		return 1
	fi
	# the dynamic linker may refuse it: a library is missing (illumos)
	case $name in
	real-*) ;;
	*)	arg="-n 1"
		[ $file = tests/fuzz_ops_libfuzzer ] && arg=-runs=1
		ASAN_OPTIONS=detect_leaks=0 "$file" $arg
		case $? in 126 | 127 | 137 | 265)
			echo "$name: does not start (build-$c.txt)" \
			    >> "$OUT/left-out"
			return 1 ;;
		esac ;;
	esac
	mv "$file" "$BIN/$name"
}

build_all() {
	mkdir -p "$BIN" "$OUT/src-$c/tests"
	cp Makefile *.[ch] "$OUT/src-$c" &&
	    cp tests/*.[ch] tests/*.sh "$OUT/src-$c/tests" &&
	    cd "$OUT/src-$c" || return
	if works $cc "$AS"; then build asan-$c tests/fuzz_ops_san
	else echo "asan-$c: AddressSanitizer does not work here" \
	    >> "$OUT/left-out"; fi
	if works $cc -fsanitize=thread; then build tsan-$c tests/fuzz_ops_tsan
	else echo "tsan-$c: ThreadSanitizer does not work here" \
	    >> "$OUT/left-out"; fi
	case $c in *clang*)
		if works $cc -fsanitize=memory; then
			build msan-$c tests/fuzz_ops_msan
		else echo "msan-$c: MemorySanitizer does not work here" \
		    >> "$OUT/left-out"; fi
		if ASAN_OPTIONS=detect_leaks=0 works $cc "$AS"; then
			build libfuzzer-$c tests/fuzz_ops_libfuzzer
		else echo "libfuzzer-$c: AddressSanitizer does not work here" \
		    >> "$OUT/left-out"; fi ;;
	esac
	post=:
	build trap-$c tests/fuzz_ops_san SAN="$UB"
	# where madvise() gives no memory back, this one would fill the machine
	# without a limit: capped() in mutate.py
	if $MK tests/obmtest_static CC="$cc" && OBM_TEST_STATIC=1 \
	    ./tests/obmtest_static -t static_munmap_fails_memory |
	    grep 'memory  *ok'; then
		build nomem-$c tests/fuzz_ops_nomem_san SAN="$UB"
	elif limit_works; then
		build nomem-$c tests/fuzz_ops_nomem_san SAN="$UB" &&
		    echo 1000000 > "$BIN/nomem-$c.limit"
	else echo "nomem-$c: madvise() gives no memory back here, or does" \
	    "not show it, and ulimit -v does not work" \
	    >> "$OUT/left-out"; fi
	if [ "$(uname)" = Darwin ]; then
		echo "real-$c: not on Darwin" >> "$OUT/left-out"
	else
		build real-$c.so tests/libobm_test.so &&
		    build real-$c tests/fuzz_ops
	fi
}

if [ -z "$FUZZ_LONG_BIN" ]; then
	say "building in $OUT"
	for cc in ${COMPILERS:-gcc clang}; do
		command -v $cc >/dev/null 2>&1 || continue
		c=${cc##*/}
		(build_all) > "$OUT/build-$c.txt" 2>&1
	done
fi
progs=
for f in "$BIN"/*; do
	case $f in *.so | *.limit | *'*') ;; *) progs="$progs ${f##*/}" ;; esac
done
[ -n "$progs" ] || { say "nothing could be built, see $OUT"; exit 2; }

# ----------------------------------------------------------------- the plan

# Lines of "program options threads seconds".  "." stands for no options.
# M is never added: where it is off by default, the kernel has a reason.
SETS=". C F G J JJ S R U CFGJ CFGSU <<<<<< >>>> ++++ -- UJJ GU GUJJ CFGUJJ FJJ"
[ -z "$own" ] || SETS="$own $SETS"
set -f
rare() { # those with fewer option sets, spread over the plan
	for p in $progs; do
		case $p in
		tsan-*) for o in ${own}m CFGUJm --m m; do
			echo "$p $o 4 $SECS"; done ;;
		msan-*) for o in ${own}m '<<<<<<m' CFGUJm '>>>>m' m; do
			echo "$p $o 1 $SECS"; echo "$p $o 4 $SECS"; done ;;
		libfuzzer-*) for o in m ${own}m CFGSUm; do
			echo "$p $o 1 $SECS"; done ;;
		nomem-*) for o in $own . C G U CFGSU CFGUJJ; do
			[ $SECS -gt 30 ] && s=30 || s=$SECS
			echo "$p $o 1 $s"; echo "$p $o 4 $s"; done ;;
		esac
	done
}
# first one of each program, then the second of each, ...
rare | awk '{ print ++n[$1], $0 }' | sort -k1,1n -k2,2 | cut -d' ' -f2- \
    > "$OUT/rare"
[ -s "$OUT/rare" ] || echo > "$OUT/rare"
i=0
for o in $SETS; do
	for p in $progs; do
		m=
		case $p in
		asan-*) m=${o#.}m ;;
		trap-* | real-*) m=$o ;;
		esac
		[ -n "$m" ] || continue
		for j in 1 4; do
			echo "$p $m $j $SECS"
			awk -v i=$i '{ l[NR] = $0 } END { print l[i % NR + 1] }' \
			    "$OUT/rare"
			i=$((i + 1))
		done
	done
done | sed '/^$/d' > "$OUT/plan"
[ -s "$OUT/plan" ] || cp "$OUT/rare" "$OUT/plan"
set +f
lines=$(awk 'END { print NR }' "$OUT/plan")

num() { # the first of these commands that prints a number
	for c; do
		v=$($c 2>/dev/null) && case $v in
		'' | *[!0-9]*) ;; *) echo "$v"; return ;; esac
	done
	echo 0
}
cpus=$(num "getconf _NPROCESSORS_ONLN" "getconf NPROCESSORS_ONLN" \
    "sysctl -n hw.ncpu")
pages=$(num "getconf _PHYS_PAGES")
mb=$((pages / 1024 * ($(num "getconf PAGESIZE") / 1024)))
[ $mb -gt 0 ] || mb=$(($(num "sysctl -n hw.physmem64" "sysctl -n hw.memsize" \
    "sysctl -n hw.physmem") / 1048576))
if [ -z "$JOBS" ]; then		# half of the runs have 4 threads
	JOBS=$((cpus / 2))
	[ $((mb / 1500)) -lt $JOBS ] && JOBS=$((mb / 1500))
	[ $JOBS -ge 1 ] || JOBS=1
fi

# ----------------------------------------------------------------- the runs

# A failure: keep everything, and let the others stop.
failed() { # worker what program options threads
	{
		echo "$3, options '$4', $5 thread(s): $2"
		echo "  its output: run-$1.txt"
		for f in "$OUT/crash-$1"*; do
			[ -f "$f" ] && echo "  repeat it: cd $OUT &&" \
			    "OBSDMALLOC_OPTIONS='$4' $BIN/$3 ${f##*/}"
		done
		case $3 in real-*) echo "  (with LD_PRELOAD=$BIN/$3.so)" ;; esac
		echo "  the end of its output:"
		tail -5 "$OUT/run-$1.txt" | cut -c1-200 | sed 's/^/    /'
	} > "$OUT/failure-$1"
	: > "$OUT/stop"
}

# one <worker> <program> <options> <threads> <seconds>
one() {
	w=$1 prog=$2 opts=${3#.} j=$4 secs=$5
	out=$OUT/run-$w.txt st=$OUT/$w.st pid=$OUT/$w.pid lib=
	[ -f "$BIN/$prog.so" ] && lib=$BIN/$prog.so
	rm -f "$st" "$pid"
	case $prog in
	libfuzzer-*) set -- -max_total_time=$secs \
	    "-artifact_prefix=$OUT/crash-$w-" "$OUT/corpus" ;;
	*) set -- -j $j -t $secs -o "$OUT/crash-$w.bin" ;;
	esac
	(
		case $prog in
		asan-*) # fuzz_ops.c saves the input when a signal ends it
			ASAN_OPTIONS=abort_on_error=1
			UBSAN_OPTIONS=$ASAN_OPTIONS	# gcc has two runtimes
			export ASAN_OPTIONS UBSAN_OPTIONS ;;
		libfuzzer-*) ASAN_OPTIONS=detect_leaks=0 # libFuzzer's own
			export ASAN_OPTIONS ;;
		msan-*)	MSAN_OPTIONS=abort_on_error=1	# as for asan
			export MSAN_OPTIONS ;;
		tsan-*) TSAN_OPTIONS=report_thread_leaks=0 # NetBSD
			export TSAN_OPTIONS ;;
		nomem-*) # or it could use up the memory or the swap space:
			# capped() in mutate.py says why
			kb=
			[ "$(uname -s)" != SunOS ] || kb=2000000
			[ -f "$BIN/$prog.limit" ] && kb=$(cat "$BIN/$prog.limit")
			[ -z "$kb" ] || ulimit -v $kb || exit ;;
		esac
		cd "$OUT" || exit
		if [ -n "$lib" ]; then
			OBSDMALLOC_OPTIONS=$opts LD_PRELOAD=$lib \
			    "$BIN/$prog" "$@" > "$out" 2>&1 &
		else
			OBSDMALLOC_OPTIONS=$opts "$BIN/$prog" "$@" \
			    > "$out" 2>&1 &
		fi
		echo $! > "$pid"
		wait $!
		echo $? > "$st.new"
		mv "$st.new" "$st"
	) 2>/dev/null &
	t0=$(now)
	while [ ! -f "$st" ]; do
		sleep 1
		if [ -f "$OUT/stop" ]; then
			[ -f "$st" ] && break
			kill "$(cat "$pid")" 2>/dev/null
			sleep 1
			kill -9 "$(cat "$pid")" 2>/dev/null
			return
		fi
		if [ $(($(now) - t0)) -gt $((secs + GRACE)) ]; then
			failed $w "HUNG, left for a debugger: process $(cat \
			    "$pid")" "$prog" "$opts" $j
			return
		fi
	done
	r=$(cat "$st")
	if [ "$r" = 0 ]; then r=ok
	elif [ "$r" = 137 ] || [ "$r" = 265 ] ||	# SIGKILL; ksh: 256 + 9
	    grep 'Sanitizer.* failed to allocate' "$out" >/dev/null ||
	    grep 'Sanitizer: out of memory' "$out" >/dev/null; then
		r=killed
	else
		failed $w "exit status $r" "$prog" "$opts" $j
		r=FAILED
	fi
	echo "$(date '+%d %H:%M:%S') $r $prog '$opts' -j $j -t $secs" \
	    "$(sed -n 's/.*\(seed 0x[0-9a-f]*\).*/\1/p' "$out" | sed 1q)" \
	    >> "$OUT/log"
}

worker() { # its number: takes every JOBS'th line of the plan, round and round
	i=$1
	while [ ! -f "$OUT/stop" ]; do
		left=$((end - $(now)))
		[ $left -gt 0 ] || break
		set -f
		set -- $(sed -n "$((i % lines + 1))p" "$OUT/plan")
		set +f
		[ "$4" -gt $left ] || left=$4
		one $((i % JOBS)) "$1" "$2" "$3" $left
		i=$((i + JOBS))
	done
}

rss() { # of a process, in MB
	r=$(sed -n 's/^VmRSS:[^0-9]*\([0-9]*\).*/\1/p' /proc/$1/status 2>/dev/null)
	[ -n "$r" ] || r=$(ps -o rss= -p $1 2>/dev/null | tr -cd 0-9)
	[ -n "$r" ] && echo $((r / 1024))
}

start=$(now) end=$(($(now) + n))
{
	say "version $(git describe --always --dirty 2>/dev/null || echo unknown)"
	uname -srm
	echo "$cpus processors, $mb MB, $JOBS runs at a time, options '$own'"
} > "$OUT/about"
cat "$OUT/about"
say "runs$progs"
[ -f "$OUT/left-out" ] && sed 's/^/fuzz_long: left out: /' "$OUT/left-out"
say "until $(date -d "@$end" '+%H:%M' 2>/dev/null ||
    date -r $end '+%H:%M' 2>/dev/null || echo "$HOURS from now"); stop it with ^C"

intr=0
trap 'intr=1; : > "$OUT/stop"' INT TERM HUP
all=
long=
for p in $progs; do case $p in real-*) long=$p ;; esac; done
k=0
while [ $k -lt $JOBS ]; do
	(trap '' INT HUP; worker $k; : > "$OUT/$k.done") &
	all="$all $k"
	k=$((k + 1))
done
if [ -n "$long" ]; then
	(trap '' INT HUP; one long $long "${own:-.}" 1 $n; : > "$OUT/long.done") &
	all="$all long"
fi

count() { [ -f "$OUT/log" ] && awk -v r=$1 '$3 == r { n++ } END { print n + 0 }' \
    "$OUT/log" || echo 0; }
said=$start seen=$start
while :; do
	busy=0
	for w in $all; do [ -f "$OUT/$w.done" ] || busy=1; done
	[ $busy = 1 ] || break
	sleep 1
	t=$(now)
	if [ -n "$long" ] && [ $((t - seen)) -ge 600 ]; then
		seen=$t
		r=$(rss "$(cat "$OUT/long.pid")")
		[ -z "$r" ] || echo "$(((t - start) / 60)) $r" >> "$OUT/memory"
	fi
	if [ $((t - said)) -ge 1800 ]; then
		said=$t
		say "$(((t - start) / 60)) minutes: $(count ok) runs passed," \
		    "$(count killed) killed"
	fi
done
wait

# -------------------------------------------------------------- the verdict

[ -f "$OUT/memory" ] && awk '{ if (NR == 1) a = $0; b = $0 } END {
	split(a, x); split(b, y)
	printf "fuzz_long: memory of the one long process: %d MB after %d " \
	    "minutes, %d MB after %d\n", x[2], x[1], y[2], y[1] }' "$OUT/memory"
what="$(count ok) runs passed, $(count killed) killed, in $(((\
$(now) - start) / 60)) minutes; the log: $OUT/log"
for f in "$OUT"/failure-*; do
	[ -f "$f" ] || continue
	say "FAILED: $(cat "$f")"
	bad=1
done
if [ -n "$bad" ]; then
	say "$what"
	say "please report it, with the files named above"
	exit 1
elif [ $intr = 1 ]; then
	say "stopped before the end; no failure until then: $what"
	exit 130
elif [ "$(count killed)" != 0 ]; then
	say "no failure, but the system killed runs, most likely for lack of" \
	    "memory (try JOBS=1): $what"
	exit 3
elif [ "$(count ok)" = 0 ]; then
	say "nothing ran: see $OUT"
	exit 2
fi
say "passed: $what"
