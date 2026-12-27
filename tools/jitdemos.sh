#!/bin/sh
# krom's demos and the test suite, recompiler against interpreter: hand-written ARM.
# Usage: jitdemos.sh [frames]
cd "$(dirname "$0")/.." || exit 1
n=${1:-60}
export n
{ find docs/GBA-master -name '*.gba'; echo roms/tests/suite.gba; } | tr '\n' '\0' | xargs -0 -P 4 -I{} sh -c '
	o=$(timeout 60 build/gba-jit "$1" -n $n -s 0 2>/dev/null); r=$?
	case $o in *"frames the same"*) echo same;; *) echo "$(basename "$1") ($r): $(echo "$o" | grep -v "^Game\|^===" | head -4 | tr "\n" "|")";; esac' _ {} |
	sort | uniq -c | sort -rn
