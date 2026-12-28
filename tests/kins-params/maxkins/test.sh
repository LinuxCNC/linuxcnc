#!/bin/bash
set -e
. ../lib.sh

# tables and heads, offsets set so no term drops out
run "maxkins" \
    "setp maxkins.pivot-length 100" \
    "joints=9 jnt=10,20,30,0,15,25,7,0,3 orient=- posejoint=4"
