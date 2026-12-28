#!/bin/bash
set -e
. ../lib.sh

# identity, a gantry included
run "trivkins coordinates=XYZ" "" "joints=3 jnt=10,20,30 orient=-"
run "trivkins coordinates=XYZY kinstype=BOTH" "" "joints=4 jnt=10,20,30,20 orient=-"
run "trivkins coordinates=XYZABCUVW" "" "joints=9 orient=-"
