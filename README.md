# GBA-dc

A Game Boy Advance emulator for the Dreamcast, written from scratch around its SH-4 processor.
**Work in progress**, but many games already play at or near full speed.

- **A recompiler:** the GBA's code is turned into SH-4 code as the game runs.
- **Video on the PowerVR**, sharp at twice the size or stretched over the whole TV.
- **Sound on the AICA:** the sound chip does the mixing, not the processor.
- **Big games:** what doesn't fit in memory is read as it's needed.
- **Saves on a VMU**, one file a game.
- **No BIOS needed.** With one, games start with the GBA's own logo.

No games and no BIOS come with it.

## Make a disc

You need [KallistiOS](https://github.com/KallistiOS/KallistiOS) and
[mkdcdisc](https://gitlab.com/simulant/mkdcdisc).

1. Put your games in `disc/roms/`, as `.gba` files (not zipped).
2. If you want the logo, put your BIOS in `disc/bios/` as `gba_bios.bin`. This is optional.
3. With KallistiOS's `environ.sh` sourced:

```
make cdi
```

That makes `build/gba-dc.cdi`: burn it to a CD-R, or open it in an emulator.

## Buttons

| In a game | |
|---|---|
| A, B, d-pad or stick, Start, L, R | the same on the GBA |
| Y | Select |
| X | the menu |

| In the menu | |
|---|---|
| Up, down, left, right | choose a game |
| A | play, or resume |
| B or X | back to the game |
| Start | restart the game |
| Y | options: picture size, frame skip, GBA logo |
| L | the list of buttons |

## Saves

A game's save goes to a VMU about a second after the game makes it. Wait for "Saved" before switching off.
Most games need a few blocks, Pokemon many more.

## What doesn't work yet

- Some games slow down in busy places.
- Some effects: mosaic, sprites used as windows, a few kinds of blending.
- The clock in some Pokemon cartridges, the link cable, rumble and tilt.

## Building

`make` builds `build/gba.elf`. It looks for games in `/pc` and `/cd`, and in `roms/` in either.
The top of the `Makefile` lists the rest, such as the test programs for the PC.

## Thanks

To [KallistiOS](https://github.com/KallistiOS/KallistiOS),
[GBATEK](https://problemkaputt.de/gbatek.htm), the [mGBA test suite](https://github.com/mgba-emu/suite) and
[krom's demos](https://github.com/PeterLemon/GBA), and to bleemcast! and gpSP for ideas.

## Licence

MIT: see `LICENSE`.
