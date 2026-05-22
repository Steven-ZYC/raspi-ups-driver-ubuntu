# UPS HAT E Battery Driver for Raspberry Pi 5

A Linux kernel power-supply driver that makes the UPS HAT E add-on board
appear as a **native system battery** in Ubuntu 24.04, UPower, and GNOME
Shell — just like a laptop battery.

---

## Table of Contents

1. [Overview](#overview)
2. [Hardware](#hardware)
3. [Architecture](#architecture)
4. [What This Project Does (and Why)](#what-this-project-does-and-why)
5. [I2C Interface](#i2c-interface)
6. [Power Supply Properties](#power-supply-properties)
7. [Installation](#installation)
8. [Verification](#verification)
9. [Shutdown Monitor](#shutdown-monitor)
10. [DKMS Integration](#dkms-integration)
11. [File Map](#file-map)
12. [Troubleshooting](#troubleshooting)

---

## Overview

The UPS HAT E is a Raspberry Pi 5 add-on board that provides **uninterruptible
power** via 4-series lithium cells. The board has an on-board MCU that constantly
measures voltage, current, and state-of-charge, and exposes those readings over
**I2C** (address `0x2d`) as a set of byte registers.

This project provides three things:

| Component | Role |
|-----------|------|
| **Kernel driver** (`ups_hat_battery.ko`) | Reads I2C registers every 2 seconds; publishes values through the Linux `power_supply` subsystem |
| **Device-tree overlay** (`ups-hat.dtbo`) | Tells the kernel that an I2C device named `ups-hat,battery` lives at `0x2d` on the GPIO I2C bus |
| **Shutdown monitor** (`ups_shutdown.py`) | Watches cell voltages through sysfs and triggers a clean shutdown when the battery is critically low |

Once the driver is loaded, GNOME's battery icon, `upower -d`, and
`/sys/class/power_supply/ups_battery/` all reflect real-time UPS state.

---

## Hardware

- **Board**: UPS HAT E (4S Li-Ion UPS for Raspberry Pi 5)
- **Connection**: GPIO header (pins 3/5 — I2C1 SDA/SCL, plus 5V/GND)
- **I2C address**: `0x2d`
- **Battery**: 4-series 18650 Li-Ion cells
- **MCU on HAT**: Monitors cell balance, charging, and protection

---

## Architecture

```
┌──────────────────────────────────────────────────────────┐
│                      Raspberry Pi 5                       │
│                                                           │
│  ┌──────────────────────────────────────────────────┐    │
│  │              User Space                           │    │
│  │                                                   │    │
│  │   GNOME Shell  ◄── UPower ◄── upowerd            │    │
│  │       │                        │                  │    │
│  │       │              /org/freedesktop/UPower/     │    │
│  │       │              devices/battery_ups_battery  │    │
│  │       │                                          │    │
│  │  ┌────▼──────────────────────────────────────┐   │    │
│  │  │  ups_shutdown.py (systemd service)         │   │    │
│  │  │  Reads sysfs, writes I2C shutdown reg      │   │    │
│  │  └───────────────────────────────────────────┘   │    │
│  └────────────────────▲─────────────────────────────┘    │
│                       │ sysfs                             │
│  ┌────────────────────┼─────────────────────────────┐    │
│  │  Kernel            │                             │    │
│  │                    │                             │    │
│  │  ┌─────────────────▼──────────────────────────┐  │    │
│  │  │  power_supply core                         │  │    │
│  │  │  /sys/class/power_supply/ups_battery/      │  │    │
│  │  └─────────────────▲──────────────────────────┘  │    │
│  │                    │                              │    │
│  │  ┌─────────────────┴──────────────────────────┐  │    │
│  │  │  ups_hat_battery.ko (this driver)          │  │    │
│  │  │  - 2 s poll via delayed_work               │  │    │
│  │  │  - I2C block reads                         │  │    │
│  │  │  - Publishes: capacity, V, I, status, ...  │  │    │
│  │  └─────────────────▲──────────────────────────┘  │    │
│  │                    │ I2C (SMBus)                  │    │
│  └────────────────────┼─────────────────────────────┘    │
│                       │                                  │
│               GPIO 3,5 (SDA,SCL)                         │
└───────────────────────┼──────────────────────────────────┘
                        │
        ┌───────────────▼────────────────┐
        │        UPS HAT E               │
        │  ┌──────────────────────────┐  │
        │  │  MCU (I2C slave @ 0x2d)  │  │
        │  │                          │  │
        │  │  Registers:              │  │
        │  │   0x02 — Status          │  │
        │  │   0x10 — VBUS telemetry  │  │
        │  │   0x20 — Battery data    │  │
        │  │   0x30 — Cell voltages   │  │
        │  │   0x01 — Shutdown cmd    │  │
        │  └──────────────────────────┘  │
        │                                │
        │  4S Li-Ion battery pack        │
        │  (4 × 18650 cells)             │
        └────────────────────────────────┘
```

The key insight: **the kernel driver does not talk to the battery directly**.
The on-board MCU handles all cell monitoring, balancing, and protection; the
driver simply polls the MCU's register file over I2C and translates the values
into the kernel's `power_supply` framework.

---

## What This Project Does (and Why)

### The problem

Without this driver, the UPS HAT's telemetry is invisible to the OS. You might
read it with a Python script and `i2cget`, but that's a user-space hack: no
desktop integration, no UPower, no low-battery notifications, and no graceful
shutdown coordination.

### The solution (what was done)

1. **Wrote a kernel driver** (`src/ups_hat_battery.c`) that registers as a
   `POWER_SUPPLY_TYPE_BATTERY` device. The kernel's power-supply subsystem is
   the same one used by laptop batteries — so desktop environments already know
   how to display it.

2. **Created a device-tree overlay** (`overlay/ups-hat.dts`) so the kernel
   instantiates the I2C device automatically at boot, without manual `echo` to
   `new_device`.

3. **Configured DKMS** (`dkms.conf`) so the module is **automatically rebuilt**
   whenever the kernel is upgraded — no need to recompile by hand.

4. **Wrote a shutdown monitor** (`scripts/ups_shutdown.py`) that runs as a
   systemd service. It watches cell voltages through the driver's sysfs
   interface and performs a clean `loginctl poweroff` when the battery is
   critically low. It also writes to the UPS shutdown register so the HAT can
   cut power after the Pi halts.

5. **Packaged everything** with install/uninstall Makefile targets so the
   complete setup is a single `make install`.

### Why a kernel driver instead of a Python daemon?

| Approach | Desktop integration | CPU cost | Reliability | Race-free I2C |
|----------|--------------------|----------|-------------|----------------|
| Python polling loop | None (no power_supply) | Wakes userspace every N seconds | Process can crash | Must coordinate with shutdown script |
| **Kernel driver** | **Full (UPower, GNOME)** | **Negligible** | **Lives in kernel** | **One owner of the I2C bus** |

The kernel driver is the single owner of the I2C bus. The shutdown monitor
reads through **sysfs** — it never touches I2C directly — so there is no bus
contention.

---

## I2C Interface

The MCU presents a register file at address `0x2d` on I2C bus 1.

### Register map

| Register | Size | Access | Content |
|----------|------|--------|---------|
| `0x01` | 1 B | Write | Shutdown command (write `0x55` to arm power cut) |
| `0x02` | 1 B | Read | Status bitfield (see below) |
| `0x10` | 6 B | Read | VBUS telemetry: voltage, current, power (3× u16 LE) |
| `0x20` | 12 B | Read | Battery data: V, I, SoC%, remaining cap, TTE, TTF (6× u16 LE) |
| `0x30` | 8 B | Read | Per-cell voltages V1–V4 (4× u16 LE) |

### Status register bits (`0x02`)

```
Bit 7 — Charging active
Bit 6 — Fast charge
Bit 5 — Discharging
```

The driver translates these into `POWER_SUPPLY_STATUS_CHARGING`,
`POWER_SUPPLY_STATUS_DISCHARGING`, or `POWER_SUPPLY_STATUS_NOT_CHARGING`.

### VBUS telemetry (`0x10`, 6 bytes)

```
Offset  0–1: VBUS voltage (u16 LE, mV)
        2–3: VBUS current (u16 LE, mA)
        4–5: VBUS power   (u16 LE, mW)
```

### Battery data (`0x20`, 12 bytes)

```
Offset  0–1:  Battery voltage  (u16 LE, mV)
        2–3:  Battery current  (s16 LE, mA, negative = discharging)
        4–5:  State of charge  (u16 LE, 0–100 %)
        6–7:  Remaining cap.   (u16 LE, mAh)
        8–9:  Time to empty    (u16 LE, minutes)
       10–11: Time to full     (u16 LE, minutes)
```

### Cell voltages (`0x30`, 8 bytes)

```
Offset  0–1: Cell 1 voltage (u16 LE, mV)
        2–3: Cell 2 voltage (u16 LE, mV)
        4–5: Cell 3 voltage (u16 LE, mV)
        6–7: Cell 4 voltage (u16 LE, mV)
```

---

## Power Supply Properties

The driver exposes these standard UPower / sysfs properties:

| Property | sysfs attribute | Example value | Notes |
|----------|----------------|---------------|-------|
| Status | `status` | `Charging` / `Discharging` | Derived from status register bits |
| Capacity | `capacity` | `85` | 0–100 %, directly from MCU |
| Voltage | `voltage_now` | `14850000` | µV (14.85 V, 4S pack) |
| Current | `current_now` | `-1200000` | µA, negative = discharge |
| Charge | `charge_now` | `2600000` | µAh remaining |
| TTE | `time_to_empty_now` | `120` | Minutes until empty |
| TTF | `time_to_full_now` | `45` | Minutes until full |
| Min voltage | `voltage_min_design` | `6300000` | ~2× 3150 mV (µV) |
| Max voltage | `voltage_max_design` | `16800000` | ~4× 4200 mV (µV) |
| Manufacturer | `manufacturer` | `UPS HAT` | |
| Model | `model_name` | `UPS HAT E` | |
| Technology | `technology` | `Li-ion` | |

### Custom sysfs attributes

Beyond the standard power_supply properties, the driver creates extra
device attributes under the same sysfs directory:

| Attribute | Unit | Description |
|-----------|------|-------------|
| `cell_voltage_1` | mV | Cell 1 voltage |
| `cell_voltage_2` | mV | Cell 2 voltage |
| `cell_voltage_3` | mV | Cell 3 voltage |
| `cell_voltage_4` | mV | Cell 4 voltage |
| `vbus_voltage` | mV | Type-C input voltage |
| `vbus_current` | mA | Type-C input current |
| `vbus_power` | mW | Type-C input power |

All attributes are read-only (0444). List them with:

```bash
ls /sys/class/power_supply/ups_battery/
```

---

## Installation

### Prerequisites

- Raspberry Pi 5 running Ubuntu 24.04 (or Raspberry Pi OS with kernel headers)
- I2C enabled (`sudo raspi-config` → Interface Options → I2C)
- UPS HAT E physically attached to the GPIO header

### Quick install

```bash
cd /path/to/ups-hat-battery
sudo make install
```

This single command:

1. Builds the kernel module against the running kernel
2. Registers it with **DKMS** (auto-rebuild on kernel updates)
3. Compiles and installs the device-tree overlay
4. Installs the shutdown monitor systemd service
5. Appends `dtoverlay=ups-hat` to `/boot/firmware/config.txt`

**Reboot** to activate the DT overlay and load the driver.

### Install step by step

```bash
# 1. Install dependencies
sudo apt-get install linux-headers-raspi dkms device-tree-compiler

# 2. Build the kernel module
make module

# 3. Install via DKMS
sudo make dkms_install

# 4. Install device tree overlay
sudo make dtbo_install

# 5. Install shutdown monitor
sudo install -D -m 755 scripts/ups_shutdown.py /usr/local/sbin/ups_shutdown.py
sudo install -D -m 644 systemd/ups-shutdown.service /etc/systemd/system/ups-shutdown.service
sudo systemctl daemon-reload
sudo systemctl enable ups-shutdown.service

# 6. Reboot
sudo reboot
```

### Uninstall

```bash
sudo make uninstall
sudo reboot
```

---

## Verification

### 1. Check the kernel module

```bash
lsmod | grep ups_hat_battery
dmesg | grep ups_hat_battery
```

Expected output:
```
ups_hat_battery: UPS HAT E battery driver registered at 0x2d
```

### 2. Check sysfs

```bash
ls /sys/class/power_supply/ups_battery/
cat /sys/class/power_supply/ups_battery/capacity
cat /sys/class/power_supply/ups_battery/status
```

### 3. Check UPower

```bash
upower -d | grep -A 20 ups
```

You should see a device entry for `battery_ups_battery` with capacity,
voltage, and status fields.

### 4. GNOME / desktop

If you are running GNOME Shell, a battery icon appears in the system tray
showing the UPS charge level in real time. Hovering shows percentage and
charge/discharge status.

---

## Shutdown Monitor

### Why it's needed

The MCU provides a hardware low-voltage cutoff, but relying on it alone is
unsafe — the Pi may be mid-write to the SD card when power is cut. The
shutdown monitor provides an orderly shutdown **before** the hardware cutoff
triggers.

### How it works

```
ups_shutdown.py (systemd service)
        │
        │  Reads /sys/class/power_supply/ups_battery/ every 2 s
        │
        ▼
   All 4 cell voltages < 3150 mV?
   Battery current < 50 mA?
        │
        │  (both must be true for 30 consecutive checks = 60 s)
        ▼
   YES ──► Write 0x55 to I2C reg 0x01 (arm power cut)
        │   loginctl poweroff
        │
   NO  ──► Reset counter, continue polling
```

Key design decisions:

- **Reads sysfs, not I2C directly**. The kernel driver is the sole I2C bus
  owner. The shutdown monitor reads the same data through the driver's sysfs
  interface — no bus contention.
- **60-second sustained threshold**. Prevents spurious shutdowns from brief
  voltage sags under load.
- **Graceful shutdown**. Uses `loginctl poweroff` so systemd stops services
  cleanly before halting.

### Service management

```bash
sudo systemctl status ups-shutdown.service
sudo journalctl -u ups-shutdown.service -f
```

---

## DKMS Integration

DKMS (Dynamic Kernel Module Support) ensures the driver is automatically
recompiled whenever the Raspberry Pi kernel package is upgraded.

```
dkms.conf
─────────────────────────────
PACKAGE_NAME="ups-hat-battery"
PACKAGE_VERSION="1.0"
DEST_MODULE_LOCATION="/kernel/drivers/power/supply"
AUTOINSTALL="yes"
```

After a kernel update, DKMS rebuilds `ups_hat_battery.ko` against the new
kernel headers before the reboot completes — the module is ready when the new
kernel boots.

Check DKMS status:

```bash
sudo dkms status
```

---

## File Map

```
ups-hat-battery/
├── src/
│   └── ups_hat_battery.c       # Kernel driver source
├── overlay/
│   ├── ups-hat.dts             # Device tree overlay source
│   └── ups-hat.dtbo            # Compiled overlay (built by make)
├── scripts/
│   ├── install.sh              # Standalone interactive installer
│   └── ups_shutdown.py         # Low-voltage shutdown monitor
├── systemd/
│   └── ups-shutdown.service    # systemd unit for shutdown monitor
├── Makefile                    # Build, DKMS, overlay, install targets
├── dkms.conf                   # DKMS module registration
└── ups_hat_battery.ko          # Pre-built kernel module (for current kernel)
```

---

## Troubleshooting

### No battery in GNOME / `upower -d`

```bash
# Is the module loaded?
lsmod | grep ups_hat_battery

# Is the I2C device present?
i2cdetect -y 1 | grep 2d
# Expected: "2d" appears in the grid (not "--")

# Did the DT overlay take effect?
dmesg | grep -i ups

# Is the power_supply registered?
ls /sys/class/power_supply/ups_battery/
```

### Module fails to build

```bash
# Make sure kernel headers match the running kernel
uname -r
dpkg -l | grep linux-headers

# Install the correct headers
sudo apt-get install linux-headers-$(uname -r)
```

### I2C device not showing at 0x2d

1. Check the HAT is physically seated on the GPIO header
2. Verify I2C is enabled: `ls /dev/i2c-1`
3. Check with `i2cdetect -y 1` — if `UU` appears instead of `2d`, another
   driver already claimed that address
4. Try `sudo i2cdetect -y 1` (I2C may require root)

### DKMS build fails after kernel update

```bash
sudo dkms remove -m ups-hat-battery -v 1.0 --all
sudo rm -rf /usr/src/ups-hat-battery-1.0
sudo make dkms_install
```
