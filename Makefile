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
	-mstrict-align -fno-stack-protector -fno-common -Ilibc-min/include -Wall -Wextra -Werror -DBUILD_ID='"$(BUILD_ID)"'
LDFLAGS := -static-pie -nostdlib -Wl,--no-dynamic-linker -Wl,-z,norelro -Wl,-z,notext -T boot/link.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N

# Same boot.img v2 layout as the image proven on sweet by the ios-sweet shim.
BOOTIMG_ARGS := --header_version 2 --base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
	--tags_offset 0x100 --dtb_offset 0x1f00000 --pagesize 4096 --os_version 17.0.0 \
	--os_patch_level 2035-06 --cmdline "console=null"

# The image runs wherever ABL loads it: the only dynamic relocations allowed are R_AARCH64_RELATIVE (applied by
# boot/start.S at entry).
CHECK_RELOCS = bad=$$($(READELF) -rW $@ | grep -E '^[0-9a-f]+ ' | grep -v R_AARCH64_NONE | grep -vc R_AARCH64_RELATIVE || true); \
	[ "$$bad" = 0 ] || { echo "error: $$bad non-RELATIVE dynamic relocations in $@" >&2; exit 1; }; \
	echo "relocs: $$($(READELF) -rW $@ | grep -c R_AARCH64_RELATIVE || true) RELATIVE"

PLATFORM_SRC := platform/fb.c platform/fdt.c platform/sys.c platform/mmu.c platform/payload.c libc-min/string.c platform/usbnet.c platform/spmi.c
BOOTDIAG_SRC := apps/bootdiag/main.c $(PLATFORM_SRC)

.PHONY: all bootdiag enginetest audiodiag passthru usbdiag usbvbus usbhost usbclk touchdiag btdiag clean
all: bootdiag enginetest
audiodiag: $(BUILD)/audiodiag/boot.img
passthru: $(BUILD)/passthru/boot.img
usbdiag: $(BUILD)/usbdiag/boot.img
usbvbus: $(BUILD)/usbvbus/boot.img
usbhost: $(BUILD)/usbhost/boot.img
usbclk: $(BUILD)/usbclk/boot.img
touchdiag: $(BUILD)/touchdiag/boot.img
btdiag: $(BUILD)/btdiag/boot.img
bootdiag: $(BUILD)/bootdiag/boot.img
enginetest: $(BUILD)/enginetest/boot.img

$(BUILD)/bootdiag/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/bootdiag/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

BOOTDIAG_OBJ := $(BUILD)/bootdiag/start.o $(patsubst %.c,$(BUILD)/bootdiag/%.o,$(BOOTDIAG_SRC))

