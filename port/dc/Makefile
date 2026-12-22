# Radiant Historia for Dreamcast (KallistiOS). Run from the repository root inside the
# toolchain container: port/dc/dc.ps1 (Windows) or port/dc/dc.sh. See docs/build_dreamcast.md.
#
#   make -f port/dc/Makefile           build/dc/rh-dc.elf
#   make -f port/dc/Makefile cdi       build/dc/rh-dc.cdi (the ELF and baserom.nds)
#   make -f port/dc/Makefile size      section sizes of the ELF
#   make -f port/dc/Makefile clean
#
# RHDC_ARGS="--run-frames 600 --shot s --shot-every 60" puts rhdc_args.txt on the disc, with
# more rh_pc options; NAME=VALUE words are environment variables. RHDC_FILES="a b" adds files
# to the disc root.
#
# Needs the ROM at baserom.nds (or ROM=...). The game's code is translated here from the ROM
# and game_data/, with python3.

ROM       ?= baserom.nds
BUILD     := build/dc
RECOMP    := $(BUILD)/recomp
OBJ       := $(BUILD)/obj
TARGET    := $(BUILD)/rh-dc.elf
CDI       := $(BUILD)/rh-dc.cdi
DISC      := $(BUILD)/disc
# The disc's picture in a menu such as GDMENU or openMenu: if this PNG exists,
# tools/make_gdtex.py makes 0GDTEX.PVR from it (512x512, or resampled to that). The repository
# does not include one.
COVER     ?= cover.png
COVER_PVR := $(if $(wildcard $(COVER)),$(DISC)/0GDTEX.PVR)
# The host code for the game's G3D render path.
G3D_SRC   ?= port/rt/g3d_interp.c
# Functions to translate, recorded with rh_pc (RH_COVERAGE). The rest of the code is
# interpreted. COVERAGE= (empty) translates everything.
COVERAGE  ?= port/dc/coverage.txt

