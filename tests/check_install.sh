#!/bin/sh
# "make install" must put a new library in place of the old one, never
# write into the old file: running programs have that file mapped and
# crash when it changes.  Where every program is preloaded
# (/etc/ld.so.preload), cp itself is one of them: it died half way and
# left an empty library behind.
#   check_install.sh <make> <file name of the library, with its version>
# Installs below tests/install-tmp (removed by "make clean").  The second
# name (hard link) of the old file stands for the programs that still use it.
make=$1 so=$2
d=$(pwd)/tests/install-tmp
rc=0
bad() { echo "check_install: $*"; rc=1; }

mkdir -p tests/install-tmp/p/lib || exit 1
rm -f tests/install-tmp/in-use tests/install-tmp/p/lib/libobsdmalloc.*
echo "the old library" > "$d/p/lib/$so" &&
    ln "$d/p/lib/$so" "$d/in-use" || exit 1

$make install DESTDIR="$d" PREFIX=/p > "$d/log" 2>&1 ||
    { cat "$d/log"; bad "make install failed"; }

[ "$(head -n 1 "$d/in-use" | tr -d '\0')" = "the old library" ] ||
    bad "the old library was overwritten in place: programs using it crash"
cmp "$so" "$d/p/lib/$so" || bad "the installed library differs from the built one"
cmp "$so" "$d/p/lib/libobsdmalloc.so" || bad "libobsdmalloc.so is not the new library"
[ -x "$d/p/lib/$so" ] || bad "the installed library is not executable"
[ ! -e "$d/p/lib/$so.new" ] || bad "a temporary file was left behind"
[ $rc = 0 ] && printf '%-24s ok\n' check_install
exit $rc
