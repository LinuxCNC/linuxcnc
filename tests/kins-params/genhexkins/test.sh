#!/bin/bash
set -e
. ../lib.sh

# parallel machines, from a pose the forward can be seeded with
run "genhexkins" "setp genhexkins.screw-lead 0" "joints=6 frompose=1 pose=2,3,20,0,5,-7"
run "genhexkins" "setp genhexkins.screw-lead 5
setp genhexkins.base-n.0.x 0.707107
setp genhexkins.base-n.0.y 0.0
setp genhexkins.base-n.0.z 0.707107
setp genhexkins.base-n.1.x 0.0
setp genhexkins.base-n.1.y -0.707107
setp genhexkins.base-n.1.z 0.707107
setp genhexkins.base-n.2.x -0.707107
setp genhexkins.base-n.2.y 0.0
setp genhexkins.base-n.2.z 0.707107
setp genhexkins.base-n.3.x -0.707107
setp genhexkins.base-n.3.y 0.0
setp genhexkins.base-n.3.z 0.707107
setp genhexkins.base-n.4.x 0.0
setp genhexkins.base-n.4.y 0.707107
setp genhexkins.base-n.4.z 0.707107
setp genhexkins.base-n.5.x 0.707107
setp genhexkins.base-n.5.y 0.0
setp genhexkins.base-n.5.z 0.707107
setp genhexkins.platform-n.0.x -1.0
setp genhexkins.platform-n.0.y 0.0
setp genhexkins.platform-n.0.z 0.0
setp genhexkins.platform-n.1.x 0.866025
setp genhexkins.platform-n.1.y 0.5
setp genhexkins.platform-n.1.z 0.0
setp genhexkins.platform-n.2.x 0.866025
setp genhexkins.platform-n.2.y 0.5
setp genhexkins.platform-n.2.z 0.0
setp genhexkins.platform-n.3.x 0.866025
setp genhexkins.platform-n.3.y -0.5
setp genhexkins.platform-n.3.z 0.0
setp genhexkins.platform-n.4.x 0.866025
setp genhexkins.platform-n.4.y -0.5
setp genhexkins.platform-n.4.z 0.0
setp genhexkins.platform-n.5.x -1.0
setp genhexkins.platform-n.5.y 0.0
setp genhexkins.platform-n.5.z 0.0" "joints=6 frompose=1 pose=2,3,20,0,5,-7"
