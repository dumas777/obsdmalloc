#!/bin/sh
# Runs a fuzzer built with a sanitizer and, if it fails, says what kind of
# failure it is: a bug to report, a run the system killed (usually out of
# memory), or a sanitizer that does not work on this machine whatever it
# is given.
#   san_run.sh run <compiler> <sanitizer flags> <command> [argument ...]
#       exit status 0: passed; 1: a failure; 2: the sanitizer itself does
#       not work here; 3: killed
#   san_run.sh build <compiler> <sanitizer flags>
#       after a build that failed: explains it if the sanitizer is why
# Only a failed run is ever explained, and none is made to pass: the
# fuzzing did not finish.
p=$(getconf PATH 2>/dev/null) && PATH=$PATH:$p
mode=$1 cc=$2 flags=$3
shift 3
tmp=${SAN_RUN_TMP:-tests}

# Can a program without obsdmalloc be built with this sanitizer, and run?
control() {
	case "$flags" in
	*fuzzer*) def=-DOBM_LIBFUZZER arg=-runs=10 ;;
	*) def= arg= ;;
	esac
	exe=$tmp/san_control.out
	why=
	$cc -O1 -g $flags $def tests/san_control.c -lpthread -o "$exe" \
	    >/dev/null 2>&1 || why="a program without obsdmalloc does not build"
	[ -n "$why" ] || (ulimit -c 0; "$exe" $arg) >/dev/null 2>&1 ||
	    why="a program without obsdmalloc, built the same way, fails too"
	rm -f "$exe"
	[ -z "$why" ]
}

broken() {
	cat <<END
*** The sanitizer does not work on this machine: $why.
    This says nothing about obsdmalloc; nothing was tested.  (Compiler: $cc)
    Usual causes, by system, are under "make fuzz" in TESTING.md: a missing
    runtime package, or address randomisation the runtime refuses.
    If you already worked around that for the fuzzer itself, and it printed
    a report naming obsdmalloc.c, that report is a failure: please report it.
END
}

if [ "$mode" = build ]; then
	control || broken
	exit 1
fi

"$@"
st=$?
[ $st -eq 0 ] && exit 0
# killed by SIGKILL: 128 + 9, in ksh 256 + 9
if [ $st -eq 137 ] || [ $st -eq 265 ]; then
	cat <<END
*** NOT FINISHED: the run was killed (SIGKILL), most likely because the
    machine ran out of memory (the kernel's log says).  The fuzzer had
    reported no error.  The sanitizer's own memory grows for as long as
    option M (random placement) is on, which is the default on most systems;
    see "make fuzz" in TESTING.md for runs that need less.
END
	exit 3
fi
if ! control; then
	broken
	exit 2
fi
echo "FAILED (exit status $st): not a known limit of the system; please report it"
exit 1
