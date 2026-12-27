#!/bin/bash
set -e

cp -f ../simpockets.tbl.original simpockets.tbl
rm -f sim.var*

linuxcnc -r m61-test.ini

# restart EXPECTED... [MDI...], see restart-ui.py
restart() {
    sed -e "s|^DISPLAY = .*|DISPLAY = ./restart-ui.py $*|" \
        -e "s|^\[RS274NGC\]|&\nRS274NGC_STARTUP_CODE = $startup|" m61-test.ini > restart.ini
    linuxcnc -r restart.ini
}
startup=G90
restart 10 3 430          # tool and G43 are back
startup=G49
restart 10 0 490          # the startup code has the last word
startup=G90
restart 10 0 490 m61q0    # G49 stays G49
restart 0 0 490           # and no tool stays no tool
