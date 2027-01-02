#!/bin/bash
#
# Test the U and W words of G71 and G72: they leave the same stock as
# D and E, per axis, U being a diameter in G7.

run() {
    rs274 -g "$1" 2>&1 | grep -v COMMENT | awk '{$1=""; print}'
}

error() {
    printf 'G18 G21 G90 G8 F100\no100 sub\nG1 X10 Z0\nG1 Z-20\nG1 X20\no100 endsub\no200 sub\nG1 X10 Z0\nG1 X20\nG1 Z-5\no200 endsub\nG0 X30 Z2\n%s\nM2\n' "$1" > error.ngc
    echo "$1: $(rs274 -g error.ngc 2>&1 | grep -i 'error\|bad character')"
    rm -f error.ngc
}

(
    run g7x-stock-uw.ngc > uw.out
    run g7x-stock-de.ngc > de.out
    cat uw.out
    if cmp -s uw.out de.out; then
        echo "U/W cut the same as D/E"
    else
        echo "U/W do not cut the same as D/E"
    fi
    rm -f uw.out de.out
    error "G71 Q100 X30 Z2 U2 D1"
    error "G71 Q100 X30 Z2 W0.1 E0.1"
    error "G71 Q100 X30 Z2 U1 E0.1"
    error "G72 Q200 X30 Z2 W1 D1"
    error "G71 Q100 X30 Z2 D1 E-0.1"
    error "G71 Q100 X30 Z2 W-0.1"
    error "G72 Q200 X30 Z2 U-0.2"
    error "G1 X10 U1"
) > result &
pid=$!

# Give it 10 seconds to complete
count=10
while [ 0 -lt $count ] && kill -0 $pid > /dev/null 2>&1 ; do
    sleep 1
    count=$((count - 1))
done

if kill -0 $pid > /dev/null 2>&1; then
    kill -9 $pid
    echo "error: g7x-stock-uw program seem to be stuck, killing"
    exit 1
fi

exit 0
