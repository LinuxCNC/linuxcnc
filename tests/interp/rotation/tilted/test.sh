#!/bin/bash
rs274 -g -t test.tbl test.ngc | awk '/MESSAGE/ {$1=""; print}'
exit "${PIPESTATUS[0]}"
