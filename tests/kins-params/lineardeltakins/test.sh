#!/bin/bash
set -e
. ../lib.sh

# parallel machines, from a pose the forward can be seeded with
run "lineardeltakins" "" "joints=9 frompose=1 pose=20,30,-200"
