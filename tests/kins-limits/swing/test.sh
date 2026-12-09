#!/bin/bash -e
# a failed run leaves the var file behind, and it carries offsets
rm -f sim.var sim.var.bak samples.log
echo "run test.ini"
linuxcnc -r test.ini
# the leaning head is built here with halcompile, which needs the build
# tools: not when testing installed packages
if [ -z "$SYSTEM_BUILD" ]; then
    halcompile --install leankins.comp >/dev/null
    # the passes beside the pole again with the S-curve planner and with no
    # blend arcs, and one with C's travel short
    sed -e 's/^MAX_LINEAR_ACCELERATION = .*$/&\nPLANNER_TYPE = 1\nMAX_LINEAR_JERK = 5000000/' \
        -e 's/^MAX_ACCELERATION = .*$/&\nMAX_JERK = 5000000/' pole.ini > scurve.ini
    sed -e 's/^MAX_LINEAR_ACCELERATION = .*$/&\nARC_BLEND_ENABLE = 0/' pole.ini > noblend.ini
    sed -e '/^\[JOINT_4\]$/,/^\[JOINT_5\]$/{s/^MIN_LIMIT = .*$/MIN_LIMIT = -200/;s/^MAX_LIMIT = .*$/MAX_LIMIT = 200/}' \
        pole.ini > travel.ini
    for ini in pole scurve noblend travel; do
        rm -f sim.var sim.var.bak samples.log
        echo "run $ini.ini"
        linuxcnc -r $ini.ini
    done
    rm -f scurve.ini noblend.ini travel.ini
fi
