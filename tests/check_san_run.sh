#!/bin/sh
# tests/san_run.sh must tell three things apart: a failure the fuzzer
# found, a run the system killed (out of memory), and a sanitizer that
# does not work on this machine at all.  Needs no sanitizer: the compiler
# and the fuzzer are stand-ins.
#   check_san_run.sh <directory for temporary files>
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
tmp=$1
[ -d "$tmp" ] || mkdir "$tmp" || exit 1
bad=0

# stand-ins for the compiler: its program works, its program dies, and
# it cannot build one (the last argument but one is -o's file)
for k in works dies; do
	{
		echo '#!/bin/sh'
		echo 'while [ $# -gt 0 ]; do [ "$1" = -o ] && o=$2; shift; done'
		[ $k = works ] && r=0 || r=1
		echo "printf '#!/bin/sh\\nexit $r\\n' > \"\$o\"; chmod 755 \"\$o\""
	} > "$tmp/cc-$k"
	chmod 755 "$tmp/cc-$k"
done

# not this machine's: an installed obsdmalloc changes what is said
unset LD_PRELOAD
SAN_RUN_PRELOAD=$tmp/preload
export SAN_RUN_PRELOAD
: > "$SAN_RUN_PRELOAD"

# want <name> <status> <text> <compiler> <command>: check one verdict
want() {
	out=$(SAN_RUN_TMP="$tmp" sh tests/san_run.sh run "$4" -fsan \
	    sh -c "$5" 2>&1)
	st=$?
	if [ $st -ne "$2" ] || ! echo "$out" | grep -q "$3"; then
		bad=1
		echo "    $1: status $st (want $2), output: $out"
	fi
}
want passes 0 'fine' "$tmp/cc-works" 'echo fine'
want finding 1 '^FAILED' "$tmp/cc-works" 'exit 77'
want killed 3 'out of memory' "$tmp/cc-works" 'kill -9 $$'
want no_start 2 'does not work on this machine' "$tmp/cc-dies" 'exit 1'
want no_build 2 'does not work on this machine' false 'exit 1'
want not_preloaded 2 'a program without obsdmalloc' "$tmp/cc-dies" 'exit 1'
echo /usr/local/lib/libobsdmalloc.so > "$SAN_RUN_PRELOAD"
want preloaded 2 'obsdmalloc loaded into' "$tmp/cc-dies" 'exit 1'
want preloaded_finding 1 '^FAILED' "$tmp/cc-works" 'exit 77'

# UBSan prints an error and goes on unless it is told not to, and the run
# then passes: make fuzz-libfuzzer was built that way until 2026-12-30.
makefile=$(sed -e ':a' -e '/\\$/{' -e 'N' -e 's/\\\n//' -e 'ba' -e '}' Makefile)
goes_on=$(printf '%s\n' "$makefile" |
    grep '^[^#]*-fsanitize=[a-z,]*undefined' |
    grep -v 'fno-sanitize-recover=all' | grep -v 'undefined-trap-on-error')
if [ -n "$goes_on" ]; then
	bad=1
	echo "    an error of UBSan would not fail this: $goes_on"
fi

# With _FORTIFY_SOURCE, clang's AddressSanitizer does not check a small
# memset() or memcpy() of a fixed size: it sees calls it does not know,
# which become plain stores later.  $(OBM_CFLAGS) turns it on, so a build
# with a sanitizer has to turn it off after that.  make fuzz did so before
# it, to no effect, until 2026-12-31.
with='-fsanitize='
for v in $(printf '%s\n' "$makefile" |
    sed -n 's/^\([A-Z_]*\)[[:space:]]*=.*-fsanitize=.*/\1/p'); do
	with="$with|\\($v\\)"
done
builds=$(printf '%s\n' "$makefile" | grep '^[[:space:]].*(OBM_CFLAGS)' |
    grep -E -e "$with")
fortified=$(printf '%s\n' "$builds" |
    grep -v '(OBM_CFLAGS).*-U_FORTIFY_SOURCE')
if [ -z "$builds" ] || [ -n "$fortified" ]; then
	bad=1
	echo "    built with a sanitizer and _FORTIFY_SOURCE:" \
	    "${fortified:-(no build found in the Makefile)}"
fi

rm -f "$tmp/cc-works" "$tmp/cc-dies" "$tmp/preload"
rmdir "$tmp" 2>/dev/null
[ $bad -eq 0 ] && r=ok || r=FAIL
printf '%-24s %s\n' check_san_run $r
exit $bad
