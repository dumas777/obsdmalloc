#!/bin/sh
# Runs a program with address space randomisation off, for code that acts
# only in the memory layout this gives: on FreeBSD 15 the stack is then at
# the top of the address space, inside option M's range, and otherwise low,
# far outside it.
#   noaslr.sh <program> [argument ...]
# Exit status 77: this system has no way to turn it off for one program.
PATH=$PATH:/usr/sbin:/sbin
if proccontrol -m aslr -s disable true >/dev/null 2>&1; then
	exec proccontrol -m aslr -s disable "$@"	# FreeBSD
elif setarch "$(uname -m)" -R true >/dev/null 2>&1; then
	exec setarch "$(uname -m)" -R "$@"		# Linux
elif command -v paxctl >/dev/null 2>&1; then		# NetBSD: marks a file
	p=$1
	shift
	cp "$p" "$p.noaslr" && paxctl +a "$p.noaslr" || exit 77
	exec "$p.noaslr" "$@"
fi
exit 77
