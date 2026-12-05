#!/bin/bash
set -e
. ../lib.sh

# a table and a head, two primaries: one rotary turns the tool, so no
# pair, and that one names the pose
run "xyzbc-trt-kins coordinates=XYZBC" \
    "setp xyzbc-trt-kins.conventional-directions 1
setp xyzbc-trt-kins.x-offset 3
setp xyzbc-trt-kins.z-offset 11
setp xyzbc-trt-kins.tool-offset 7
setp xyzbc-trt-kins.x-rot-point 1
setp xyzbc-trt-kins.y-rot-point 2
setp xyzbc-trt-kins.z-rot-point 5" \
    "joints=5 jnt=10,20,30,15,25 orient=- posejoint=3"

# a tool offset across the tool, a tool held off the spindle axis: its X
# and Y turn with the tool frame the module reports, the same in realtime
# and outside it
run "xyzbc-trt-kins coordinates=XYZBC" \
    "setp xyzbc-trt-kins.conventional-directions 1
setp xyzbc-trt-kins.x-offset 3
setp xyzbc-trt-kins.z-offset 11
setp xyzbc-trt-kins.x-rot-point 1
setp xyzbc-trt-kins.y-rot-point 2
setp xyzbc-trt-kins.z-rot-point 5" \
    "joints=5 jnt=10,20,30,15,25 orient=- posejoint=3 tool=4,3,7"
