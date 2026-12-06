#!/bin/sh
# checkresult for each module: every entry agrees, at least $2 entries
# ran, and every tool offset entry, at least $3 of them, turned the
# offset with the tool
r=$1 min=$2 mintool=$3
n=$(grep -c '^=== ' "$r")
tool=$(grep -c '^=== .* tool ' "$r")
[ "$(grep -c 'agrees' "$r")" = "$n" ] \
    && [ "$n" -ge "$min" ] \
    && [ "$(grep -c 'turns the offset across the tool' "$r")" = "$tool" ] \
    && [ "$tool" -ge "$mintool" ] \
    && ! grep -q "FAIL" "$r"
