#!/bin/bash
set -e

halcompile --install hexfwdcheck.c >/dev/null

# all run, so a failure in one does not hide the others
status=0
halrun -f hexfwdcheck.hal || status=1
halrun -f hexfwdcheck-screw.hal || status=1
# genhexkins writes its message to stderr; checkresult reads stdout
echo "=== lead, no axes"
halrun -f hexfwdcheck-noaxes.hal 2>&1 || status=1
exit $status
