# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026, ASD Project Contributors

.PHONY: all boot kernel userland prepare-run run run-debug run-headless-debug install install-fresh usb-image clean

QEMU ?= qemu-system-x86_64
QEMU_SMP ?= 2
QEMU_DISPLAY ?= gtk
QEMU_VIDEO_ARGS ?= -device virtio-vga
RUN_DIR := build/run
EFI_DIR := $(RUN_DIR)/EFI/BOOT
BOOT_DIR := $(RUN_DIR)/boot
BUILD_DIR := build
DISK_DIR := $(BUILD_DIR)/disk
DISK_BOOT_DIR := $(DISK_DIR)/boot
DISK_EFI_DIR := $(DISK_DIR)/EFI/BOOT
DISK_IMG := $(DISK_DIR)/asd-target.img
LIVE_IMG := $(RUN_DIR)/live.img
# Try common OVMF paths
OVMF_CODE ?= $(shell for f in \
	/usr/share/edk2/x64/OVMF_CODE.4m.fd \
	/usr/share/OVMF/OVMF_CODE.fd \
	/usr/share/qemu/OVMF.fd \
	/usr/share/edk2-ovmf/x64/OVMF_CODE.fd \
	/ucrt64/share/qemu/edk2-x86_64-code.fd; \
	do if [ -f "$$f" ]; then echo "$$f"; break; fi; done)

OVMF_VARS ?= $(shell for f in \
	/usr/share/edk2/x64/OVMF_VARS.4m.fd \
	/usr/share/OVMF/OVMF_VARS.fd \
	/usr/share/qemu/OVMF_VARS.fd \
	/usr/share/edk2-ovmf/x64/OVMF_VARS.fd \
	/ucrt64/share/qemu/edk2-i386-vars.fd; \
	do if [ -f "$$f" ]; then echo "$$f"; break; fi; done)
OVMF_VARS_RUN := $(RUN_DIR)/OVMF_VARS.fd
DEBUG_DIR := $(BUILD_DIR)/debug
SERIAL_LOG := $(DEBUG_DIR)/serial.log
QEMU_DEBUG_LOG := $(DEBUG_DIR)/qemu.log
VERSION  := 1.0
USB_DIR  := $(BUILD_DIR)/usb
USB_IMG  := $(USB_DIR)/openasd-$(VERSION).img
USB_SIZE_MB := 128

# Shared boot config template — written to $(1)
define write-asdboot-conf
	@printf '%s\n' \
		'timeout = 0' \
		'' \
		'menu' \
		'  title = "ASD Boot"' \
		'  default = "default"' \
		'end' \
		'' \
		'entry' \
		'  id = "default"' \
		'  label = "ASD Kernel"' \
		'  kernel = "/boot/asdkernel.bin"' \
		'  cmdline = ""' \
		'end' > $(1)
endef

# Check mtools + dosfstools are present
define check-mtools
	@for t in mkfs.vfat mmd mcopy; do \
		command -v $$t >/dev/null || { \
			echo "Missing: $$t — run: sudo pacman -S mtools dosfstools"; exit 1; }; \
	done
endef

define check-ovmf
	@if [ -z "$(OVMF_CODE)" ] || [ ! -f "$(OVMF_CODE)" ]; then \
		echo "Error: OVMF_CODE not found. Install edk2-ovmf/ovmf or set OVMF_CODE=..."; \
		exit 1; \
	fi
	@if [ -z "$(OVMF_VARS)" ] || [ ! -f "$(OVMF_VARS)" ]; then \
		echo "Error: OVMF_VARS not found. Install edk2-ovmf/ovmf or set OVMF_VARS=..."; \
		exit 1; \
	fi
endef

# Bins to package in /bin on live image / install disk
LIVE_BINS = ls cat mkdir rm touch echo pwd sysinfo uname uptime id whoami kill hexdump wc ping filetest nettest hxtest \
            grep find sort head tail do apm

all:
	$(MAKE) -C boot
	$(MAKE) -C kernel
	$(MAKE) -C userland

boot:
	$(MAKE) -C boot

kernel:
	$(MAKE) -C kernel

userland:
	$(MAKE) -C userland

