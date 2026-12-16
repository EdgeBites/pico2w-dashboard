# dash2 - Raspberry Pi Pico W web dashboard firmware
#
# Build targets
#   make / make build     compile firmware only -> build/dash2.ino.uf2
#   make all              compile + pre-formatted FS image -> dash2_full.uf2,
#                         fs-only artifact -> dash2_fs.uf2
#   make format-fs        regenerate FS image + merged UF2s (no compile)
#   make upload           flash firmware only (device filesystem preserved)
#   make upload-fs        flash FS image only (volume factory-reset, fw kept)
#   make upload-full      flash fw+FS (complete factory reset of storage)
#   make monitor          serial console
#
# Options
#   NOMSC=1               disable USB mass-storage glue entirely
#   PORT=/dev/ttyX        serial port for upload/monitor
#
# Board: Raspberry Pi Pico 2W (RP2350 + CYW43, native WiFi via WiFi.h).
# No ESP module, no AT link, no UART passthrough.

PICO_URL := https://github.com/earlephilhower/arduino-pico/releases/download/global/package_rp2040_index.json
FQBN      := rp2040:rp2040:rpipico2w:usbstack=tinyusb,flash=4194304_524288,freq=200,os=freertos,opt=Optimize2
BUILD     := build
PORT      ?= /dev/ttyACM0

URLS := --additional-urls $(PICO_URL)

# Sketch name must match folder name (arduino-cli requirement).
# Derive it so a folder rename (dash2 <-> dashw2) doesn't break the build.
SKETCH    := $(notdir $(CURDIR))
PLAIN_UF2 := $(BUILD)/$(SKETCH).ino.uf2
ELF       := $(BUILD)/$(SKETCH).ino.elf
FAT_BIN   := $(BUILD)/fat.bin
FULL_UF2  := $(BUILD)/$(SKETCH)_full.uf2
FS_UF2    := $(BUILD)/$(SKETCH)_fs.uf2

# SSI BAUDR / flash SPI clock divisor: ssi_baudr=4 => clk_sys/4 (~50MHz at 200MHz sys)
SSI_EXTRA_CPP := -DPICO_FLASH_SPI_CLKDIV=4
SSI_EXTRA_C   := -DPICO_FLASH_SPI_CLKDIV=4
SSI_EXTRA_S   := -DPICO_FLASH_SPI_CLKDIV=4
ifeq ($(NOMSC),1)
SSI_EXTRA_CPP += -DDASH_NO_MSC
SSI_EXTRA_C   += -DDASH_NO_MSC
endif
# NOTE: build.extra_flags REPLACES the board default, so the rpipico2w
# CYW43 defines must be repeated here or the CYW43 driver won't link.
EXTRA_FLAGS := --build-property "compiler.cpp.extra_flags=$(SSI_EXTRA_CPP)" \
               --build-property "compiler.c.extra_flags=$(SSI_EXTRA_C)" \
               --build-property "compiler.S.extra_flags=$(SSI_EXTRA_S)" \
               --build-property "build.extra_flags=-DPICO_CYW43_SUPPORTED=1 -DCYW43_PIN_WL_DYNAMIC=1 -DPICO_FLASH_SPI_CLKDIV=4"
# keep NOMSC_FLAGS for backwards compat (now alias to EXTRA_FLAGS)
NOMSC_FLAGS := $(EXTRA_FLAGS)

.PHONY: all build format-fs gen clean upload upload-fs upload-full monitor

# default goal: normal build, no filesystem image
build: gen
	arduino-cli compile $(URLS) $(EXTRA_FLAGS) --fqbn "$(FQBN)" --build-path $(BUILD) .

all: build format-fs

# regenerate the volume image and both merged UF2s (no recompile)
format-fs: $(FULL_UF2) $(FS_UF2)

$(ELF):
	$(MAKE) build

$(FAT_BIN): assets/fsimage/config.txt
	@mkdir -p $(BUILD)
	mkfs.fat -C $(FAT_BIN) -S 4096 -F12 -n DASHDATA 512
	mcopy -i $(FAT_BIN) $< ::config.txt
	@echo "fs image: $(FAT_BIN) ($$(stat -c%s $(FAT_BIN)) bytes)"

$(FULL_UF2): $(FAT_BIN) $(ELF) scripts/merge_uf2.py
	python3 scripts/merge_uf2.py full --in $(PLAIN_UF2) --fat $(FAT_BIN) \
		--elf $(ELF) --out $@

$(FS_UF2): $(FAT_BIN) $(ELF) scripts/merge_uf2.py
	python3 scripts/merge_uf2.py fs --in $(PLAIN_UF2) --fat $(FAT_BIN) \
		--elf $(ELF) --out $@

upload: build
	arduino-cli upload $(URLS) --fqbn "$(FQBN)" --input-file $(PLAIN_UF2) -p $(PORT) .

upload-fs: format-fs
	arduino-cli upload $(URLS) --fqbn "$(FQBN)" --input-file $(FS_UF2) -p $(PORT) .

upload-full: all
	arduino-cli upload $(URLS) --fqbn "$(FQBN)" --input-file $(PLAIN_UF2) -p $(PORT) .
	@echo "firmware flashed, waiting for reboot..."
	sleep 6
	arduino-cli upload $(URLS) --fqbn "$(FQBN)" --input-file $(FS_UF2) -p $(PORT) .
	@echo "full flash (fw+fs) complete"

gen: assets/web.html build_count.txt
	python3 scripts/gen_assets.py

monitor:
	arduino-cli monitor -p $(PORT) --config 115200

flash: build
	@echo "Triggering 1200-baud reset on $(PORT)..."
	@/root/.arduino15/packages/rp2040/tools/pqt-python3/1.0.1-base-3a57aed-1/python3 -c "\
	import sys; sys.path.insert(0,'/root/.arduino15/packages/rp2040/hardware/rp2040/6.0.0/tools/pyserial'); \
	import serial, time; \
	s=serial.Serial('$(PORT)',1200,timeout=1); s.close(); print('reset sent')"
	@echo "Waiting for BOOTSEL drive..."
	@for i in 1 2 3 4 5 6 7 8 9 10 11 12 14 16 18 20; do \
		test -d /dev/disk/by-id/usb-RPI_RP2*-part1 2>/dev/null && break; \
		sleep 1; echo "  waiting ($$i)..."; \
	done
	@DRIVE=$$(ls -d /dev/disk/by-id/usb-RPI_RP2*-part1 2>/dev/null | head -1); \
	if [ -z "$$DRIVE" ]; then echo "ERROR: BOOTSEL drive not found"; exit 1; fi; \
	echo "Found $$DRIVE"; \
	TMP=$$(mktemp -d); mount "$$DRIVE" "$$TMP" 2>/dev/null || mount "$${DRIVE}" "$$TMP"; \
	cp $(PLAIN_UF2) "$$TMP/NEW.UF2"; sync; sleep 1; \
	umount "$$TMP" 2>/dev/null; rmdir "$$TMP" 2>/dev/null; \
	echo "Flash complete, waiting for reboot..."; sleep 5

clean:
	rm -rf $(BUILD) src/assets.h src/build_info.h
