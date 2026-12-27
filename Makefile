# source /opt/toolchains/dc/kos/environ.sh first
BUILD   := build
SRC     := $(wildcard src/core/*.c src/dc/*.c src/jit/*.c)
OBJ     := $(SRC:%.c=$(BUILD)/%.o)
# No LTO: it reorders code between builds, and code placement changes speed.
CFLAGS  := $(filter-out -O3 -flto% -ffat-lto-objects,$(KOS_CFLAGS)) -O2 -std=gnu11 -Wextra -fno-strict-aliasing -Isrc \
	$(if $(ROM_FRAMES),-DROM_FRAMES=$(ROM_FRAMES)) $(if $(ROM),-DROM_NAME='"$(ROM)"')
LDFLAGS := $(filter-out -O3 -flto% -ffat-lto-objects,$(KOS_LDFLAGS)) -Wl,-Map,$(BUILD)/gba.map

$(BUILD)/gba.elf: $(OBJ)
	$(KOS_CC) $(LDFLAGS) $(KOS_START) -o $@ $(OBJ) $(KOS_LIBS)

$(BUILD)/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(KOS_CC) $(CFLAGS) -MMD -c $< -o $@

clean:
	rm -rf $(BUILD)/src $(BUILD)/gba.elf $(BUILD)/gba.map  # not build/pc

-include $(OBJ:.o=.d)
.PHONY: clean

# The same core on this PC, for testing: make pc
PCSRC := $(wildcard src/core/*.c src/pc/*.c)
pc: $(BUILD)/gba-pc
$(BUILD)/gba-pc: $(PCSRC) src/core/gba.h Makefile
	@mkdir -p $(BUILD)
	gcc -O2 -g -std=gnu11 -Wall -Wextra -fno-strict-aliasing -Isrc -o $@ $(PCSRC) -lz -lm
# What a game executes, frame by frame
stats: $(BUILD)/gba-stats
$(BUILD)/gba-stats: $(PCSRC) src/core/gba.h Makefile
	@mkdir -p $(BUILD)
	gcc -DSTATS -DSTEP_HOOK -O2 -g -std=gnu11 -Wall -Wextra -fno-strict-aliasing -Isrc -o $@ $(PCSRC) -lz -lm
# The recompiler's SH-4 code, interpreted, beside the plain interpreter
jitcheck: $(BUILD)/gba-jit
$(BUILD)/gba-jit: $(PCSRC) src/jit/jit.c src/jit/jit.h src/jit/sh4.h src/pc/sh4run.h src/core/gba.h Makefile
	@mkdir -p $(BUILD)
	gcc -m32 -msse2 -mfpmath=sse -DJITCHECK -DSTEP_HOOK -O2 -g -std=gnu11 -Wall -Wextra -fno-strict-aliasing -Isrc \
	  -o $@ $(PCSRC) src/jit/jit.c -lz -lm
# The PVR renderer on libpvr, a software PVR, checked against the software renderer.
# 32-bit: PVR addresses are host pointers. Not part of any build we ship (kos_pvr.cpp is GPL).
GPU_PVR ?= /home/bruce/Downloads/DMS-Engine/host/third_party/gpu_pvr
PVRLIB  := $(patsubst %,$(BUILD)/gpu_pvr/%.o,kos_pvr.cpp libpvr/pvr.cpp libpvr/ta.cpp libpvr/core.cpp \
	     libpvr/texture.cpp kos_prim.c kos_mem_core.c) $(BUILD)/gpu_pvr/nogl.o
PVRSRC  := $(PCSRC) src/dc/ppu.c
pvrcheck: $(BUILD)/gba-pvr
$(BUILD)/gba-pvr: $(PVRSRC) src/core/gba.h src/dc/ppu.h $(PVRLIB) Makefile
	gcc -m32 -msse2 -mfpmath=sse -DPVRCHECK -O2 -g -std=gnu11 -Wall -Wextra -fno-strict-aliasing -Isrc \
	  -isystem $(GPU_PVR) -isystem $(GPU_PVR)/kos -o $@ $(PVRSRC) $(PVRLIB) -lz -lm -lstdc++ -lpthread
$(BUILD)/gpu_pvr/nogl.o: src/pc/nogl.cpp
	@mkdir -p $(@D)
	g++ -m32 -std=c++17 -O2 -msse2 -mfpmath=sse -w -I$(GPU_PVR) -c $< -o $@
$(BUILD)/gpu_pvr/%.cpp.o: $(GPU_PVR)/%.cpp
	@mkdir -p $(@D)
	g++ -m32 -std=c++17 -O2 -msse2 -mfpmath=sse -w -DGPU_PVR_VRAM_MB=8 -I$(GPU_PVR) -c $< -o $@
$(BUILD)/gpu_pvr/%.c.o: $(GPU_PVR)/%.c
	@mkdir -p $(@D)
	gcc -m32 -O2 -msse2 -mfpmath=sse -w -DGPU_PVR_VRAM_MB=8 -I$(GPU_PVR) -I$(GPU_PVR)/kos -c $< -o $@
.PHONY: pc stats jitcheck pvrcheck
