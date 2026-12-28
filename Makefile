# Dreamcast:  source environ.sh, then   make [ROM=Mario] [ROM_FRAMES=n]
#             make cdi: build/gba-dc.cdi, a disc with what is in disc/roms and disc/bios
#             make previews: pictures of the games for the menu; make cdi does it too
# This PC:    make pc | stats | jitcheck | pvrcheck

BUILD := build

all: $(BUILD)/gba.elf

# ---- Dreamcast ----

SRC := $(wildcard src/core/*.c src/dc/*.c src/jit/*.c)
OBJ := $(SRC:%.c=$(BUILD)/%.o)

# No LTO: it reorders code between builds, and where code lands changes its speed
NOT_OURS := -O3 -flto% -ffat-lto-objects
CFLAGS   := $(filter-out $(NOT_OURS),$(KOS_CFLAGS)) -O2 -std=gnu11 -Wextra -fno-strict-aliasing -Isrc
LDFLAGS  := $(filter-out $(NOT_OURS),$(KOS_LDFLAGS)) -Wl,-Map,$(BUILD)/gba.map

# Which game to load, and how much RAM it may use: rebuilt when either changes
OPTIONS := $(if $(ROM),-DROM_NAME='"$(ROM)"') $(if $(ROM_FRAMES),-DROM_FRAMES=$(ROM_FRAMES))
USES_OPTIONS := $(BUILD)/src/dc/main.o $(BUILD)/src/dc/rom.o
$(USES_OPTIONS): CFLAGS += $(OPTIONS)
$(USES_OPTIONS): $(BUILD)/options

$(BUILD)/options: FORCE
	@mkdir -p $(@D)
	@echo '$(ROM) $(ROM_FRAMES)' | cmp -s - $@ || echo '$(ROM) $(ROM_FRAMES)' > $@

$(BUILD)/gba.elf: $(OBJ)
	$(KOS_CC) $(LDFLAGS) $(KOS_START) -o $@ $(OBJ) -lz $(KOS_LIBS)

cdi: $(BUILD)/gba.elf previews
	mkdir -p $(BUILD)/tmp	# it copies the games first: /tmp may be too small
	TMPDIR=$(abspath $(BUILD))/tmp mkdcdisc -e $< -D disc -n GBA-dc -N -o $(BUILD)/gba-dc.cdi

$(BUILD)/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(KOS_CC) $(CFLAGS) -MMD -c $< -o $@

$(BUILD)/src/dc/ui.o: src/dc/ui.raw

-include $(OBJ:.o=.d)

# ---- PC ----

PC_SRC   := $(wildcard src/core/*.c src/pc/*.c)
PC_NEEDS := $(PC_SRC) $(wildcard src/*/*.h) Makefile
PC_CC    := gcc -O2 -g -std=gnu11 -Wall -Wextra -fno-strict-aliasing -Isrc
M32      := -m32 -msse2 -mfpmath=sse

pc:       $(BUILD)/gba-pc	# plays a game with scripted keys
stats:    $(BUILD)/gba-stats	# counts what it executes
jitcheck: $(BUILD)/gba-jit	# recompiler beside the interpreter
pvrcheck: $(BUILD)/gba-pvr	# PVR renderer beside the software one

$(BUILD)/gba-pc: $(PC_NEEDS)
	@mkdir -p $(@D)
	$(PC_CC) -o $@ $(PC_SRC) -lz -lm

$(BUILD)/gba-stats: $(PC_NEEDS)
	@mkdir -p $(@D)
	$(PC_CC) -DSTATS -DSTEP_HOOK -o $@ $(PC_SRC) -lz -lm

$(BUILD)/gba-jit: $(PC_NEEDS) src/jit/jit.c
	@mkdir -p $(@D)
	$(PC_CC) $(M32) -DJITCHECK -DSTEP_HOOK -o $@ $(PC_SRC) src/jit/jit.c -lz -lm

# Needs libpvr, a software PVR. Its KOS layer is GPL, so testing only
GPU_PVR   ?= ../DMS-Engine/host/third_party/gpu_pvr
PVR_OBJ   := $(patsubst %,$(BUILD)/gpu_pvr/%.o,kos_pvr.cpp kos_prim.c kos_mem_core.c \
	     libpvr/pvr.cpp libpvr/ta.cpp libpvr/core.cpp libpvr/texture.cpp) $(BUILD)/gpu_pvr/nogl.o
PVR_FLAGS := $(M32) -O2 -w -DGPU_PVR_VRAM_MB=8 -I$(GPU_PVR)

PVR_SRC := src/dc/ppu.c src/dc/ui.c

$(BUILD)/gba-pvr: $(PC_NEEDS) $(PVR_SRC) src/dc/ui.raw $(PVR_OBJ)
	$(PC_CC) $(M32) -DPVRCHECK -isystem $(GPU_PVR) -isystem $(GPU_PVR)/kos \
		-o $@ $(PC_SRC) $(PVR_SRC) $(PVR_OBJ) -lz -lm -lstdc++ -lpthread

$(BUILD)/gpu_pvr/nogl.o: src/pc/nogl.cpp
	@mkdir -p $(@D)
	g++ $(PVR_FLAGS) -std=c++17 -c $< -o $@

$(BUILD)/gpu_pvr/%.cpp.o: $(GPU_PVR)/%.cpp
	@mkdir -p $(@D)
	g++ $(PVR_FLAGS) -std=c++17 -c $< -o $@

$(BUILD)/gpu_pvr/%.c.o: $(GPU_PVR)/%.c
	@mkdir -p $(@D)
	gcc $(PVR_FLAGS) -I$(GPU_PVR)/kos -c $< -o $@

# The menu's pictures, of games that have none yet
previews: $(BUILD)/gba-pc
	find disc/roms $(BUILD)/pc -maxdepth 1 -iname '*.gba' -print0 | xargs -0 -r -P $(shell nproc) -I{} $< {} -p previews

clean:	# not build/pc, where the ROMs are
	rm -rf $(BUILD)/src $(BUILD)/gba.elf $(BUILD)/gba.map $(BUILD)/options

FORCE:
.PHONY: all cdi previews pc stats jitcheck pvrcheck clean FORCE
