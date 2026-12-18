SHELL := /bin/bash

BLOCKSDS ?= /opt/wonderful/thirdparty/blocksds/core
CC := arm-none-eabi-gcc
CXX := arm-none-eabi-g++
AR := arm-none-eabi-ar
NM := arm-none-eabi-nm
READELF := arm-none-eabi-readelf
DSLTOOL := dsltool
NDSTOOL := ndstool
PYTHON ?= python3
NPROC ?= $(shell nproc 2>/dev/null || echo 4)
BLOCKSDS_WRAP ?= ./tools/blocksds.sh

BUILD ?= build/nds
GEN := $(BUILD)/gen
SD_OVL := $(BUILD)/sd_card/mml1/ovl
NITROFS := $(BUILD)/nitrofs
TARGET_NDS := $(BUILD)/mml1_nds.nds

HAVE_ARM_GCC := $(shell command -v $(CC) 2>/dev/null)
HAVE_PYTHON3 := $(shell command -v $(PYTHON) 2>/dev/null)

NDS_INCLUDES := \
	-Isrc/nds/include \
	-isystem $(BLOCKSDS)/libs/libnds/include \
	-Iupstream/mml1/include \
	-Iupstream/mml1/src/pc/runtime \
	-Iupstream/mml1/src/pc/gpu \
	-Iupstream/mml1/src/pc/gte \
	-Iupstream/mml1/src/pc/cd \
	-Iupstream/mml1/src/pc/data \
	-Iupstream/mml1/src/pc/card \
	-Iupstream/mml1/src/pc/spu

EXTRA_CFLAGS ?=

NDS_CFLAGS := $(EXTRA_CFLAGS) \
	-mthumb -mcpu=arm946e-s+nofp -std=gnu17 -O2 \
	-ffunction-sections -fdata-sections \
	-D__NDS__ -DARM9 -D__BLOCKSDS__ \
	-DVERSION_PC -DNON_MATCHING -DVERSION_NDS \
	-funsigned-char -fno-strict-aliasing -fwrapv -fcommon \
	-specs=$(BLOCKSDS)/sys/crts/ds_arm9.specs \
	$(NDS_INCLUDES) \
	-Wall -Wextra -Wno-unused-parameter -Wno-sign-compare

NDS_ASFLAGS := \
	-mcpu=arm946e-s+nofp \
	-D__NDS__ -DARM9 \
	-specs=$(BLOCKSDS)/sys/crts/ds_arm9.specs

NDS_LDFLAGS := \
	-mthumb -mcpu=arm946e-s+nofp \
	-specs=$(BLOCKSDS)/sys/crts/ds_arm9.specs \
	-Wl,-T,src/nds/link/nds_arena.ld \
	-Wl,-T,$(GEN)/syms_all.ld \
	-L$(BLOCKSDS)/libs/libnds/lib -lnds9 -lm

DSL_LDFLAGS := \
	-mthumb -mcpu=arm946e-s+nofp -nostdlib \
	-specs=$(BLOCKSDS)/sys/crts/ds_arm9_dsl.specs \
	-Wl,--emit-relocs -Wl,--wrap=memcpy -Wl,--wrap=VSync -Wl,--wrap=pc_hook_idle -Wl,--wrap=ClearOTagR -Wl,--wrap=gpu_walk_ot -Wl,--wrap=pc_clock_lines -Wl,--wrap=LoadImage -Wl,--unresolved-symbols=ignore-all \
	-Wl,--nmagic -Wl,--target1-abs

.PHONY: all nds nds-nitrofs memreport host-test clean configure nds-stage1 nds-gen nds-stage2

all: nds

configure $(BUILD)/rules.mk: tools/configure_nds.py tools/dsl_fixups.py tools/nds_syms.py upstream/mml1/config/overlays.us.yaml
	@mkdir -p $(BUILD)
	$(PYTHON) tools/configure_nds.py --root . --out $(BUILD)/rules.mk

ifneq ($(wildcard $(BUILD)/rules.mk),)
include $(BUILD)/rules.mk
endif

NDS_EXTRA_CFLAGS :=
$(RT_OBJS): NDS_EXTRA_CFLAGS := -Isrc/nds/include/pc_compat

