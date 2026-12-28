#!/bin/bash
set -e
. ../lib.sh

# the stock template: the in-tree build leaves out the shared code, as
# halcompile does, so it runs behind the core that supplies it
CORE=switchkins_core run "switchkinscomp" "" "joints=3 jnt=10,20,30 orient=-"
CORE=switchkins_core run "switchkinscomp" "" "joints=3 jnt=10,20,30" 1
