#!/bin/bash
cp test.var.template test.var
trap 'rm -f test.var test.var.bak' EXIT
rs274 -g -v test.var test.ngc | awk '/MESSAGE/ {$1=""; print}'
exit "${PIPESTATUS[0]}"
