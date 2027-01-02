#!/bin/bash
for _ in $(seq 16); do echo 1.5; done > position.txt
if linuxcnc -r test.ini; then
    echo "linuxcnc did not report a failure"
    exit 1
fi
if [ "$(sort -u position.txt)" != 1.5 ]; then
    echo "POSITION_FILE was changed"
    exit 1
fi
