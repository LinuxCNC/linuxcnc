#!/bin/bash
set -e
rm -f sim.var sim.var.bak
linuxcnc -r test.ini
linuxcnc -r nopersist.ini
rm -f sim.var sim.var.bak
