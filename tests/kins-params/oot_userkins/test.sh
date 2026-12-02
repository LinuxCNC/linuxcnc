#!/bin/bash
set -e
. ../lib.sh

# the template the way a module built out of tree is: renamed,
# compiled by halcompile on its own, and loaded behind the core
# that supplies the shared code.  The in-tree userkins links that
# code in, so only this build goes through kins_single_core.
sed 's/userkins/oot_userkins/g' "$EMC2_HOME/src/hal/components/userkins.comp" > oot_userkins.comp
halcompile --install oot_userkins.comp >/dev/null
rm -f oot_userkins.comp

# identity, a gantry included
CORE=kins_single_core run "oot_userkins" "" "joints=3 jnt=10,20,30"
