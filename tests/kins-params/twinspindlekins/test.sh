#!/bin/bash
set -e
. ../lib.sh

# a table and a head, two primaries: one rotary turns the tool, so no
# pair, and that one names the pose
run "twinspindlekins coordinates=XYZBCW" \
    "setp twinspindlekins.pivot-length 120
setp twinspindlekins.tool-length 30
setp twinspindlekins.spindle-distance 400" \
    "joints=6 jnt=10,20,30,15,25,35 orient=- posejoint=3"
run "twinspindlekins coordinates=XYZBCW" \
    "setp twinspindlekins.pivot-length 120
setp twinspindlekins.tool-length 30
setp twinspindlekins.spindle-distance 400" \
    "joints=6 jnt=10,20,30,15,25,35 orient=- posejoint=3" 1

# a tool offset across the tool, a tool held off the spindle axis: its X
# and Y turn with the tool frame the module reports, the same in realtime
# and outside it
run "twinspindlekins coordinates=XYZBCW" \
    "setp twinspindlekins.pivot-length 120
setp twinspindlekins.spindle-distance 400" \
    "joints=6 jnt=10,20,30,15,25,35 orient=- posejoint=3 tool=4,3,30"
run "twinspindlekins coordinates=XYZBCW" \
    "setp twinspindlekins.pivot-length 120
setp twinspindlekins.spindle-distance 400" \
    "joints=6 jnt=10,20,30,15,25,35 orient=- posejoint=3 tool=4,3,30" 1
