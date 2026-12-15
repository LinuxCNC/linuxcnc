#!/bin/bash
set -e
. ../lib.sh

# parallel machines, from a pose the forward can be seeded with
run "rotarydeltakins" "" "joints=9 frompose=1 pose=0,0,-12"