prepare-run: all
	$(call check-mtools)
	$(call check-ovmf)
	@mkdir -p "$(EFI_DIR)" "$(BOOT_DIR)"
	@cp boot/asdboot.efi              "$(EFI_DIR)/BOOTX64.EFI"
	@cp kernel/build/asdkernel.bin   "$(EFI_DIR)/asdkernel.bin"
	@cp kernel/build/asdkernel.bin   "$(BOOT_DIR)/asdkernel.bin"
	$(call write-asdboot-conf,"$(EFI_DIR)/asdboot.conf")
	@cp "$(EFI_DIR)/asdboot.conf"    "$(BOOT_DIR)/asdboot.conf"
	@dd if=/dev/zero of="$(LIVE_IMG)" bs=1M count=64 2>/dev/null
	@mkfs.vfat -F 32 "$(LIVE_IMG)" >/dev/null
	@mmd  -i "$(LIVE_IMG)" ::/EFI ::/EFI/BOOT ::/boot ::/bin ::/sbin
	@mcopy -i "$(LIVE_IMG)" "$(EFI_DIR)/BOOTX64.EFI"    ::/EFI/BOOT/BOOTX64.EFI
	@mcopy -i "$(LIVE_IMG)" "$(EFI_DIR)/asdkernel.bin"  ::/EFI/BOOT/asdkernel.bin
	@mcopy -i "$(LIVE_IMG)" "$(EFI_DIR)/asdboot.conf"   ::/EFI/BOOT/asdboot.conf
	@mcopy -i "$(LIVE_IMG)" "$(BOOT_DIR)/asdkernel.bin" ::/boot/asdkernel.bin
	@mcopy -i "$(LIVE_IMG)" "$(BOOT_DIR)/asdboot.conf"  ::/boot/asdboot.conf
	@mcopy -i "$(LIVE_IMG)" userland/sh/build/asdsh ::/bin/asdsh
	@mcopy -i "$(LIVE_IMG)" userland/ws/build/ws ::/bin/ws
	@mcopy -i "$(LIVE_IMG)" userland/dock/build/dock ::/bin/dock
	@mcopy -i "$(LIVE_IMG)" userland/term/build/term ::/bin/term
	@mcopy -i "$(LIVE_IMG)" userland/files/build/files ::/bin/files
	@[ -f userland/ws/wallpaper.bin ] && mcopy -i "$(LIVE_IMG)" userland/ws/wallpaper.bin ::/wallpaper.bin || true
	@for b in $(LIVE_BINS); do \
		mcopy -i "$(LIVE_IMG)" userland/bin/build/$$b ::/bin/$$b; \
	done
	@[ -f userland/hx/build/hx ] && mcopy -i "$(LIVE_IMG)" userland/hx/build/hx ::/bin/hx || true
	@mcopy -i "$(LIVE_IMG)" userland/sbin/build/asdlog          ::/sbin/asdlog
	@mcopy -i "$(LIVE_IMG)" userland/sbin/build/netd            ::/sbin/netd
	@printf '#ASDPW1\n' > "$(RUN_DIR)/asdpw1.stub"
	@mcopy -i "$(LIVE_IMG)" "$(RUN_DIR)/asdpw1.stub" ::/ASDPW1
	@cp "$(OVMF_VARS)" "$(OVMF_VARS_RUN)"
	@mkdir -p "$(DISK_DIR)"
	@if [ ! -f "$(DISK_IMG)" ]; then \
		qemu-img create -f raw "$(DISK_IMG)" 2G >/dev/null; \
	fi

run: prepare-run
	$(QEMU) \
		-machine q35,accel=kvm:tcg \
		-cpu qemu64 \
		-smp $(QEMU_SMP) \
		-m 1024 \
		$(QEMU_VIDEO_ARGS) \
		-display $(QEMU_DISPLAY) \
		-drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
		-drive if=pflash,format=raw,file="$(OVMF_VARS_RUN)" \
		-drive file="$(LIVE_IMG)",if=none,id=live0,format=raw \
		-device virtio-blk-pci,drive=live0,bootindex=1 \
		-drive file="$(DISK_IMG)",if=none,id=inst0,format=raw \
		-device virtio-blk-pci,drive=inst0,bootindex=2 \
		-netdev user,id=net0,net=10.0.2.0/24,host=10.0.2.2,dns=10.0.2.3 \
		-device virtio-net-pci,netdev=net0

# GUI + serial.log + qemu.log — reproduce installer, then share the log.
run-debug: prepare-run
	@mkdir -p "$(DEBUG_DIR)"
	@echo "OVMF_CODE=$(OVMF_CODE)"
	@echo "Display:    $(QEMU_DISPLAY)"
	@echo "Serial log: $(SERIAL_LOG)"
	@echo "QEMU log:   $(QEMU_DEBUG_LOG)"
	@echo "Stop QEMU with Ctrl+C, then: tail -80 $(SERIAL_LOG)"
	$(QEMU) \
		-machine q35,accel=kvm:tcg \
		-cpu qemu64 \
		-smp $(QEMU_SMP) \
		-m 1024 \
		$(QEMU_VIDEO_ARGS) \
		-display $(QEMU_DISPLAY) \
		-no-reboot \
		-serial file:$(SERIAL_LOG) \
		-d guest_errors,int,cpu_reset \
		-D $(QEMU_DEBUG_LOG) \
		-drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
		-drive if=pflash,format=raw,file="$(OVMF_VARS_RUN)" \
		-drive file="$(LIVE_IMG)",if=none,id=live0,format=raw \
		-device virtio-blk-pci,drive=live0,bootindex=1 \
		-drive file="$(DISK_IMG)",if=none,id=inst0,format=raw \
		-device virtio-blk-pci,drive=inst0,bootindex=2 \
		-netdev user,id=net0,net=10.0.2.0/24,host=10.0.2.2,dns=10.0.2.3 \
		-device virtio-net-pci,netdev=net0

