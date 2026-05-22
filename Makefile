# UPS HAT E Battery Driver Makefile

MODULE_NAME := ups_hat_battery
SRC := src/$(MODULE_NAME).c
obj-m := src/$(MODULE_NAME).o

KERNELRELEASE ?= $(shell uname -r)
KERNEL_DIR ?= /lib/modules/$(KERNELRELEASE)/build
INSTALL_MOD_PATH ?= /lib/modules/$(KERNELRELEASE)/extra

# ----------------------------------------------------------------------
# Build against running kernel
# ----------------------------------------------------------------------
.PHONY: all
all: module

module:
	@echo "Building $(MODULE_NAME) for kernel $(KERNELRELEASE) ..."
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) modules
	@mv src/$(MODULE_NAME).ko . 2>/dev/null || true

.PHONY: clean
clean:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) clean
	rm -f *.ko *.o modules.order Module.symvers
	rm -f src/*.ko src/*.o src/*.mod src/*.mod.c src/*.mod.o src/.*.cmd

# ----------------------------------------------------------------------
# DKMS
# ----------------------------------------------------------------------
DKMS_NAME := ups-hat-battery
DKMS_VER  := 1.0

.PHONY: dkms_install
dkms_install: module
	@echo "Installing $(DKMS_NAME)-$(DKMS_VER) via DKMS ..."
	install -d /usr/src/$(DKMS_NAME)-$(DKMS_VER)
	cp -r src/ dkms.conf Makefile /usr/src/$(DKMS_NAME)-$(DKMS_VER)/
	dkms add -m $(DKMS_NAME) -v $(DKMS_VER) || true
	dkms build -m $(DKMS_NAME) -v $(DKMS_VER)
	dkms install -m $(DKMS_NAME) -v $(DKMS_VER)

.PHONY: dkms_remove
dkms_remove:
	dkms remove -m $(DKMS_NAME) -v $(DKMS_VER) --all || true
	rm -rf /usr/src/$(DKMS_NAME)-$(DKMS_VER)

# ----------------------------------------------------------------------
# Module load / unload (convenience)
# ----------------------------------------------------------------------
.PHONY: load
load:
	modprobe i2c-dev || true
	insmod $(MODULE_NAME).ko

.PHONY: unload
unload:
	rmmod $(MODULE_NAME) 2>/dev/null || true

# ----------------------------------------------------------------------
# Device tree overlay
# ----------------------------------------------------------------------
.PHONY: dtbo
dtbo:
	dtc -@ -I dts -O dtb -o overlay/ups-hat.dtbo overlay/ups-hat.dts
	@echo "DT overlay compiled: overlay/ups-hat.dtbo"

.PHONY: dtbo_install
dtbo_install: dtbo
	cp overlay/ups-hat.dtbo /boot/firmware/overlays/
	grep -qxF 'dtoverlay=ups-hat' /boot/firmware/config.txt || \
		echo 'dtoverlay=ups-hat' >> /boot/firmware/config.txt
	@echo "DT overlay installed. Reboot to take effect."

# ----------------------------------------------------------------------
# Full install (build + dkms + dt overlay + systemd)
# ----------------------------------------------------------------------
.PHONY: install
install: module dkms_install dtbo_install
	install -D -m 644 systemd/ups-shutdown.service /etc/systemd/system/ups-shutdown.service
	install -D -m 755 scripts/ups_shutdown.py /usr/local/sbin/ups_shutdown.py
	systemctl daemon-reload
	systemctl enable ups-shutdown.service
	@echo ""
	@echo "=============================="
	@echo " UPS HAT E driver installed."
	@echo " Reboot to activate."
	@echo "=============================="

.PHONY: uninstall
uninstall: unload
	systemctl disable ups-shutdown.service 2>/dev/null || true
	rm -f /etc/systemd/system/ups-shutdown.service
	rm -f /usr/local/sbin/ups_shutdown.py
	systemctl daemon-reload
	rm -f /boot/firmware/overlays/ups-hat.dtbo
	sed -i '/^dtoverlay=ups-hat/d' /boot/firmware/config.txt
	$(MAKE) dkms_remove
	@echo "Uninstalled. Reboot to finalize."