# Hot paths (GTE, GP0 decode, OT walk, texture cache) as ARM code: 64-bit multiplies inline, no Thumb helper calls.
NDS_MODE_CFLAGS :=
ARM_HOT_OBJS := $(BUILD)/obj/src/nds/gte_nds.o $(BUILD)/obj/src/nds/gpu_nds.o $(BUILD)/obj/src/nds/gpu_tex_nds.o \
	$(BUILD)/obj/upstream/mml1/src/pc/psyq/libgte.o $(BUILD)/obj/upstream/mml1/src/pc/gpu/gpu_classic.o \
	$(BUILD)/obj/upstream/mml1/src/pc/psyq/libgpu.o $(BUILD)/obj/src/nds/ps1ram_nds.o \
	$(BUILD)/obj/upstream/mml1/src/main/game_800203A8.o
$(ARM_HOT_OBJS): NDS_MODE_CFLAGS := -marm
# Cold game code (main executable, Thumb) built for size: frees heap on the 4 MB DS.
GAME_OS ?= 1
ifeq ($(GAME_OS),1)
$(filter-out $(ARM_HOT_OBJS),$(MAIN_OBJS)): NDS_MODE_CFLAGS := -Os
endif
INLINE_PS1PTR ?= 0
NATIVE_MAP ?= 1
# game sources: small fixed-size memcpy as word copies (src/nds/include/nds_game_prelude.h)
$(MAIN_OBJS) $(ALL_OVL_OBJS): NDS_EXTRA_CFLAGS := -include src/nds/include/nds_game_prelude.h $(if $(filter 1,$(INLINE_PS1PTR)),-DNDS_INLINE_PS1PTR) $(if $(filter 1,$(NATIVE_MAP)),-DNDS_NATIVE_MAP)
$(MAIN_OBJS) $(ALL_OVL_OBJS): src/nds/include/nds_game_prelude.h
# the hottest game file only: PS1 pointer translation inline (+code, but far fewer calls)
INLINE_PS1PTR_HOT ?= 1
ifeq ($(INLINE_PS1PTR_HOT),1)
$(BUILD)/obj/upstream/mml1/src/main/game_800203A8.o: NDS_EXTRA_CFLAGS += -DNDS_INLINE_PS1PTR
endif


