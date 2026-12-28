#!/bin/bash
set -e
. ../lib.sh

# identity, a gantry included
run "millturn" "" "joints=4 jnt=10,20,30,40 orient=-"
run "millturn" "" "joints=4 jnt=10,20,30,40" 1