# Headless: serial.log + qemu.log only (CI / WSL without display).
run-headless-debug: prepare-run
	@mkdir -p "$(DEBUG_DIR)"
	@echo "Serial log: $(SERIAL_LOG)"
	@echo "QEMU log:   $(QEMU_DEBUG_LOG)"
	@echo "Stop QEMU with Ctrl+C, then: tail -80 $(SERIAL_LOG)"
	$(QEMU) \
		-machine q35,accel=tcg \
		-cpu qemu64 \
		-smp $(QEMU_SMP) \
		-m 1024 \
		-display none \
		-no-reboot \
		-serial file:$(SERIAL_LOG) \
		-d guest_errors,int,cpu_reset \
		-D $(QEMU_DEBUG_LOG) \
		-drive if=pflash,format=raw,readonly=on,file="$(OVMF_CODE)" \
		-drive if=pflash,format=raw,file="$(OVMF_VARS_RUN)" \
		-drive file="$(LIVE_IMG)",if=none,id=live0,format=raw \
		-device virtio-blk-pci,drive=live0,bootindex=1 \
		-drive file="$(DISK_IMG)",if=none,id=inst0,format=raw \
		-device virtio-blk-pci,drive=inst0,bootindex=2 \
		-netdev user,id=net0,net=10.0.2.0/24,host=10.0.2.2,dns=10.0.2.3 \
		-device virtio-net-pci,netdev=net0

# Wipe install disk and lay down a clean FAT32 (use after GPT corruption).
install-fresh:
	@rm -f "$(DISK_IMG)"
	@$(MAKE) install

install: all
	$(call check-mtools)
	@mkdir -p "$(DISK_EFI_DIR)" "$(DISK_BOOT_DIR)" "$(RUN_DIR)"
	@cp boot/asdboot.efi              "$(DISK_EFI_DIR)/BOOTX64.EFI"
	@cp kernel/build/asdkernel.bin   "$(DISK_EFI_DIR)/asdkernel.bin"
	@cp kernel/build/asdkernel.bin   "$(DISK_BOOT_DIR)/asdkernel.bin"
	$(call write-asdboot-conf,"$(DISK_EFI_DIR)/asdboot.conf")
	@cp "$(DISK_EFI_DIR)/asdboot.conf"    "$(DISK_BOOT_DIR)/asdboot.conf"
	@if [ ! -f "$(DISK_IMG)" ]; then \
		qemu-img create -f raw "$(DISK_IMG)" 2G >/dev/null; \
		mkfs.vfat -F 32 "$(DISK_IMG)" >/dev/null; \
	else \
		if dd if="$(DISK_IMG)" bs=1 skip=512 count=8 2>/dev/null | grep -aq 'EFI PART'; then \
			echo "  $(DISK_IMG): GPT/OpenASD layout kept (no mkfs)"; \
		elif ! minfo -i "$(DISK_IMG)" :: >/dev/null 2>&1; then \
			mkfs.vfat -F 32 "$(DISK_IMG)" >/dev/null; \
		fi; \
	fi
	@mmd -i "$(DISK_IMG)" ::/EFI ::/EFI/BOOT ::/boot ::/bin ::/sbin 2>/dev/null || true
	@mcopy -o -i "$(DISK_IMG)" "$(DISK_EFI_DIR)/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI
	@mcopy -o -i "$(DISK_IMG)" "$(DISK_EFI_DIR)/asdkernel.bin" ::/EFI/BOOT/asdkernel.bin
	@mcopy -o -i "$(DISK_IMG)" "$(DISK_EFI_DIR)/asdboot.conf" ::/EFI/BOOT/asdboot.conf
	@mcopy -o -i "$(DISK_IMG)" "$(DISK_BOOT_DIR)/asdkernel.bin" ::/boot/asdkernel.bin
	@mcopy -o -i "$(DISK_IMG)" "$(DISK_BOOT_DIR)/asdboot.conf" ::/boot/asdboot.conf
	@mcopy -o -i "$(DISK_IMG)" userland/sh/build/asdsh ::/bin/asdsh
	@mcopy -o -i "$(DISK_IMG)" userland/ws/build/ws ::/bin/ws
	@mcopy -o -i "$(DISK_IMG)" userland/dock/build/dock ::/bin/dock
	@mcopy -o -i "$(DISK_IMG)" userland/term/build/term ::/bin/term
	@mcopy -o -i "$(DISK_IMG)" userland/files/build/files ::/bin/files
	@for b in $(LIVE_BINS); do \
		mcopy -o -i "$(DISK_IMG)" userland/bin/build/$$b ::/bin/$$b; \
	done
	@[ -f userland/hx/build/hx ] && mcopy -o -i "$(DISK_IMG)" userland/hx/build/hx ::/bin/hx || true
	@mcopy -o -i "$(DISK_IMG)" userland/sbin/build/asdlog ::/sbin/asdlog
	@mcopy -o -i "$(DISK_IMG)" userland/sbin/build/netd   ::/sbin/netd
	@printf '#ASDPW1\n' > "$(RUN_DIR)/asdpw1.stub"
	@mcopy -i "$(DISK_IMG)" "$(RUN_DIR)/asdpw1.stub" ::/ASDPW1
	@echo "Installation to $(DISK_IMG) complete."


