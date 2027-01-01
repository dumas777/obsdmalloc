#!/bin/sh
# tests/why_no_static.sh must give a reason only where the system is the
# reason, and a different one for each: anything else is a mistake of ours,
# which make test has to report.  The compilers are stand-ins.
#   check_no_static.sh <directory for temporary files>
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
tmp=$1
[ -d "$tmp" ] || mkdir "$tmp" || exit 1
bad=0

# A stand-in compiler: $1 its name, $2 what it does with the empty program,
# $3 with the one that has a malloc of its own (works, dies or fails: a
# program that runs, one that does not, or no program at all).
compiler() {
	{
		echo '#!/bin/sh'
		echo "do=$2"
		echo 'while [ $# -gt 0 ]; do case $1 in -o) o=$2 ;;'
		echo "*static_malloc_control.c) do=$3 ;; esac; shift; done"
		echo 'case $do in fails) exit 1 ;; works) r=0 ;; *) r=1 ;; esac'
		echo 'printf "#!/bin/sh\nexit $r\n" > "$o"; chmod 755 "$o"'
	} > "$tmp/cc-$1"
	chmod 755 "$tmp/cc-$1"
}
compiler nolibc fails fails
compiler norun dies dies
compiler ownmalloc works fails
compiler fine works works

# want <name> <status> <text the reason must hold>
want() {
	out=$(sh tests/why_no_static.sh "$tmp/cc-$1" "" 2>&1)
	st=$?
	if [ $st -ne "$2" ] || ! echo "$out" | grep "$3" >/dev/null; then
		bad=1
		echo "why_no_static.sh, $1: status $st (wanted $2): $out"
	fi
}
want nolibc 0 'no static C library'
want norun 0 'do not run here'
want ownmalloc 0 'malloc of its own'
want fine 1 '^$'

[ $bad -eq 0 ] && r=ok || r=FAIL
printf '%-24s %s\n' check_no_static $r
exit $bad
