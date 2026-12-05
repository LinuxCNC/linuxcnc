#!/bin/bash
set -e
. ../lib.sh

# parallel machines, from a pose the forward can be seeded with
run "pentakins" "" "joints=5 frompose=1 pose=10,20,0,5,-7"