# -----------------------------------------------------------------------
# usb-image — bootable GPT disk image for writing to USB drives.
#
# Creates a raw disk image with a proper GPT + EFI System Partition (FAT32)
# so UEFI firmware on real hardware can find and boot OpenASD.
#
# Write to USB:
#   Linux:   sudo dd if=build/usb/openasd-1.0.img of=/dev/sdX bs=4M status=progress
#   Windows: use Rufus in "DD Image" mode
# -----------------------------------------------------------------------
usb-image: all
	@mkdir -p "$(USB_DIR)"
	@echo "==> Creating GPT disk image ($(USB_SIZE_MB) MiB)..."
	@dd if=/dev/zero of="$(USB_IMG)" bs=1M count=$(USB_SIZE_MB) 2>/dev/null
	@python3 scripts/make_gpt.py "$(USB_IMG)"
	@echo "==> Formatting ESP (FAT32 at 1 MiB offset)..."
	@mformat -i "$(USB_IMG)@@1M" -F -v "OPENASD" ::
	@mmd    -i "$(USB_IMG)@@1M" ::/EFI ::/EFI/BOOT ::/boot ::/bin ::/sbin
	@echo "==> Copying bootloader and kernel..."
	@mcopy  -o -i "$(USB_IMG)@@1M" "$(EFI_DIR)/BOOTX64.EFI"    ::/EFI/BOOT/BOOTX64.EFI
	@mcopy  -o -i "$(USB_IMG)@@1M" "$(EFI_DIR)/asdkernel.bin"  ::/EFI/BOOT/asdkernel.bin
	@mcopy  -o -i "$(USB_IMG)@@1M" "$(EFI_DIR)/asdboot.conf"   ::/EFI/BOOT/asdboot.conf
	@mcopy  -o -i "$(USB_IMG)@@1M" "$(BOOT_DIR)/asdkernel.bin" ::/boot/asdkernel.bin
	@mcopy  -o -i "$(USB_IMG)@@1M" "$(BOOT_DIR)/asdboot.conf"  ::/boot/asdboot.conf
	@echo "==> Copying userland binaries..."
	@mcopy  -o -i "$(USB_IMG)@@1M" userland/sh/build/asdsh     ::/bin/asdsh
	@mcopy  -o -i "$(USB_IMG)@@1M" userland/ws/build/ws        ::/bin/ws
	@mcopy  -o -i "$(USB_IMG)@@1M" userland/dock/build/dock    ::/bin/dock
	@mcopy  -o -i "$(USB_IMG)@@1M" userland/term/build/term    ::/bin/term
	@for b in $(LIVE_BINS); do \
		mcopy -o -i "$(USB_IMG)@@1M" userland/bin/build/$$b ::/bin/$$b 2>/dev/null || true; \
	done
	@[ -f userland/hx/build/hx ] && mcopy -o -i "$(USB_IMG)@@1M" userland/hx/build/hx ::/bin/hx || true
	@mcopy  -o -i "$(USB_IMG)@@1M" userland/sbin/build/asdlog ::/sbin/asdlog 2>/dev/null || true
	@mcopy  -o -i "$(USB_IMG)@@1M" userland/sbin/build/netd   ::/sbin/netd   2>/dev/null || true
	@echo ""
	@echo "==> $(USB_IMG) ($$(du -h "$(USB_IMG)" | cut -f1))"
	@echo ""
	@echo "Write to USB (Linux):   sudo dd if=\"$(USB_IMG)\" of=/dev/sdX bs=4M status=progress"
	@echo "Write to USB (Windows): use Rufus → DD Image mode"

clean:
	$(MAKE) -C boot clean
	$(MAKE) -C kernel clean
	$(MAKE) -C userland clean
	@rm -rf "$(BUILD_DIR)"
