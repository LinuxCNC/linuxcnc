#!/bin/bash
set -e
. ../lib.sh

# parallel machines, from a pose the forward can be seeded with
run "tripodkins" \
    "setp tripodkins.Bx 2
setp tripodkins.Cx 1
setp tripodkins.Cy 2" \
    "joints=3 frompose=1 pose=1,1,2"
