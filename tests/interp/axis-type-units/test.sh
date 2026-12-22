#!/bin/bash
rs274 -g -i test.ini -t test.tbl test.ngc | awk '/MESSAGE/ {$1=""; print}'
exit "${PIPESTATUS[0]}"
