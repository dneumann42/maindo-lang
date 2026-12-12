#!/bin/sh
set -eu

kind=$1
name=$2
case "$name" in
    ''|*[!a-zA-Z0-9_]*)
        printf '%s\n' 'NAME must contain only letters, digits, and underscores.' >&2
        exit 1
        ;;
esac

test_dir=$(dirname -- "$0")
case "$kind" in
    test) file="$test_dir/${name}_test.cpp" ;;
    suite) file="$test_dir/${name}_suite_test.cpp" ;;
    *) exit 2 ;;
esac

# Refuse to replace an existing test, even if two generators run at once.
set -C
{
    printf '#include <doctest/doctest.h>\n\n'
    if [ "$kind" = suite ]; then
        printf 'TEST_SUITE("%s") {\n' "$name"
        printf '    TEST_CASE("replace with a behavior to test") {\n'
        printf '        CHECK(true); // Replace with an assertion.\n'
        printf '    }\n}\n'
    else
        printf 'TEST_CASE("%s") {\n' "$name"
        printf '    CHECK(true); // Replace with an assertion.\n'
        printf '}\n'
    fi
} > "$file"

printf 'Created %s\n' "$file"
