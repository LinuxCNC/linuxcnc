#!/bin/bash
set -e
. ../lib.sh

# a table and a head, two primaries: one rotary turns the tool, so no
# pair, and that one names the pose
run "xyzab_tdr_kins" \
    "setp xyzab_tdr_kins.x-offset 3
setp xyzab_tdr_kins.z-offset 11
setp xyzab_tdr_kins.tool-offset-z 7
setp xyzab_tdr_kins.x-rot-point 1
setp xyzab_tdr_kins.y-rot-point 2
setp xyzab_tdr_kins.z-rot-point 5" \
    "joints=5 jnt=10,20,30,15,25 orient=- posejoint=4" 1
