#!/bin/bash
set -e
. ../lib.sh

# identity, a gantry included; built as halcompile builds it, the
# template runs behind the core that supplies the shared code
CORE=kins_single_core run "userkins" "" "joints=3 jnt=10,20,30"