$(BUILD)/bootdiag/image.elf: $(BOOTDIAG_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(BOOTDIAG_OBJ) -o $@
	@$(CHECK_RELOCS)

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

# ---- enginetest (M4): TONE3000 A2-Full golden test on the phone ----
ENGINE  := third_party/tone3000-embedded
ET      := $(BUILD)/enginetest
# Code that uses FP/NEON: no -mgeneral-regs-only. Engine flags as upstream's A76 benchmark (-O3 -ffast-math
# -mcpu=cortex-a76), block hint and max block 48. Third-party code is not built with -Werror.
FPCFLAGS := $(filter-out -mgeneral-regs-only -O2 -Werror,$(CFLAGS)) -O3 -mcpu=cortex-a76 -ffast-math \
	-DNAM_A2FULL_MAX_BUFFER_SIZE=48 -DNAM_A2FULL_BLOCK_HINT=48 \
	-DNAM_A2LITE_MAX_BUFFER_SIZE=48 -DNAM_A2LITE_BLOCK_HINT=48 -I$(ENGINE)/engines/cortex-a76/a2lite \
	-Ilibc-min/include -I$(ENGINE)/engines/cortex-a76/a2full -I$(ENGINE)/namb
ET_PLAT_SRC := $(PLATFORM_SRC)
ET_FP_SRC   := apps/enginetest/main.c $(ENGINE)/engines/cortex-a76/a2full/nam_a2full.c $(ENGINE)/namb/namb_reader.c
ET_PLAT_OBJ := $(patsubst %.c,$(ET)/%.o,$(ET_PLAT_SRC))
ET_FP_OBJ   := $(patsubst %.c,$(ET)/%.o,$(ET_FP_SRC))
ET_OBJ      := $(ET)/start.o $(ET_PLAT_OBJ) $(ET_FP_OBJ)

$(ET)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(ET_PLAT_OBJ): $(ET)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(ET)/apps/enginetest/main.o: apps/enginetest/main.c
	@mkdir -p $(dir $@)
	$(CC) $(FPCFLAGS) -Werror -c $< -o $@
$(filter-out $(ET)/apps/%,$(ET_FP_OBJ)): $(ET)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(FPCFLAGS) -c $< -o $@

$(ET)/image.elf: $(ET_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(ET_OBJ) -o $@
	@$(CHECK_RELOCS)

$(ET)/Image: $(ET)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

# Payload = the boot image's ramdisk (uncompressed): the example capture and upstream's golden vectors.
$(ET)/payload.bin: tools/mkpayload.py $(ENGINE)/weights/a2full.namb $(ENGINE)/test/golden_input.raw $(ENGINE)/test/golden_a2full_output.raw
	@mkdir -p $(dir $@)
	$(PYTHON) -I tools/mkpayload.py $@ a2full.namb=$(ENGINE)/weights/a2full.namb \
		golden_input.raw=$(ENGINE)/test/golden_input.raw golden_a2full_output.raw=$(ENGINE)/test/golden_a2full_output.raw

$(ET)/boot.img: $(ET)/Image $(ET)/payload.bin
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(ET)/payload.bin --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- audiodiag (M5b): ADSP boot from bare metal; needs the ADSP firmware in local/adsp (never committed) ----
AD          := $(BUILD)/audiodiag
ADSP_FW     ?= local/adsp
AD_SRC      := apps/audiodiag/main.c $(PLATFORM_SRC) platform/smem.c platform/rpmh.c platform/qmp.c platform/pas.c \
	platform/glink.c platform/adspedge.c platform/qrtr.c audio/sweet_apr.c audio/lpass_cdc.c \
	audio/hph.c audio/sweet_pcm.c platform/smmu.c platform/fastrpc.c platform/sensorfs.c
AD_OBJ      := $(AD)/start.o $(patsubst %.c,$(AD)/%.o,$(AD_SRC))
ADSP_FILES   = $(sort $(wildcard $(ADSP_FW)/adsp.mdt $(ADSP_FW)/adsp.b[0-9][0-9]))
# The phone's own vendor sensor files (local only, never committed): served to the ADSP over reverse FastRPC.
# /vendor/etc/sensors/X -> payload "s/X", /vendor/lib/rfsa/adsp/X -> "d/X" (platform/sensorfs.c).
SNS_DIR     ?= local/sensors/vendor
SNS_ETC      = $(sort $(shell find $(SNS_DIR)/etc/sensors -type f 2>/dev/null))
SNS_LIB      = $(sort $(shell find $(SNS_DIR)/lib/rfsa/adsp -type f 2>/dev/null))
SNS_SPECS    = $(foreach f,$(SNS_ETC),$(patsubst $(SNS_DIR)/etc/sensors/%,s/%,$(f))=$(f)) \
	$(foreach f,$(SNS_LIB),$(patsubst $(SNS_DIR)/lib/rfsa/adsp/%,d/%,$(f))=$(f))
# NAM captures (.namb, A2-Full/A2-Lite): upstream's example as "a2full.namb", the user's own from local/models as "m/X"
# (tools/tonemgr.py fills it as NN-NAME.namb; the folder itself is a prerequisite, so a removed capture rebuilds too).
MODELS       = $(sort $(wildcard local/models/*.namb))
MODELS_DIR   = $(wildcard local/models)
MODEL_SPECS  = a2full.namb=$(ENGINE)/weights/a2full.namb a2lite.namb=$(ENGINE)/weights/a2lite.namb \
	$(foreach f,$(MODELS),m/$(notdir $(f))=$(f))
# Bluetooth firmware (local only, never committed) for the passthrough's backing track; optional
BT_FW       ?= local/bt
BT_FILES     = $(wildcard $(BT_FW)/crbtfw21.tlv $(BT_FW)/crnv21.bin)

$(AD)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(patsubst %.c,$(AD)/%.o,$(AD_SRC)): $(AD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(AD)/image.elf: $(AD_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(AD_OBJ) -o $@
	@$(CHECK_RELOCS)

$(AD)/Image: $(AD)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(AD)/payload.bin: tools/mkpayload.py $(ADSP_FILES) $(SNS_ETC) $(SNS_LIB) $(ENGINE)/weights/a2full.namb \
	$(ENGINE)/weights/a2lite.namb $(MODELS) $(MODELS_DIR) $(BT_FILES)
	@test -f $(ADSP_FW)/adsp.mdt || { echo "error: $(ADSP_FW)/adsp.mdt missing (ADSP firmware, local only)" >&2; exit 1; }
	@test -d $(SNS_DIR)/etc/sensors || echo "warning: $(SNS_DIR) missing: no sensor files, the ADSP's sensor PD will kill it after ~40 s" >&2
	@mkdir -p $(dir $@)
	@$(PYTHON) -I tools/mkpayload.py $@ $(foreach f,$(ADSP_FILES),$(notdir $(f))=$(f)) $(SNS_SPECS) $(MODEL_SPECS) \
		$(foreach f,$(BT_FILES),bt/$(notdir $(f))=$(f)) | tail -n 3

$(AD)/boot.img: $(AD)/Image $(AD)/payload.bin
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(AD)/payload.bin --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- passthru (M5c): audiodiag stages 1-3a + AB13X capture (VBUS, xHCI) -> headphones; same ADSP payload ----
PT          := $(BUILD)/passthru
PT_SRC      := $(AD_SRC) platform/xhci.c platform/otg.c platform/touch.c apps/audiodiag/ui.c platform/bt.c \
	platform/bthost.c
# Android's SBC decoder (Apache-2.0, unmodified; integer only): runs on the engine core for the backing track
SBC_DIR     := third_party/android-sbc
SBC_SRC     := $(wildcard $(SBC_DIR)/srce/*.c)
SBC_INC     := -I$(SBC_DIR)/include -I$(SBC_DIR)/compat
# the NAM engine core's code: FP/NEON, A76 tuning (runs on cpu6 only)
PT_FP_SRC   := apps/audiodiag/engine.c $(ENGINE)/engines/cortex-a76/a2full/nam_a2full.c \
	$(ENGINE)/engines/cortex-a76/a2lite/nam_a2lite.c $(ENGINE)/namb/namb_reader.c
PT_OBJ      := $(PT)/start.o $(patsubst %.c,$(PT)/%.o,$(PT_SRC)) $(patsubst %.c,$(PT)/%.o,$(PT_FP_SRC)) \
	$(patsubst %.c,$(PT)/%.o,$(SBC_SRC))
PTFLAGS     := -DAUDIODIAG_PASSTHRU=1 -DSPMI_ALLOW_OTG=1

$(PT)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(patsubst %.c,$(PT)/%.o,$(PT_SRC)): $(PT)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(PTFLAGS) -c $< -o $@
$(PT)/apps/audiodiag/engine.o: apps/audiodiag/engine.c apps/audiodiag/engine.h apps/audiodiag/a2dp.h
	@mkdir -p $(dir $@)
	$(CC) $(FPCFLAGS) $(SBC_INC) -Werror -c $< -o $@
$(patsubst %.c,$(PT)/%.o,$(SBC_SRC)): $(PT)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(SBC_INC) -Wno-error -c $< -o $@
$(filter-out $(PT)/apps/%,$(patsubst %.c,$(PT)/%.o,$(PT_FP_SRC))): $(PT)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(FPCFLAGS) -c $< -o $@
$(PT)/apps/audiodiag/main.o: apps/audiodiag/passthru.c apps/audiodiag/engine.h apps/audiodiag/ui.h apps/audiodiag/a2dp.h

$(PT)/image.elf: $(PT_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(PT_OBJ) -o $@
	@$(CHECK_RELOCS)

$(PT)/Image: $(PT)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(PT)/boot.img: $(PT)/Image $(AD)/payload.bin
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(AD)/payload.bin --dtb $(STOCK_DTB) -o $@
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
	gcc -O1 -Wall -Wextra -Werror -include $(BUILD)/host/hostfb.h -DFB_BASE='((uintptr_t)host_fb)' -DUI_HOST \
		-o $(BUILD)/host/host_ui tests/host_ui.c platform/fb.c apps/audiodiag/ui.c
	$(BUILD)/host/host_ui $(BUILD)/host/ui.raw
	$(PYTHON) -I tools/raw2png.py $(BUILD)/host/ui.raw $(BUILD)/host/ui.png
	gcc -std=c99 -O1 -Wall -Wextra -Werror -Iaudio -o $(BUILD)/host/test_sweet_pcm \
		tests/test_sweet_pcm.c audio/sweet_pcm.c audio/sweet_apr.c
	$(BUILD)/host/test_sweet_pcm

# ---- usbdiag (M5a): Type-C / USB host bring-up; step 1 is a read-only dry run ----
UD      := $(BUILD)/usbdiag
UD_SRC  := apps/usbdiag/main.c $(PLATFORM_SRC)
UD_OBJ  := $(UD)/start.o $(patsubst %.c,$(UD)/%.o,$(UD_SRC))

$(UD)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(UD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(UD)/image.elf: $(UD_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(UD_OBJ) -o $@
	@$(CHECK_RELOCS)

$(UD)/Image: $(UD)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(UD)/boot.img: $(UD)/Image $(BUILD)/ramdisk-empty.gz
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BUILD)/ramdisk-empty.gz --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- usbvbus (M5a step 2): usbdiag + source role and VBUS for the AB13X; the only image allowed to write the
# four SMB5 OTG/Type-C registers (SPMI_ALLOW_OTG) ----
UV      := $(BUILD)/usbvbus
UV_OBJ  := $(UV)/start.o $(patsubst %.c,$(UV)/%.o,$(UD_SRC))
UVFLAGS := -DUSBDIAG_VBUS=1 -DSPMI_ALLOW_OTG=1

$(UV)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(UV)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(UVFLAGS) -c $< -o $@

$(UV)/image.elf: $(UV_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(UV_OBJ) -o $@
	@$(CHECK_RELOCS)

$(UV)/Image: $(UV)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(UV)/boot.img: $(UV)/Image $(BUILD)/ramdisk-empty.gz
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BUILD)/ramdisk-empty.gz --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- touchdiag (UI): GT9896 touchscreen bring-up, draws under the fingers ----
TD      := $(BUILD)/touchdiag
TD_SRC  := apps/touchdiag/main.c $(PLATFORM_SRC) platform/smem.c platform/rpmh.c platform/touch.c
TD_OBJ  := $(TD)/start.o $(patsubst %.c,$(TD)/%.o,$(TD_SRC))

$(TD)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(TD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(TD)/image.elf: $(TD_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(TD_OBJ) -o $@
	@$(CHECK_RELOCS)

$(TD)/Image: $(TD)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(TD)/boot.img: $(TD)/Image $(BUILD)/ramdisk-empty.gz
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BUILD)/ramdisk-empty.gz --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- btdiag (B1): WCN3990 Bluetooth controller bring-up (firmware from local/bt, never in git) ----
BTD     := $(BUILD)/btdiag
BT_FW   ?= local/bt
BTD_SRC := apps/btdiag/main.c $(PLATFORM_SRC) platform/smem.c platform/rpmh.c platform/bt.c platform/bthost.c
BTD_OBJ := $(BTD)/start.o $(patsubst %.c,$(BTD)/%.o,$(BTD_SRC))

$(BTD)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BTD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BTD)/image.elf: $(BTD_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(BTD_OBJ) -o $@
	@$(CHECK_RELOCS)

$(BTD)/Image: $(BTD)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(BTD)/payload.bin: tools/mkpayload.py $(BT_FW)/crbtfw21.tlv $(BT_FW)/crnv21.bin
	@mkdir -p $(dir $@)
	$(PYTHON) -I tools/mkpayload.py $@ bt/crbtfw21.tlv=$(BT_FW)/crbtfw21.tlv bt/crnv21.bin=$(BT_FW)/crnv21.bin

$(BTD)/boot.img: $(BTD)/Image $(BTD)/payload.bin
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BTD)/payload.bin --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- usbclk (M5a): xHCI frame-clock test, hands-free, no VBUS (no SPMI writes) ----
UC      := $(BUILD)/usbclk
UC_SRC  := apps/usbclk/main.c $(PLATFORM_SRC) platform/xhci.c
UC_OBJ  := $(UC)/start.o $(patsubst %.c,$(UC)/%.o,$(UC_SRC))

$(UC)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(UC)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(UC)/image.elf: $(UC_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(UC_OBJ) -o $@
	@$(CHECK_RELOCS)

$(UC)/Image: $(UC)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(UC)/boot.img: $(UC)/Image $(BUILD)/ramdisk-empty.gz
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BUILD)/ramdisk-empty.gz --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256

# ---- usbhost (M5a step 3): usbvbus + xHCI host on the DWC3, enumerates the AB13X (descriptors) ----
UH      := $(BUILD)/usbhost
UH_SRC  := $(UD_SRC) platform/xhci.c
UH_OBJ  := $(UH)/start.o $(patsubst %.c,$(UH)/%.o,$(UH_SRC))
UHFLAGS := -DUSBDIAG_VBUS=1 -DUSBDIAG_HOST=1 -DSPMI_ALLOW_OTG=1 -DSPMI_ALLOW_FSW=1	# FSW: noise test (2026-12-03)

$(UH)/start.o: boot/start.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(UH)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(UHFLAGS) -c $< -o $@

$(UH)/image.elf: $(UH_OBJ) boot/link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(UH_OBJ) -o $@
	@$(CHECK_RELOCS)

$(UH)/Image: $(UH)/image.elf
	$(OBJCOPY) -O binary $< $@
	truncate -s $$(( 0x$$($(NM) $< | awk '$$3=="_end"{print $$1}') )) $@

$(UH)/boot.img: $(UH)/Image $(BUILD)/ramdisk-empty.gz
	@test -f $(STOCK_DTB) || { echo "error: $(STOCK_DTB) missing" >&2; exit 1; }
	$(MKBOOTIMG) $(BOOTIMG_ARGS) --kernel $< --ramdisk $(BUILD)/ramdisk-empty.gz --dtb $(STOCK_DTB) -o $@
	sha256sum $@ | tee $@.sha256
