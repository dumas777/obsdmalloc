#!/bin/sh
# posix_spawn() from a program with 200 shared libraries loaded, the
# library preloaded, under the default options and under CFGSU.
#   check_spawn_libs.sh <library> <spawn_test> <spawn_control> <spawnlib.so>
# With LD_BIND_NOW=1 every run must pass.  With lazy binding too, except
# where the system itself is broken (FreeBSD 15.1's posix_spawn(), PR
# 295991: the child overflows its 4096-byte stack).  That is measured, not
# guessed from the system's name: the failure is excused only if
# spawn_control, which uses the system's own malloc, fails as well, and
# never if the allocator printed a diagnostic.
# The 200 copies go to tests/preload-tmp (removed by "make clean").

p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=$1
prog=$2
control=$3
one=$4
runs=20
libs=200
tmp=$(pwd)/tests/preload-tmp
mkdir -p "$tmp" || exit 1
ulimit -c 0
unset LD_BIND_NOW
known=0	# 1: the control failed too; 2: it passed

i=0
while [ $i -lt $libs ]; do
	# copies, not links: the dynamic linker loads one file only once
	cp "$one" "$tmp/spawnlib$i.so" || exit 1
	i=$((i+1))
done

# stops at the first failure: each hang costs its whole time limit
fail() {
	printf '%-24s FAIL\n' check_spawn_libs
	echo "    options '$1', $2:"
	sed -e 's/^/    /' -e 8q "$tmp/spawn.err"
	exit 1
}

# attempt <options>: as LD_BIND_NOW is set by the caller
attempt() {
	OBSDMALLOC_OPTIONS=$1 LD_PRELOAD="$lib" \
	    "$prog" $runs $libs "$tmp/spawnlib" 2>"$tmp/spawn.err"
	st=$?
	# no diagnostic may go unnoticed, or be taken for the system's bug
	if grep -q ' in [[:lower:]_]*(): ' "$tmp/spawn.err"; then
		st=3
	fi
	return $st
}

for o in '' CFGSU; do
	LD_BIND_NOW=1
	export LD_BIND_NOW
	attempt "$o" || fail "$o" "LD_BIND_NOW=1"
	unset LD_BIND_NOW
	attempt "$o"
	st=$?
	[ $st -eq 0 ] && continue
	if [ $st -eq 1 ]; then
		if [ $known -eq 0 ]; then
			"$control" $runs $libs "$tmp/spawnlib" \
			    2>"$tmp/control.err"
			[ $? -eq 1 ] && known=1 || known=2
		fi
		[ $known -eq 1 ] && continue
	fi
	fail "$o" "lazy binding"
done
if [ $known -eq 1 ]; then
	printf '%-24s ok (known system bug)\n' check_spawn_libs
	echo "    posix_spawn() with $libs libraries fails here with the" \
	    "system's own malloc too"
	echo "    (FreeBSD PR 295991); LD_BIND_NOW=1 avoids it"
else
	printf '%-24s ok\n' check_spawn_libs
fi
exit 0
