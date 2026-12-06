#!/bin/bash
set -e
. ../lib.sh

# arms
run "pumakins" "setp pumakins.D6 50" "joints=6 jnt=15,20,-35,10,70,20 orient=-"
