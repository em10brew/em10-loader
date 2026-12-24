# The loader, as the four files em10-exploit patches into block 00.
# Needs only the mn10300-elf toolchain, on PATH or given as a prefix:
#   make TOOLCHAIN=/path/to/mn10300-elf-
TOOLCHAIN ?= mn10300-elf-
X = $(TOOLCHAIN)
CC = $(X)gcc
CFLAGS = -O2 -mno-am33 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
	-fno-pic -fno-common -Wall -Wextra -Wno-unused-parameter
B = build
# written into PLUGINS.LOG, so a log says which firmware made it
BUILD ?= dev

all: $(B)/loader.text $(B)/loader.data $(B)/loader.hbui $(B)/loader.sym

$(B):
	mkdir -p $@

# the keyboard is ctr-osk-rt (loader/ctrosk/, from github.com/cmdada/ctr-osk-rt)
LOADER_SRC = loader/fw.S loader/loader.c loader/ctrosk/ctrosk.c loader/osk_gfx.c
LOADER_DEP = loader/hbui.c $(wildcard loader/ctrosk/*.h) loader/include/string.h \
	assets/hbui_assets.h loader/loader.ld sdk/em10.h sdk/isacheck.sh
$(B)/loader.elf: $(LOADER_SRC) $(LOADER_DEP) | $(B)
	$(CC) $(CFLAGS) -Iassets -Iloader/include -DLOADER_BUILD='"$(BUILD)"' \
		-nostdlib -T loader/loader.ld -Wl,-Map,$(B)/loader.map -o $@ $(LOADER_SRC) -lgcc
	TOOLCHAIN=$(X) sh sdk/isacheck.sh $@

$(B)/loader.text: $(B)/loader.elf
	$(X)objcopy -O binary -j .text $< $@
$(B)/loader.data: $(B)/loader.elf
	$(X)objcopy -O binary -j .data $< $@
$(B)/loader.hbui: $(B)/loader.elf
	$(X)objcopy -O binary -j .hbui $< $@
$(B)/loader.sym: $(B)/loader.elf
	$(X)nm $< > $@

# Optional: redraw assets/hbui_assets.h after changing the UI's fonts or
# icons. Needs resvg, Pillow, the fonts in assets/fonts, and the npm package
# @material-symbols/svg-400 unpacked into build/material (npm pack, then tar).
assets:
	python3 tools/hbui_assets.py assets/hbui_assets.h

clean:
	rm -rf $(B)

.DELETE_ON_ERROR:
.PHONY: all assets clean
