#!/bin/bash
# UPS HAT E — Full installation script
set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
MODULE_NAME="ups_hat_battery"
DKMS_NAME="ups-hat-battery"
DKMS_VER="1.0"

echo -e "${GREEN}========================================${NC}"
echo -e "${GREEN} UPS HAT E Battery Driver Installer${NC}"
echo -e "${GREEN}========================================${NC}"
echo ""

# ---- Check we're on a Raspberry Pi ----
if ! grep -q "Raspberry Pi" /proc/device-tree/model 2>/dev/null; then
    echo -e "${YELLOW}Warning: Not running on a Raspberry Pi.${NC}"
    echo -e "${YELLOW}This driver is designed for Raspberry Pi with I2C enabled.${NC}"
fi

# ---- Check I2C is enabled ----
if ! ls /dev/i2c-1 >/dev/null 2>&1; then
    echo -e "${RED}Error: /dev/i2c-1 not found. Enable I2C first:${NC}"
    echo "  sudo raspi-config  → Interface Options → I2C → Enable"
    echo "  sudo reboot"
    exit 1
fi

# ---- Install build dependencies ----
echo -e "${YELLOW}[1/6] Installing dependencies ...${NC}"
NEED_INSTALL=""
dpkg -s linux-headers-raspi >/dev/null 2>&1 || NEED_INSTALL="$NEED_INSTALL linux-headers-raspi"
dpkg -s dkms >/dev/null 2>&1 || NEED_INSTALL="$NEED_INSTALL dkms"
dpkg -s device-tree-compiler >/dev/null 2>&1 || NEED_INSTALL="$NEED_INSTALL device-tree-compiler"

if [ -n "$NEED_INSTALL" ]; then
    echo "  Installing: $NEED_INSTALL"
    apt-get update -qq
    apt-get install -y $NEED_INSTALL
else
    echo "  All dependencies already installed."
fi

# ---- Build kernel module ----
echo -e "${YELLOW}[2/6] Building kernel module ...${NC}"
cd "$PROJECT_DIR"
make clean 2>/dev/null || true
make module
echo "  Module built: $(ls -lh ${MODULE_NAME}.ko | awk '{print $5, $9}')"

# ---- Install via DKMS ----
echo -e "${YELLOW}[3/6] Installing via DKMS ...${NC}"
if dkms status | grep -q "$DKMS_NAME"; then
    echo "  Removing old DKMS registration ..."
    dkms remove -m "$DKMS_NAME" -v "$DKMS_VER" --all 2>/dev/null || true
    rm -rf "/usr/src/${DKMS_NAME}-${DKMS_VER}"
fi
make dkms_install
echo "  DKMS status: $(dkms status | grep $DKMS_NAME)"

# ---- Build and install device tree overlay ----
echo -e "${YELLOW}[4/6] Installing device tree overlay ...${NC}"
if [ -f "${PROJECT_DIR}/overlay/ups-hat.dts" ]; then
    make dtbo_install
fi

# ---- Install shutdown daemon ----
echo -e "${YELLOW}[5/6] Installing UPS shutdown monitor ...${NC}"
install -D -m 755 "${PROJECT_DIR}/scripts/ups_shutdown.py" /usr/local/sbin/ups_shutdown.py
install -D -m 644 "${PROJECT_DIR}/systemd/ups-shutdown.service" /etc/systemd/system/ups-shutdown.service
systemctl daemon-reload
systemctl enable ups-shutdown.service

# ---- Load the module now (without reboot) via DT overlay method ----
echo -e "${YELLOW}[6/6] Loading module ...${NC}"
if ! lsmod | grep -q "$MODULE_NAME"; then
    # Module should auto-load when DT overlay creates the device.
    # But the overlay takes effect at boot. For immediate use, try
    # instantiating via sysfs (if DT overlay isn't active yet).
    if [ ! -d "/sys/class/power_supply/ups_battery" ]; then
        # Try loading the module and creating the device manually
        modprobe "$MODULE_NAME" 2>/dev/null || true
        # Check if DT overlay already created the device
        if [ ! -d "/sys/bus/i2c/devices/1-002d" ]; then
            echo "  Creating I2C device via sysfs (temporary, DT overlay takes over at boot) ..."
            echo "ups-hat,battery 0x2d" > /sys/bus/i2c/devices/i2c-1/new_device 2>/dev/null || true
            sleep 2
        fi
    fi
fi

# ---- Verify ----
echo ""
echo -e "${GREEN}========================================${NC}"
if [ -d "/sys/class/power_supply/ups_battery" ]; then
    CAP=$(cat /sys/class/power_supply/ups_battery/capacity 2>/dev/null || echo "?")
    STATUS=$(cat /sys/class/power_supply/ups_battery/status 2>/dev/null || echo "?")
    echo -e "${GREEN} Battery detected!${NC}"
    echo "   Capacity: ${CAP}%"
    echo "   Status:   ${STATUS}"
    echo ""
    echo " Try: upower -d | grep -A20 ups"
    echo "      cat /sys/class/power_supply/ups_battery/*"
else
    echo -e "${YELLOW} Battery sysfs not yet available.${NC}"
    echo -e "${YELLOW} This is normal — the DT overlay activates at next boot.${NC}"
fi

echo ""
echo -e "${GREEN} Installation complete.${NC}"
echo -e "${YELLOW} Reboot recommended to fully activate the battery driver.${NC}"
echo ""
echo "After reboot, verify with:"
echo "  upower -d"
echo "  cat /sys/class/power_supply/ups_battery/capacity"
echo ""
echo "To check DKMS status:"
echo "  sudo dkms status"
echo ""
echo "To uninstall:"
echo "  cd ${PROJECT_DIR} && sudo make uninstall"
