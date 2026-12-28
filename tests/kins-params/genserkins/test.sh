#!/bin/bash
set -e
. ../lib.sh

# arms
run "genserkins" "" "joints=9 jnt=15,20,-35,10,70,20,0,0,0 orient=-"
run "genserkins" "setp genserkins.unrotate-3 1" "joints=9 jnt=15,20,-35,10,70,20,0,0,0 orient=-"
