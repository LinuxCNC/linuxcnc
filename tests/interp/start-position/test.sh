#!/bin/bash
# Where the program starts, with and without -P.  G54 is at X10 Y20 Z30 and
# G92 at X1 Y2 Z3; rotated.var turns G54 by 90 degrees as well.
for v in plain rotated; do cp $v.var.template $v.var; done
trap 'rm -f plain.var rotated.var plain.var.bak rotated.var.bak copy.ngc' EXIT

run() {
    echo "== ${*@Q}"
    rs274 -g -t test.tbl "$@" test.ngc 2>&1 |
        grep -v '^executing' | awk '/MESSAGE|STRAIGHT|^[^ ]/' |
        sed 's/^ *[0-9]* *N\.*[0-9]* *//'
    echo "exit ${PIPESTATUS[0]}"
}

run -i mm.ini -v plain.var
run -i mm.ini -v plain.var -P "X111 Y222 Z33 A5"
run -i mm.ini -v rotated.var -P "X111 Y222 Z33"
# without an INI file a machine unit is an inch
run -v plain.var -P "x12 y+23 z34"
# A is linear: inches too
run -i inch.ini -v plain.var -P "X12Y23Z34A2"

for bad in "" "10" "X" "X1 X2" "X1 U2" "Xnan" "X--1" "X+-1" "X1,Y2" "X1e2"; do
    run -i mm.ini -v plain.var -P "$bad"
done
# not on this machine
run -i inch.ini -v plain.var -P "B1"

# a mistake that puts the program in the place of the output file
cp test.ngc copy.ngc
rs274 -g -t test.tbl -P -i mm.ini copy.ngc 2>&1 | grep position:
rs274 -g -t test.tbl -P X10 Y20 copy.ngc 2>&1 | grep input
cmp test.ngc copy.ngc && echo "program kept"
