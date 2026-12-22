#!/bin/bash
# the depths the drill moves to, in mm to two places
status=0
for ini in mm inch mm-set inch-set; do
    echo "== $ini"
    rs274 -i $ini.ini -g test.ngc 2>&1 | awk -F'[(,)]' '
        /UNITS_MM/ { u = 1 }
        /UNITS_INCHES/ { u = 25.4 }
        /STRAIGHT_TRAVERSE|STRAIGHT_FEED/ { printf " %.2f", $4 * u }
        /SET_MOTION_CONTROL_MODE.CANON_CONTINUOUS/ { print "" }'
    [ "${PIPESTATUS[0]}" = 0 ] || status=1
done
exit $status
