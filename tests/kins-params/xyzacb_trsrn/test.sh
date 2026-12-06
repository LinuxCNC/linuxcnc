#!/bin/bash
set -e
. ../lib.sh

# a table and a head, two primaries: one rotary turns the tool, so no
# pair, and that one names the pose
run "xyzacb_trsrn" \
    "setp xyzacb_trsrn_kins.nut-angle 45
setp xyzacb_trsrn_kins.y-pivot 100
setp xyzacb_trsrn_kins.z-pivot 200
setp xyzacb_trsrn_kins.x-offset 5
setp xyzacb_trsrn_kins.y-offset 7
setp xyzacb_trsrn_kins.y-rot-axis 300
setp xyzacb_trsrn_kins.z-rot-axis 400
setp xyzacb_trsrn_kins.tool-offset-z 50
setp xyzacb_trsrn_kins.pre-rot 0.3
setp xyzacb_trsrn_kins.primary-angle 20
setp xyzacb_trsrn_kins.secondary-angle 35" \
    "joints=6 jnt=10,20,30,15,25,35 orient=5,4 posejoint=4" 1
run "xyzacb_trsrn" \
    "setp xyzacb_trsrn_kins.nut-angle 45
setp xyzacb_trsrn_kins.y-pivot 100
setp xyzacb_trsrn_kins.z-pivot 200
setp xyzacb_trsrn_kins.pre-rot 0.3
setp xyzacb_trsrn_kins.primary-angle 20
setp xyzacb_trsrn_kins.secondary-angle 35" \
    "joints=6 jnt=10,20,30,15,25,35 orient=-" 2

# a tool offset across the tool, a tool held off the spindle axis: its X
# and Y turn with the tool frame the module reports, the same in realtime
# and outside it
run "xyzacb_trsrn" \
    "setp xyzacb_trsrn_kins.nut-angle 45
setp xyzacb_trsrn_kins.y-pivot 100
setp xyzacb_trsrn_kins.z-pivot 200
setp xyzacb_trsrn_kins.x-offset 5
setp xyzacb_trsrn_kins.y-offset 7
setp xyzacb_trsrn_kins.y-rot-axis 300
setp xyzacb_trsrn_kins.z-rot-axis 400" \
    "joints=6 jnt=10,20,30,15,25,35 orient=5,4 posejoint=4 tool=4,3,50" 1
