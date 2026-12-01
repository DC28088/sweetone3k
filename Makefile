# SweetOne3K build. Outputs only in build/. Local inputs (never committed) in local/.
#   make bootdiag      -> build/bootdiag/boot.img  (fastboot boot it; nothing is flashed)

CROSS    ?= aarch64-linux-gnu-
CC       := $(CROSS)gcc
OBJCOPY  := $(CROSS)objcopy
READELF  := $(CROSS)readelf
NM       := $(CROSS)nm
MKBOOTIMG ?= mkbootimg
PYTHON   ?= python3

STOCK_DTB ?= local/stock-dtb
BUILD    := build
BUILD_ID := $(shell git rev-parse --short HEAD 2>/dev/null || echo nocommit)$(shell git diff --quiet HEAD 2>/dev/null || echo -dirty)

CFLAGS := -std=c11 -O2 -ffreestanding -nostdlib -fno-pic -fno-pie -mcmodel=small -mgeneral-regs-only \
	-mstrict-align -fno-stack-protector -fno-common -Wall -Wextra -Werror -DBUILD_ID='"$(BUILD_ID)"'
LDFLAGS := -static -nostdlib -no-pie -T boot/link.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N

# Same boot.img v2 layout as the image proven on sweet by the ios-sweet shim.
BOOTIMG_ARGS := --header_version 2 --base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
	--tags_offset 0x100 --dtb_offset 0x1f00000 --pagesize 4096 --os_version 17.0.0 \
	--os_patch_level 2035-06 --cmdline "console=null"

PLATFORM_SRC := platform/fb.c platform/fdt.c platform/sys.c libc-min/string.c
BOOTDIAG_SRC := apps/bootdiag/main.c $(PLATFORM_SRC)

.PHONY: all bootdiag clean
all: bootdiag
bootdiag: $(BUILD)/bootdiag/boot.img

$(BUILD)/bootdiag/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/bootdiag/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

BOOTDIAG_OBJ := $(BUILD)/bootdiag/start.o $(patsubst %.c,$(BUILD)/bootdiag/%.o,$(BOOTDIAG_SRC))

$(BUILD)/bootdiag/image.elf: $(BOOTDIAG_OBJ) boot/link.ld
	@# The image runs wherever ABL loads it: C objects must not contain absolute addresses.
	@n=$$($(READELF) -r $(filter-out %/start.o,$(BOOTDIAG_OBJ)) | grep -c ABS64 || true); \
	 [ "$$n" = 0 ] || { echo "error: $$n absolute relocations in C objects" >&2; exit 1; }
	$(CC) $(CFLAGS) $(LDFLAGS) $(BOOTDIAG_OBJ) -o $@

$(BUILD)/bootdiag/Image: $(BUILD)/bootdiag/image.elf
	$(OBJCOPY) -O binary $< $@
	@# ABL copies the file as-is: pad to image_size so .bss and the stacks exist as zeroed bytes.
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(BUILD)/ramdisk-empty.gz: tools/mkramdisk.py
	@mkdir -p $(dir $@)
	$(PYTHON) -I tools/mkramdisk.py $@

$(BUILD)/bootdiag/boot.img: $(BUILD)/bootdiag/Image $(BUILD)/ramdisk-empty.gz
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing (stock DTB from the phone's boot.img; see docs)" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BUILD)/ramdisk-empty.gz --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

clean:
	rm -rf $(BUILD)

# Host check of the console font and printf: renders build/host/fb.png.
.PHONY: test-host
test-host:
	@mkdir -p $(BUILD)/host
	printf '#include <stdint.h>\nextern uint32_t *host_fb;\n' > $(BUILD)/host/hostfb.h
	gcc -O1 -Wall -Wextra -Werror -include $(BUILD)/host/hostfb.h -DFB_BASE='((uintptr_t)host_fb)' \
		-o $(BUILD)/host/host_fb tests/host_fb.c platform/fb.c
	$(BUILD)/host/host_fb $(BUILD)/host/fb.raw
	$(PYTHON) -I tools/raw2png.py $(BUILD)/host/fb.raw $(BUILD)/host/fb.png
