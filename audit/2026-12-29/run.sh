#!/bin/sh
# Reproduce the findings in README.md against the library in this tree
# (run make first).  Linux only.  Each line says "present" or "not seen".
# conf (finding 5) needs root: it makes a root-owned options file, in a
# temporary directory and for a copy of the library that reads only that.
cd "$(dirname "$0")" || exit 2
top=$(cd ../.. && pwd)
lib=$top/libobsdmalloc.so
[ -e "$lib" ] || { echo "run make in $top first" >&2; exit 2; }
CC=${CC:-cc}
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
chmod 755 "$tmp"
for p in sealed maplimit canary_reuse overflow; do
	$CC -O1 -g -fno-builtin -o "$tmp/$p" $p.c || exit 2
done
$CC -O1 -g -fno-builtin -o "$tmp/freezero_fork" freezero_fork.c \
    -L"$top" -Wl,-rpath,"$top" -lobsdmalloc -lpthread || exit 2
rc=0

# try NAME OPTIONS COMMAND...: exit status 1 from it means present
try() {
	name=$1 opts=$2; shift 2
	out=$(OBSDMALLOC_OPTIONS=$opts LD_PRELOAD=$lib "$@" 2>/dev/null)
	r=$?
	case $r in 0) s='not seen';; 1) s=present; rc=1;; *) s="status $r";; esac
	printf '%-28s %-9s %s\n' "$name" "$s" "$(echo "$out" | tail -1)"
}

try "1 sealed" "" "$tmp/sealed"
for o in G CFGJU mCFGJU S; do
	try "2 malloc aborts, $o" $o "$tmp/maplimit" alloc 2500
done
try "2 free aborts, defaults" "" "$tmp/maplimit" free
try "3 freezero in a fork child" "" "$tmp/freezero_fork" 16 60

for a in "C 200 224" "CFGU 200 224" "CFGJU 200 224" "C 5000 8192"; do
	set -- $a
	seen=0 bad=0 i=0
	while [ $i -lt 30 ]; do
		OBSDMALLOC_OPTIONS=$1 LD_PRELOAD=$lib "$tmp/canary_reuse" \
		    "$2" "$3" >/dev/null 2>&1
		case $? in 0) seen=$((seen + 1));;
		1) seen=$((seen + 1)); bad=$((bad + 1));; esac
		i=$((i + 1))
	done
	s='not seen'; [ $bad -gt 0 ] && { s=present; rc=1; }
	printf '%-28s %-9s %s\n' "4 canary, $1, $2 bytes" "$s" \
	    "undetected in $bad of $seen runs that reused the slot"
done

if [ "$(id -u)" != 0 ] || ! command -v setpriv >/dev/null ||
    ! command -v unshare >/dev/null; then
	echo "5 conf: skipped (needs root, setpriv and unshare)"
	exit $rc
fi
conf=$tmp/obsdmalloc.conf
( cd "$top" && $CC -O2 -std=gnu11 -fPIC -fvisibility=hidden -shared \
    -fno-strict-aliasing -fno-builtin -DOBM_SHARED_LIB \
    -DOBM_PAGE_SHIFT="$(getconf PAGESIZE | awk '{ s = 0
	while ($1 > 1) { $1 /= 2; s++ }; print s }')" \
    -DOBM_MALLOC_CONF="\"$conf\"" -o "$tmp/conf.so" \
    obsdmalloc.c obm_random.c -lpthread ) || exit 2
user="setpriv --reuid 1000 --regid 1000 --clear-groups"
# conf_try NAME MODE LINE [WRAPPER...]
conf_try() {
	name=$1 mode=$2 line=$3; shift 3
	echo "$line" > "$conf"; chmod "$mode" "$conf"
	# the outer redirection hides the shell's own "Aborted"
	{ msg=$($user "$@" env LD_PRELOAD="$tmp/conf.so" \
	    "$tmp/overflow" 2>&1); r=$?; } 2>/dev/null
	case "$r:$msg" in
	1:*obsdmalloc.conf*) s='not seen'; m="not in effect, with a warning";;
	1:*) s=present; m="not in effect, no warning"; rc=1;;
	*) s='not seen'; m="in effect";;
	esac
	printf '%-28s %-9s %s\n' "5 $name" "$s" "$m"
}
conf_try "conf, plain" 644 CFGJU
conf_try "conf, user namespace" 644 CFGJU \
    unshare -U --map-user=1000 --map-group=1000
conf_try "conf, over 15 letters" 644 '>>>>>>>>+++++++CFGJU'
conf_try "conf, group-writable" 664 CFGJU
exit $rc
