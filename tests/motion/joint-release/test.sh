#!/bin/bash
set -e
linuxcnc -r gantry.ini
linuxcnc -r corexy.ini
linuxcnc -r trt.ini
