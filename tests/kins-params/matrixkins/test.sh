#!/bin/bash
set -e
. ../lib.sh

# linear maps and one rotation
run "matrixkins" \
    "setp matrixkins.C_xy 0.02
setp matrixkins.C_xz -0.01
setp matrixkins.C_yx 0.03
setp matrixkins.C_yz 0.015
setp matrixkins.C_zx -0.02
setp matrixkins.C_zy 0.01
setp matrixkins.C_zz 1.001" \
    "joints=9"
