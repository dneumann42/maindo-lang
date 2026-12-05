#!/bin/sh
set -eu

prefix=/usr/local
case $# in
    0) ;;
    1)
        case $1 in
            -h|--help) printf 'Usage: %s [ABSOLUTE_PREFIX]\n' "$0"; exit 0 ;;
            /*) prefix=$1 ;;
            *) printf 'Installation prefix must be an absolute path.\n' >&2; exit 2 ;;
        esac
        ;;
    *) printf 'Usage: %s [ABSOLUTE_PREFIX]\n' "$0" >&2; exit 2 ;;
esac

package=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ ! -x "$package/bin/maindo" ] ||
   [ ! -f "$package/lib/maindo/runtime.a" ] ||
   [ ! -f "$package/lib/maindo/eval.a" ] ||
   [ ! -d "$package/lib/maindo/llvm" ] ||
   [ ! -d "$package/lib/maindo/stdlib" ] ||
   [ ! -f "$package/include/maindo/value_abi.hpp" ] ||
   [ ! -f "$package/share/maindo/README.md" ]; then
    printf 'Run this installer from an extracted Maindo release.\n' >&2
    exit 1
fi

install -d -- "$prefix/bin" "$prefix/lib/maindo" "$prefix/include/maindo" "$prefix/share/maindo"
for directory in lib include share; do
    cp -R -- "$package/$directory/maindo/." "$prefix/$directory/maindo/"
done
install -m 755 -- "$package/bin/maindo" "$prefix/bin/maindo"
printf 'Installed Maindo in %s.\n' "$prefix"