# Native DS draw paths hooked into upstream game files: the submodule stays untouched; a patched copy is compiled.
PATCHED_DIR := $(BUILD)/patched
GAME_PATCHES := $(wildcard src/nds/patches/*.patch)
$(PATCHED_DIR)/%.c: upstream/mml1/src/main/%.c src/nds/patches/%.patch
	@mkdir -p $(dir $@)
	cp $< $@
	patch -s --no-backup-if-mismatch $@ src/nds/patches/$*.patch
$(foreach p,$(GAME_PATCHES),$(eval $(BUILD)/obj/upstream/mml1/src/main/$(basename $(notdir $(p))).o: $(PATCHED_DIR)/$(basename $(notdir $(p))).c $(wildcard src/nds/native/*.inc)))
$(patsubst src/nds/patches/%.patch,$(BUILD)/obj/upstream/mml1/src/main/%.o,$(GAME_PATCHES)): $(BUILD)/obj/upstream/mml1/src/main/%.o:
	@mkdir -p $(dir $@)
	$(CC) $(NDS_EXTRA_CFLAGS) $(NDS_CFLAGS) $(NDS_MODE_CFLAGS) -iquote upstream/mml1/src/main -iquote src/nds/native -c $(PATCHED_DIR)/$*.c -o $@

# libsnd HLE: the upstream sources with DS-sized tables (tools/patch_snd_nds.py)
$(BUILD)/snd/%.c: upstream/mml1/src/pc/psyq/%.c tools/patch_snd_nds.py
	@mkdir -p $(dir $@)
	$(PYTHON) tools/patch_snd_nds.py $< $@

$(BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(NDS_EXTRA_CFLAGS) $(NDS_CFLAGS) $(NDS_MODE_CFLAGS) -c $< -o $@

$(BUILD)/obj/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(NDS_ASFLAGS) -c $< -o $@

$(BUILD)/nm_all.txt: $(MAIN_OBJS) $(RT_OBJS) $(ALL_OVL_OBJS)
	@mkdir -p $(BUILD)
	$(NM) -g -P -A $^ > $@

nds-stage1: $(BUILD)/nm_all.txt

$(GEN)/.stamp: $(BUILD)/nm_all.txt tools/nds_syms.py
	@mkdir -p $(GEN)
	$(PYTHON) tools/nds_syms.py \
		--upstream upstream/mml1 \
		--build-dir $(BUILD) \
		--out-dir $(GEN) \
		--nm-file $(BUILD)/nm_all.txt \
		--main-objs $(MAIN_OBJS) \
		--rt-objs $(RT_OBJS) \
		--ovl-dir $(BUILD)/obj/upstream/mml1/src/ovl
	@touch $@

nds-gen: $(GEN)/.stamp

$(BUILD)/obj/gen/dsl_exports.o: $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(CC) $(NDS_CFLAGS) -fno-builtin -Wno-builtin-declaration-mismatch -c $(GEN)/dsl_exports.c -o $@

$(BUILD)/obj/gen/%.o: $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(CC) $(NDS_CFLAGS) -c $(GEN)/$*.c -o $@

$(GEN)/mml1_arm9.ld: $(BLOCKSDS)/sys/crts/ds_arm9.ld src/nds/link/nds_arena.ld
	@mkdir -p $(GEN)
	awk 'BEGIN { found = 0; kept = 0; last = 0 } /\.rodata\.\*/ && !kept { print "        KEEP(*(.rodata.mml1_dsl_exports))"; kept = 1 } /\.noinit[ \t]*\(NOLOAD\)/ && !found { while ((getline line < "src/nds/link/nds_arena.ld") > 0) print line; close("src/nds/link/nds_arena.ld"); found = 1 } { print } /\*\.itcm\*\(\.text/ && !last { print "        *(.zitcm_last)"; last = 1 } END { if (!found || !kept || !last) exit 1; print ""; print "ASSERT(g_arena_end - g_arena <= 0x1000000, \"PS1 arena exceeds 16 MiB 24-bit OT limit\")"; print "ASSERT(ps1ram == g_arena, \"ps1ram must be at start of .ps1arena\")"; print "ASSERT(__end__ >= g_arena_end, \"Heap start (__end__) must follow .ps1arena\")" }' $(BLOCKSDS)/sys/crts/ds_arm9.ld > $@

$(BUILD)/arm9.elf: $(MAIN_OBJS) $(RT_OBJS) $(GEN_OBJS) $(GEN)/mml1_arm9.ld src/nds/link/mml1_arm9.specs $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(CC) -o $@ $(MAIN_OBJS) $(RT_OBJS) $(GEN_OBJS) \
		-mthumb -mcpu=arm946e-s+nofp \
		-specs=src/nds/link/mml1_arm9.specs \
		-Wl,-T,$(GEN)/syms_all.ld \
		-Wl,--wrap=memcpy -Wl,--wrap=VSync -Wl,--wrap=pc_hook_idle -Wl,--wrap=ClearOTagR -Wl,--wrap=gpu_walk_ot -Wl,--wrap=pc_clock_lines -Wl,--wrap=LoadImage \
		-L$(BLOCKSDS)/libs/libnds/lib \
		-Wl,--start-group -lnds9 -lc -lm -Wl,--end-group

$(NITROFS)/ovl/.stamp: $(SD_OVL)/st01.dsl $(SD_OVL)/st05.dsl $(SD_OVL)/support.dsl
	@mkdir -p $(NITROFS)/ovl
	cp $(SD_OVL)/st01.dsl $(SD_OVL)/st05.dsl $(SD_OVL)/support.dsl $(NITROFS)/ovl/
	cp $(SD_OVL)/st01.fix $(SD_OVL)/st05.fix $(SD_OVL)/support.fix $(NITROFS)/ovl/
	@touch $@

# ROM banner shown by the R4/DS menu: 32x32 4bpp icon (palette index 0 = transparent, unused) + title lines,
# and the 12-char internal header title.
ICON_BMP := assets/icon.bmp
BANNER_TEXT := Mega Man Legends;Capcom
HEADER_TITLE := MEGAMAN LGD

$(TARGET_NDS): $(BUILD)/arm9.elf $(ALL_OVL_DSLS) $(NITROFS)/ovl/.stamp $(ICON_BMP)
	$(NDSTOOL) -c $@ \
		-9 $(BUILD)/arm9.elf \
		-7 $(BLOCKSDS)/sys/arm7/main_core/arm7_minimal.elf \
		-d $(NITROFS) \
		-b $(ICON_BMP) "$(BANNER_TEXT)" \
		-g "####" "##" "$(HEADER_TITLE)"

$(BUILD)/readelf_all.txt: $(BUILD)/arm9.elf $(ALL_OVL_DSLS)
	$(READELF) -S -W $(BUILD)/arm9.elf $(ALL_OVL_ELFS) > $@

nds-stage2: $(TARGET_NDS) $(BUILD)/readelf_all.txt

ifeq ($(and $(HAVE_ARM_GCC),$(HAVE_PYTHON3)),)
# Split mode: Python runs on host; ARM toolchain + dsltool/ndstool run inside BlocksDS container
nds: $(BUILD)/rules.mk
	$(BLOCKSDS_WRAP) $(MAKE) -j$(NPROC) nds-stage1
	$(MAKE) nds-gen
	$(BLOCKSDS_WRAP) $(MAKE) -j$(NPROC) nds-stage2

memreport: nds
	$(PYTHON) tools/memreport.py \
		--arm9 $(BUILD)/arm9.elf \
		--dsl-dir $(SD_OVL) \
		--ovl-elf-dir $(BUILD)/ovl_elf \
		--upstream upstream/mml1 \
		--readelf-file $(BUILD)/readelf_all.txt
else
# Native mode (e.g. CI or workstation with BlocksDS + Python3 both on PATH)
nds: $(BUILD)/rules.mk
	$(MAKE) -j$(NPROC) nds-stage1
	$(MAKE) nds-gen
	$(MAKE) -j$(NPROC) nds-stage2

memreport: nds
	$(PYTHON) tools/memreport.py \
		--arm9 $(BUILD)/arm9.elf \
		--dsl-dir $(SD_OVL) \
		--ovl-elf-dir $(BUILD)/ovl_elf \
		--upstream upstream/mml1 \
		--readelf-file $(BUILD)/readelf_all.txt
endif

host-test:
	$(PYTHON) -m unittest discover -s tests -p "test_*.py" -v
	mkdir -p build/host_test
	gcc -O2 -std=gnu17 -DVERSION_PC -Wall -Wextra -Wno-unused-parameter -Iupstream/mml1/include -Iupstream/mml1/src/pc/gte -Iupstream/mml1/src/pc/cd -Isrc/nds/include tests/test_gte_equiv.c tests/test_gte_ref.c src/nds/gte_nds.c -lm -o build/host_test/test_gte_equiv
	./build/host_test/test_gte_equiv
	gcc -O2 -std=gnu17 -DVERSION_PC -Wall -Wextra -Wno-unused-parameter -Iupstream/mml1/include -Iupstream/mml1/src/pc/cd -Isrc/nds/include tests/test_pak_c_reader.c src/nds/cd_nds.c -o build/host_test/test_pak_c_reader
	$(PYTHON) tests/test_pak_roundtrip.py build/host_test/test_pak_c_reader

PAK ?=
OUT ?= dist/mml1_nds_allinone.nds

nds-nitrofs:
	@if [ -z "$(PAK)" ] || [ ! -f "$(PAK)" ]; then \
		echo "Uso: make nds-nitrofs PAK=dist/sd_card/mml1/mml1_ds.pak [OUT=dist/mml1_nds_allinone.nds]" >&2; \
		exit 1; \
	fi
	$(MAKE) nds
	@rm -rf $(BUILD)/nitrofs_full
	@mkdir -p $(BUILD)/nitrofs_full/ovl "$(dir $(OUT))"
	cp "$(PAK)" $(BUILD)/nitrofs_full/mml1_ds.pak
	cp $(SD_OVL)/*.dsl $(SD_OVL)/*.fix $(BUILD)/nitrofs_full/ovl/
ifeq ($(and $(HAVE_ARM_GCC),$(HAVE_PYTHON3)),)
	$(BLOCKSDS_WRAP) bash -c '$(NDSTOOL) -c "$(OUT)" -9 "$(BUILD)/arm9.elf" -7 "$$BLOCKSDS/sys/arm7/main_core/arm7_minimal.elf" -d "$(BUILD)/nitrofs_full" -b "$(ICON_BMP)" "$(BANNER_TEXT)" -g "####" "##" "$(HEADER_TITLE)"'
else
	$(NDSTOOL) -c "$(OUT)" -9 "$(BUILD)/arm9.elf" -7 "$(BLOCKSDS)/sys/arm7/main_core/arm7_minimal.elf" -d "$(BUILD)/nitrofs_full" \
		-b $(ICON_BMP) "$(BANNER_TEXT)" -g "####" "##" "$(HEADER_TITLE)"
endif
	@ls -lh "$(OUT)"

clean:
	rm -rf build dist
