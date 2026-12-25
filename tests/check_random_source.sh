#!/bin/sh
# Does the library use the random generator it should?
#   check_random_source.sh <library.so> system|embedded [label]
# "system": it must import arc4random_buf from the C library.
# "embedded": it must not import any arc4random function (it brings its
# own, hidden one).

# POSIX utilities first: some systems' defaults are older (Solaris'
# /usr/bin/grep has no -e or -r, its awk no sub()).  A tool the caller
# named (NM) keeps the one it meant.
[ -n "$NM" ] && NM=$(command -v "$NM" 2>/dev/null || echo "$NM")
p=$(getconf PATH 2>/dev/null) && PATH=$p:$PATH
lib=$1
want=$2
name=${3:-check_random_source}
NM=${NM:-nm}

# undefined symbols, in nm's POSIX format ("name type ..."; weak ones are
# "w" or "v" in GNU and LLVM nm, "U" in Solaris')
undefined() {
	awk '$2 == "U" || $2 == "w" || $2 == "v" { print $1 }'
}
names=$($NM -P -g -D "$lib" 2>/dev/null | undefined | sed 's/@.*//')
# Mach-O (Darwin) has no dynamic symbol table for -D to read, and names C
# symbols with a leading underscore.
[ -n "$names" ] ||
    names=$($NM -P -g "$lib" 2>/dev/null | undefined | sed 's/^_//')
# The library always imports something.  Without this, "embedded" passed
# any file nm could not read.
if [ -z "$names" ]; then
	printf '%-24s FAIL\n' "$name"
	echo "    $NM reads no undefined symbols from $lib"
	exit 1
fi
imports=$(printf '%s\n' "$names" | grep '^arc4random' | sort -u | tr '\n' ' ')
case $want in
system)
	case " $imports" in
	*" arc4random_buf "*) ok=1 ;;
	*) ok=0 ;;
	esac ;;
embedded)
	[ -z "$imports" ] && ok=1 || ok=0 ;;
*)
	echo "usage: $0 library system|embedded [label]" >&2
	exit 2 ;;
esac
if [ "$ok" = 1 ]; then
	printf '%-24s ok\n' "$name"
	exit 0
fi
printf '%-24s FAIL\n' "$name"
echo "    expected $want, imports: ${imports:-none}"
exit 1
