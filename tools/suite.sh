#!/bin/bash
# mGBA's test suite on the PC build, all sections at once. Usage: tools/suite.sh [-v]
cd "$(dirname "$0")/.." || exit 1
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
for i in $(seq 0 12); do
	keys=""
	for ((k = 0; k < i; k++)); do keys+="$((20 + k * 10)):DOWN,"; done
	timeout 55 build/gba-pc roms/tests/suite.gba -n 3000 -u END -k "$keys$((40 + i * 10)):A" -o "$out/s$i" > "$out/$(printf %02d "$i")" 2>&1 &
done
wait
for f in "$out"/[0-9][0-9]; do
	b=$(grep -a -m1 '^BEGIN' "$f"); e=$(grep -a -m1 '^END' "$f")
	printf '%-28s %s\n' "${b#BEGIN: }" "${e:-did not finish}"
	[ "$1" = -v ] && grep -a 'FAIL' "$f" | head -"${2:-15}"
done
