#!/bin/sh
# Compare obsdmalloc's speed and memory with the system's malloc.
# tests/bench runs each workload on each thread count, first with the
# system's malloc (LD_PRELOAD removed), then with the library preloaded,
# once under each option set; that round is repeated BENCH_REPS times, so
# a machine that slows down (heat, another program) slows both.  The
# table shows the medians, and the ratio obsdmalloc / system.
#
# usage: tests/bench.sh [library]       (default tests/libobm_test.so)
#   BENCH_REPS     rounds (default 5)
#   BENCH_THREADS  thread counts (default 1, 4 and the number of CPUs)
#   BENCH_WORK     workloads (default small medium large realloc xthread)
#   BENCH_OPTS     obsdmalloc option sets, "default" for none (default:
#                  default)
#   BENCH_SCALE    work per run, a factor (default 1)
# Raw results: tests/log-bench.txt.

# POSIX utilities first (Solaris' /usr/bin/awk is not POSIX)
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=${1:-tests/libobm_test.so}
case $lib in /*) ;; *) lib=$(pwd)/$lib;; esac
prog=./tests/bench
raw=tests/log-bench.txt
reps=${BENCH_REPS:-5}
work=${BENCH_WORK:-small medium large realloc xthread}
opts=${BENCH_OPTS:-default}
scale=${BENCH_SCALE:-1}
ncpu=$(getconf _NPROCESSORS_ONLN 2>/dev/null) || ncpu=1
if [ -n "$BENCH_THREADS" ]; then threads=$BENCH_THREADS
elif [ "$ncpu" -gt 4 ]; then threads="1 4 $ncpu"
elif [ "$ncpu" -gt 1 ]; then threads="1 $ncpu"
else threads=1
fi
[ -x "$prog" ] || { echo "bench: no $prog (make tests/bench)" >&2; exit 1; }
[ -f "$lib" ] || { echo "bench: no $lib" >&2; exit 1; }

libc=$(getconf GNU_LIBC_VERSION 2>/dev/null) ||
    libc=$(for l in /lib/ld-musl-*.so.1; do "$l" 2>&1; done |
        sed -n 's/^Version \(.*\)/musl \1/p')
echo "system: $(uname -srm), ${libc:-C library unknown}, $ncpu CPUs," \
    "page size $(getconf PAGESIZE 2>/dev/null)"
echo "library: $lib"
echo "rounds: $reps; threads: $threads; scale: $scale"
[ -n "$LD_PRELOAD" ] &&
    echo "note: LD_PRELOAD was set ($LD_PRELOAD); removed for every run"
: > "$raw"

# the system's malloc: no preload, no options
nopreload() {
	(unset LD_PRELOAD OBSDMALLOC_OPTIONS; exec "$@")
}

# one run: label, expected allocator, then the environment and program
one() {
	label=$1 want=$2; shift 2
	out=$("$@" -w "$w" -t "$t" -n "$scale") || {
		echo "bench: $w, $t threads, $label: exit status $?" >&2
		exit 1
	}
	set -- $out
	if [ "$4" != "$want" ]; then
		echo "bench: $label run used $4's malloc, not $want's" \
		    "(an /etc/ld.so.preload?)" >&2
		exit 1
	fi
	echo "$out $label" >> "$raw"
}

r=0
while [ $r -lt "$reps" ]; do
	r=$((r + 1))
	printf 'round %s of %s:' "$r" "$reps"
	for w in $work; do
		for t in $threads; do
			one system system nopreload "$prog"
			for o in $opts; do
				[ "$o" = default ] && v= || v=$o
				one "$o" obsdmalloc env LD_PRELOAD="$lib" \
				    OBSDMALLOC_OPTIONS="$v" "$prog"
			done
		done
		printf ' %s' "$w"
	done
	echo
done

# result <work> <threads> <alloc> <wall> <user> <sys> <rss> <label>
awk -v opts="$opts" -v work="$work" -v threads="$threads" '
function median(key,   n, i, j, v, a) {
	n = cnt[key]
	for (i = 1; i <= n; i++) {
		v = val[key, i]
		for (j = i - 1; j >= 1 && a[j] > v; j--)
			a[j + 1] = a[j]
		a[j + 1] = v
	}
	return n % 2 ? a[(n + 1) / 2] : (a[n / 2] + a[n / 2 + 1]) / 2
}
function add(key, v) { val[key, ++cnt[key]] = v }
$1 == "result" {
	k = $2 SUBSEP $3 SUBSEP $9
	add("wall" SUBSEP k, $5)
	add("cpu" SUBSEP k, $6 + $7)
	add("rss" SUBSEP k, $8 / 1024)
}
END {
	no = split(opts, o, " ")
	nw = split(work, w, " ")
	nt = split(threads, t, " ")
	printf "\nmedian wall time in seconds, and obsdmalloc / system" \
	    " (wall, then CPU time)\n%-8s %3s %8s", "work", "thr", "system"
	for (i = 1; i <= no; i++)
		printf "  %22s", o[i]
	printf "\n"
	for (a = 1; a <= nw; a++)
		for (b = 1; b <= nt; b++) {
			s = w[a] SUBSEP t[b] SUBSEP "system"
			sw = median("wall" SUBSEP s); sc = median("cpu" SUBSEP s)
			printf "%-8s %3s %8.3f", w[a], t[b], sw
			for (i = 1; i <= no; i++) {
				k = w[a] SUBSEP t[b] SUBSEP o[i]
				ow = median("wall" SUBSEP k)
				oc = median("cpu" SUBSEP k)
				printf "  %8.3f %6.2fx %6.2fx", ow, ow / sw,
				    oc / sc
				lw[i, b] += log(ow / sw); nl[i, b]++
			}
			printf "\n"
		}
	printf "geometric mean of the wall-time ratios:\n"
	for (i = 1; i <= no; i++) {
		printf "  %-10s", o[i]
		for (b = 1; b <= nt; b++)
			printf "  %s thr %.2fx", t[b], exp(lw[i, b] / nl[i, b])
		printf "\n"
	}
	printf "\nmedian peak RSS in MiB\n%-8s %3s %8s", "work", "thr", "system"
	for (i = 1; i <= no; i++)
		printf "  %16s", o[i]
	printf "\n"
	for (a = 1; a <= nw; a++)
		for (b = 1; b <= nt; b++) {
			s = w[a] SUBSEP t[b] SUBSEP "system"
			sr = median("rss" SUBSEP s)
			printf "%-8s %3s %8.1f", w[a], t[b], sr
			for (i = 1; i <= no; i++) {
				k = w[a] SUBSEP t[b] SUBSEP o[i]
				orss = median("rss" SUBSEP k)
				printf "  %8.1f %6.2fx", orss, orss / sr
			}
			printf "\n"
		}
}' "$raw"
