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
if [ ! -x "$package/bin/owl" ] ||
   [ ! -f "$package/lib/owl/runtime.a" ] ||
   [ ! -f "$package/lib/owl/eval.a" ] ||
   [ ! -d "$package/lib/owl/llvm" ] ||
   [ ! -d "$package/lib/owl/stdlib" ] ||
   [ ! -f "$package/include/owl/value_abi.hpp" ] ||
   [ ! -f "$package/share/owl/README.org" ]; then
    printf 'Run this installer from an extracted owl release.\n' >&2
    exit 1
fi

install -d -- "$prefix/bin" "$prefix/lib/owl" "$prefix/include/owl" "$prefix/share/owl"
for directory in lib include share; do
    cp -R -- "$package/$directory/owl/." "$prefix/$directory/owl/"
done
install -m 755 -- "$package/bin/owl" "$prefix/bin/owl"
printf 'Installed owl in %s.\n' "$prefix"
