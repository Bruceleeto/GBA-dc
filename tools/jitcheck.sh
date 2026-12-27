#!/bin/sh
# The recompiler against the interpreter, on both games. Shows the SH-4 code where they part.
# Usage: jitcheck.sh [frames of Mario Kart] [frames of FireRed]
cd "$(dirname "$0")/.." || exit 1
o=$(mktemp -d); trap 'rm -rf "$o"' EXIT
run() {
	timeout 100 build/gba-jit "$2" -n "$3" -s "$3" -o "$o/$1" -k "$4" > "$o/$1.log" 2>&1 || {
		echo "stopped: $?"
		grep -q "differs after" "$o/$1.log" || JITDUMP=$o/$1.bin timeout 100 build/gba-jit "$2" -n "$3" -s "$3" -o "$o/$1" -k "$4" > /dev/null 2>&1
		[ -s "$o/$1.bin" ] && /opt/toolchains/dc/sh-elf/bin/sh-elf-objdump -D -b binary -m sh4 -EL "$o/$1.bin" | tail -n +8 | cut -c1-70 | head -${LINES_MAX:-90}
	} >> "$o/$1.log"
}
run mk "roms/Mario Kart - Super Circuit (Europe).gba" "${1:-3000}" "700:START,1000:A,1200:A,1400:A,1600:A,1800:A,2000:A,2200:A,2400:A,2600:A*1900" &
run fr "roms/Pokemon - FireRed Version (USA).gba" "${2:-2000}" "600:START,900:START,1100:A,1300:A,1500:A,1700:A,1900:A" &
wait
echo "MARIO KART"; cat "$o/mk.log"; echo "FIRERED"; cat "$o/fr.log"
