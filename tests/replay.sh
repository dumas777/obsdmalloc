#!/bin/sh
# Replay fuzzer inputs that once found bugs.  File names end in
# -<options>-j<threads>.bin, "none" meaning no options.
#   replay.sh <fuzz_ops binary> [library to preload]
fuzz=${1:-tests/fuzz_ops}
lib=$2
rc=0
ulimit -c 0
for f in tests/regressions/*.bin; do
	[ -f "$f" ] || continue
	base=${f##*/}
	o=${base%-j*.bin}
	o=${o##*-}
	[ "$o" = none ] && o=
	if OBSDMALLOC_OPTIONS="$o" LD_PRELOAD="$lib" "$fuzz" "$f" \
	    >/dev/null 2>&1; then
		printf '%-24s ok\n' "replay ${base%.bin}"
	else
		printf '%-24s FAIL\n' "replay ${base%.bin}"
		rc=1
	fi
done
exit $rc
