#!/bin/sh
# tests/obmtest_fullstatic, the test program linked with -static, could not
# be built.  If this system is the reason, say why in one line and exit
# with 0.  Otherwise exit with 1: the mistake is ours.
#   why_no_static.sh "<compiler and flags>" "<libraries>"
# What it builds is obm_probe_static.out, which make clean removes.
cc=$1 libs=$2 why=

# can <source> [flag]: does the compiler make a static program of it?
can() {
	$cc -fno-builtin -static -o obm_probe_static.out "$@" $libs \
	    >/dev/null 2>&1
}
runs() {
	(ulimit -c 0; ./obm_probe_static.out) >/dev/null 2>&1
}
if ! echo 'int main(void) { return 0; }' | can -x c -; then
	why="no static C library for this compiler"
elif ! runs; then
	why="static programs from this compiler do not run here"
elif ! can tests/static_malloc_control.c || ! runs; then
	why="a static program cannot have a malloc of its own here"
fi
[ -n "$why" ] && echo "$why"
