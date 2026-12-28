#!/bin/sh
# Both games through both renderers. Usage: pvrcheck.sh [outdir]
cd "$(dirname "$0")/.." || exit 1
o=$1; [ "$o" ] || { o=$(mktemp -d); trap 'rm -rf "$o"' EXIT; }
mkdir -p "$o"
timeout 50 build/gba-pvr "roms/Mario Kart - Super Circuit (Europe).gba" -n 3400 -o "$o/mk" \
  -k "700:START,1000:A,1200:A,1400:A,1600:A,1800:A,2000:A,2200:A,2400:A,2600:A*1900,3080:RIGHT*50,3300:RIGHT*60" \
  -s 100,300,500,700,900,1100,1300,1500,1700,1900,2100,2300,2500,2650,2750,2950,3050,3100,3200,3300,3400 > "$o/mk.log" 2>&1 &
timeout 50 build/gba-pvr "roms/Pokemon - FireRed Version (USA).gba" -n 3600 -o "$o/fr" \
  -k "600:START,900:START,1100:A,1300:A,1500:A,1700:A,1900:A,2100:A,2300:A,2500:A,2700:A,2900:A,3100:A" \
  -s 200,400,500,600,700,800,850,1000,1200,1600,2400,3000,3600 > "$o/fr.log" 2>&1 &
wait
echo "MARIO KART"; cat "$o/mk.log"; echo "FIRERED"; cat "$o/fr.log"
