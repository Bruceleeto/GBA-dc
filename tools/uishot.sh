#!/bin/sh
# The menu as the PC draws it: build/ui.png. Needs: make pvrcheck, and a .gfx saved on the console
cd "$(dirname "$0")/.." || exit 1
g=${1:-$(ls build/pc/shot*.gfx | tail -1)}
i=0
for a in "- 1 0" "- 1 1" "$g 1 0" "$g 0.5 0"; do
	i=$((i + 1))
	# shellcheck disable=SC2086
	set -- $a
	build/gba-pvr --ui "$1" build/ui-$i.ppm "$2" "$3" &
done
wait
montage build/ui-[1-4].ppm -tile 2x -geometry +6+6 build/ui.png
