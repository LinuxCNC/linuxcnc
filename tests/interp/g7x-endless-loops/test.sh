#!/bin/bash
#
# G7x profiles that used to make the interpreter loop forever.  Each
# program must end, normally or with an error, within 10 seconds.

for f in g72-1-tiny-step.ngc g72-1-large-allowance.ngc g72-narrow-slot.ngc; do
    echo "== $f"
    timeout -s KILL 10 rs274 -g $f 2>&1 | awk '{$1=""; print}'
    if [ "${PIPESTATUS[0]}" -eq 137 ]; then
        echo "error: $f seems to be stuck, killed"
        exit 1
    fi
done
exit 0