RT_SRC := port/rt/main.c port/rt/interp.c port/rt/cpu.c port/rt/bus.c port/rt/io.c port/rt/sched.c \
          port/rt/boot.c port/rt/hle.c port/rt/natives_lib.c port/rt/natives_game.c $(G3D_SRC) \
          port/rt/tv.c $(wildcard port/tv/*.c) port/rt/savestate.c port/rt/xbox_buttons.c \
          port/hw/state.c port/hw/vram.c port/hw/gpu2d.c port/hw/sound.c port/hw/spi.c port/hw/rtc.c \
          port/hw/backup.c port/hw/gpu3d.c port/hw/parallel.c \
          port/core/compositor.c port/core/databin.c port/core/util.c port/core/port.c \
          port/core/nitro_fs.c port/core/nitro_input.c port/core/nitro_os.c \
          port/dc/dc_main.c port/dc/dc_platform.c port/dc/pvr_gpu.c port/dc/dc_sample.c port/dc/dc_mmu.c \
          port/dc/dc_flip.c port/dc/dc_hud.c port/dc/dc_testcard.c port/dc/dc_menu.c port/dc/dc_vmu.c

INCLUDES := -Iport/rt -Iport/hw -Iport/include
# - RT_SMALL: one out-of-line copy of the memory accessors
# - RT_ROM_STREAM, RT_STATE_STREAM: read the ROM and save states from the disc
# - HW_TV_MAX_SCALE, GPU3D_VTX_MAX, RT_TV_MEM_SIZE: smaller buffers
# - HW_GPU_EXTERNAL: draw with the PowerVR. RT_DEFINES=-UHW_GPU_EXTERNAL for the software renderers.
# - RT_SLICE: cycles per CPU turn (128 on PC; switching is slow here)
# - RT_AUDIO_QUEUE: about two of the AICA's 1024-sample reads
# - SND_LAT_*: the mixer ring's target level, range and averaging, in samples
# - RT_AUDIO_MIXER_MAX: drop the oldest samples past this
#
# RT_DEFINES=-DGPU3D_QUAD_CHECK checks the sprite quads' fast path against the normal one.
#
# RT_DIRECT=1: map the DS's RAM with the MMU (dc_mmu.c; docs/dreamcast.md, "Memory").
RT_DIRECT ?= 1
ifeq ($(RT_DIRECT),1)
DIRECT_DEFINES := -DRT_MMU -DRT_DIRECT9
RECOMP_ARGS := --direct game_data/io_sites.txt
RECOMP_ALIAS := -fstrict-aliasing
endif
DEFINES  := -DRT_SMALL -DRT_ROM_STREAM -DRT_STATE_STREAM -DHW_TV_MAX_SCALE=1 -DGPU3D_VTX_MAX=6144 -DRT_TV_MEM_SIZE=0x2000 -DRT_ROM_BLOCKS=16 -DHW_GPU_EXTERNAL -DRT_SLICE=2048 -DRT_GOVERNOR -DRT_AUDIO_QUEUE=2200 -DSND_LAT_TARGET=768 -DSND_LAT_SPAN=1024 -DSND_LAT_SMOOTH=16384 -DRT_AUDIO_MIXER_MAX=3072 $(DIRECT_DEFINES) $(RT_DEFINES)
# An image trimmed to its data, as a translation's patcher makes (rt/io.c). Never the USA dump.
TRIMMED := $(shell python3 -c "import os;n=os.path.getsize('$(ROM)') if os.path.exists('$(ROM)') else 0;print('-DRT_ROM_TRIMMED' if n and (n & (n - 1)) else '')")
ifneq ($(TRIMMED),)
DEFINES  += $(TRIMMED)
endif
# Another image's own read-ahead table, named after its code (tools/dc_romnext.py --map, --code).
ROM_CODE := $(shell python3 tools/dc_romnext.py --code $(ROM) 2>/dev/null)
# The tv layer's code for the art of an image in game_data/variants.txt.
ifneq ($(ROM_CODE),)
ifneq ($(shell grep -s '^code $(ROM_CODE)' game_data/variants.txt),)
DEFINES  += -DRT_ROM_PATCHED
endif
endif
ROM_NEXT := $(wildcard port/rt/rom_next_$(ROM_CODE).h)
ifneq ($(ROM_NEXT),)
DEFINES  += -DRT_ROM_NEXT_FILE=\"$(notdir $(ROM_NEXT))\"
else ifneq ($(TRIMMED),)
$(warning no read-ahead table for this image (port/rt/rom_next_$(ROM_CODE).h): the disc loads \
slower than it could. tools/dc_romnext.py --map writes one.)
endif
# XBOX_BUTTONS=1: camp (X) on Y and the sword (Y) on X, relabelled to match. 0: the DS's labels.
XBOX_BUTTONS ?= 1
# BOOT_MENU=1: both triggers at boot open the video mode menu, unless there is an rhdc_args.txt.
# 0: buttons held at boot pick a scene, the readout or the test card (dc_main.c).
BOOT_MENU ?= 1
ifeq ($(BOOT_MENU),1)
DEFINES  += -DDC_BOOT_MENU
endif
ifeq ($(XBOX_BUTTONS),1)
DEFINES  += -DPORT_XBOX_BUTTONS
endif
# Guest memory is read through casts of every width, hence -fno-strict-aliasing. KOS builds
# with -fno-builtin, which would turn every small memcpy into a call.
COMMON   := $(INCLUDES) $(DEFINES) -fno-strict-aliasing -fwrapv -fbuiltin -fno-math-errno
# Built for size because of the 8 KB instruction cache, except loop-heavy files (RT_FAST_SRC).
RT_OPT        ?= -Os
RT_FAST_OPT   ?= -O2
RT_FAST_SRC   ?= port/hw/sound.c port/dc/pvr_gpu.c port/hw/gpu2d.c
CFLAGS_RT      = $(COMMON) $(if $(filter $<,$(RT_FAST_SRC)),$(RT_FAST_OPT),$(RT_OPT)) -std=gnu99 -Wall -Wno-unused-parameter -Wno-unused-function
RECOMP_OPT    ?= -Os
CFLAGS_RECOMP := $(COMMON) $(RECOMP_ALIAS) $(RECOMP_OPT) -w

.PHONY: all recomp elf cdi size clean FORCE

all: recomp
	@$(MAKE) --no-print-directory -f port/dc/Makefile elf

recomp: $(RECOMP)/sources.txt

# The options of the last build. The stamp is rewritten when one changes, here or on the
# command line, and the translation and all objects are then rebuilt.
FLAGS_STAMP := $(BUILD)/flags.txt
FLAGS_NOW   := $(CFLAGS_RECOMP) | $(RT_OPT) $(RT_FAST_OPT) $(RT_FAST_SRC) | $(RECOMP_ARGS) | $(COVERAGE) | $(G3D_SRC)
$(FLAGS_STAMP): FORCE
	@mkdir -p $(dir $@)
	@echo '$(FLAGS_NOW)' | cmp -s - $@ || echo '$(FLAGS_NOW)' > $@

$(RECOMP)/sources.txt: tools/recomp/recomp.py tools/recomp/armgen.py $(COVERAGE) $(wildcard game_data/*) $(ROM) $(FLAGS_STAMP)
	@mkdir -p $(RECOMP)
	python3 tools/recomp/recomp.py --rom $(ROM) --out $(RECOMP) $(RECOMP_ARGS) $(if $(COVERAGE),--only $(COVERAGE))

# Evaluated by the `elf` sub-make, once the translation exists.
RECOMP_SRC := $(addprefix $(RECOMP)/,$(shell cat $(RECOMP)/sources.txt 2> /dev/null))
RECOMP_OBJ := $(patsubst $(RECOMP)/%.c,$(OBJ)/recomp/%.o,$(RECOMP_SRC))
# The runtime's objects in link order, with the performance critical ones first, so that
# changes to the others do not move them in the instruction cache.
RT_FIRST   := port/hw/gpu3d.c $(G3D_SRC) port/rt/bus.c port/rt/io.c port/rt/sched.c port/rt/cpu.c \
              port/rt/natives_lib.c port/rt/natives_game.c port/hw/sound.c port/dc/pvr_gpu.c \
              port/hw/gpu2d.c port/hw/vram.c port/rt/interp.c port/rt/hle.c
RT_OBJ     := $(patsubst %.c,$(OBJ)/%.o,$(RT_FIRST) $(filter-out $(RT_FIRST),$(RT_SRC)))
# Code order: start code, coverage list, other translated code, runtime. RH_RT_PAD places the
# runtime in the 8 KB instruction cache. Found by trial with bench.sh; try other values if the
# runtime grows.
RT_PAD_9d32860dfee0574a := 5024# Spanish (Tales-Tra 1.1)
RH_RT_PAD  ?= $(or $(RT_PAD_$(ROM_CODE)),3488)
RT_PAD_STAMP := $(BUILD)/rt_pad.$(RH_RT_PAD).stamp
$(RT_PAD_STAMP):
	@mkdir -p $(dir $@)
	@rm -f $(BUILD)/rt_pad.*.stamp
	@touch $@
RT_DEPS    := $(wildcard port/rt/*.h port/hw/*.h port/include/port/*.h port/dc/*.h port/include/*.h port/tv/*.h)

elf: $(TARGET)

# KallistiOS's linker script with the hot code (RT_HOT) and the data each on a 16 KB boundary. The
# sprite quad code fills gaps in the hot section (see .sub0 in rh-dc.map):
#   0x0000-0x0AA0  scheduler, bus
#   0x0B60-0x0E40  ARM9 accessors
#   0x0E40-0x12A4  ARM7 accessors, run_cpu
#   0x1CFC-        geometry engine port writes
# Revise the offsets (.sub2.a 0, .sub2.b 0xE40, .sub2.c 0x1CFC) if that layout changes.
SUB0_ORDER := *cpu.o(.sub0*) *bus.o(.sub0*) *io.o(.sub0*) *sched.o(.sub0*) *sound.o(.sub0*) *gpu3d.o(.sub0*)
LDSCRIPT := $(BUILD)/rh-dc.ld
$(LDSCRIPT): $(patsubst -T%,%,$(KOS_LD_SCRIPT)) $(RT_PAD_STAMP) port/dc/Makefile
	@mkdir -p $(dir $@)
	sed -e 's/^    \*(\.text \.stub \.text\.\* \(.*\))$$/    *crt1.o(.text .text.*) *crtbegin.o(.text .text.*) *recomp\/r[79]_*.o(.text .text.*) . = ALIGN(8192); *recomp\/*.o(.text .text.*) . = ALIGN(8192) + $(RH_RT_PAD); *(.text .stub .text.* \1)/' -e 's/\.sub0 : ALIGN(8192)/.sub0 : ALIGN(16384)/' -e 's/^  \. = ALIGN(128) + (\. & (128 - 1));/  . = ALIGN(16384);/' \
	    -e 's/^    \*(\.sub0\*)$$/    $(SUB0_ORDER) *(.sub0*)/' \
	    -e 's/^    \*(\.sub2\*)$$/    *(.sub2.a) . = 0xE40; *(.sub2.b) . = 0x1CFC; *(.sub2.c) *(.sub2*)/' $< > $@
	@grep -q '\.sub0 : ALIGN(16384)' $@ && grep -q 'cpu\.o(\.sub0\*)' $@ && grep -q '^  \. = ALIGN(16384);' $@ && grep -q 'sub2\.b' $@ && grep -q 'recomp/r.79._\*\.o(' $@ || { echo "error: $< is not laid out as expected"; rm -f $@; exit 1; }

# The translated code is linked first, so that a change of the runtime's size does not move it
# in the instruction cache.
$(TARGET): $(RECOMP_OBJ) $(RT_OBJ) $(LDSCRIPT)
	KOS_LDFLAGS="$(subst $(KOS_LD_SCRIPT),-T$(LDSCRIPT),$(KOS_LDFLAGS))" kos-cc -o $@ $(filter %.o,$^) -lm -Wl,-Map,$(BUILD)/rh-dc.map
	@sh-elf-size $@
	@sh-elf-size -A $@ | awk '$$1 == ".sub0" { print "hot section (RT_HOT): " $$2 " of 8192 bytes"; if ($$2 > 8192) { print "error: the hot section is larger than the instruction cache"; exit 1 } }' || { rm -f $@; exit 1; }
	@sh-elf-size -A $@ | awk '$$1 == ".sub1" { print "hot data (RT_HOTDATA): " $$2 " of 8192 bytes"; if ($$2 > 8192) { print "error: the hot data would share operand cache lines with the hot code"; exit 1 } }' || { rm -f $@; exit 1; }

$(OBJ)/recomp/%.o: $(RECOMP)/%.c port/rt/rt.h port/hw/hw.h $(wildcard $(RECOMP)/*.h) $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	kos-cc $(CFLAGS_RECOMP) -c $< -o $@

$(OBJ)/port/rt/main.o: port/rt/main.c $(RT_DEPS) $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	kos-cc $(CFLAGS_RT) -Dmain=rh_main -c $< -o $@

$(OBJ)/%.o: %.c $(RT_DEPS) $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	kos-cc $(CFLAGS_RT) $(if $(filter %/dc_flip.c,$<),-I$(KOS_BASE)) -c $< -o $@

# A self-booting disc with the game on it, for your own use only. -N skips the padding.
RHDC_ARGS  ?=
RHDC_FILES ?=
# Save states of rh_pc to put on the disc, for RH_SCENE=N (docs/dreamcast.md, "Measuring")
SCENES     ?=

cdi: all
	@$(MAKE) --no-print-directory -f port/dc/Makefile $(CDI)

$(DISC)/0GDTEX.PVR: $(COVER) tools/make_gdtex.py
	@mkdir -p $(DISC)
	python3 tools/make_gdtex.py $< $@

$(CDI): $(TARGET) $(ROM) $(COVER_PVR) FORCE
	@mkdir -p $(DISC)
	cmp -s $(ROM) $(DISC)/baserom.nds || cp $(ROM) $(DISC)/baserom.nds
	rm -f $(DISC)/rhdc_args.txt
	$(if $(strip $(RHDC_ARGS)),echo '$(RHDC_ARGS)' > $(DISC)/rhdc_args.txt)
	mkdcdisc -e $(TARGET) -f $(DISC)/baserom.nds $(if $(strip $(RHDC_ARGS)),-f $(DISC)/rhdc_args.txt) \
		$(addprefix -f ,$(RHDC_FILES) $(SCENES) $(COVER_PVR)) -n "RADIANT HISTORIA" -a "radiant-historia-recomp" -s "RH-DC" \
		-N -o $@ --allow-overwrite

$(ROM):
	@echo "Put your Radiant Historia (USA) ROM at $(ROM)." && false

FORCE:

size: $(TARGET)
	sh-elf-size -A $(TARGET) | grep -E '^\.(text|rodata|data|bss)|Total'

clean:
	rm -rf $(OBJ) $(TARGET) $(CDI) $(RECOMP)
