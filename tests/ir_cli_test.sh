#!/bin/sh
set -eu

maindo=$1
fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
mkdir -p "$fixture/project/.git" "$fixture/project/src"
source="$fixture/project/src/main.maindo"
cache="$fixture/project/.maindocache"
cat > "$source" <<'MAINDO'
fun total first (second = 22) { + first second }
assert (= (total 20) 42)
echo (total (second = 20) (first = 22))
MAINDO

# Record the paths Clang actually reads and writes.
cat > "$fixture/clang" <<'CLANG'
#!/bin/sh
printf '%s\n' "$@" > "$MAINDO_TEST_CLANG_ARGS"
exec "${MAINDO_TEST_REAL_CLANG:-clang++}" "$@"
CLANG
chmod +x "$fixture/clang"
export MAINDO_TEST_REAL_CLANG="${MAINDO_CLANG:-clang++}"
export MAINDO_TEST_CLANG_ARGS="$fixture/clang-args"
export MAINDO_CLANG="$fixture/clang"

cd "$fixture"
[ "$("$maindo" --run --no-eval "$source")" = 42 ]
ir=$(sed -n '\|/program\.ll$|p' "$MAINDO_TEST_CLANG_ARGS")
executable=$(sed -n '/^-o$/{n;p;}' "$MAINDO_TEST_CLANG_ARGS")
build_dir=${ir%/program.ll}
[ "${build_dir%/*}" = "$cache" ]
[ "$executable" = "$build_dir/program" ]
[ ! -e "$build_dir" ]

explicit_ir="$fixture/export.ll"
[ "$("$maindo" --run --no-eval --emit-ir "$explicit_ir" "$source")" = 42 ]
[ "$(sed -n '\|/export\.ll$|p' "$MAINDO_TEST_CLANG_ARGS")" = "$explicit_ir" ]
test -s "$explicit_ir"

kept_binary="$fixture/kept-program"
"$maindo" --no-eval -o "$kept_binary" "$source"
[ "$("$kept_binary")" = 42 ]
ir=$(sed -n '\|/program\.ll$|p' "$MAINDO_TEST_CLANG_ARGS")
build_dir=${ir%/program.ll}
[ "${build_dir%/*}" = "$cache" ]
[ ! -e "$build_dir" ]
[ ! -e "$kept_binary.ll" ]
