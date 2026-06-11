#!/usr/bin/env python3
"""UPS HAT E — Low-voltage shutdown monitor.

Reads battery data from the kernel power_supply sysfs interface
(no direct I2C access — avoids bus contention with ups_hat_battery.ko).

When all cells drop below LOW_VOL and current is below MIN_CURRENT
for SUSTAIN_COUNT consecutive checks (60 seconds), writes 0x55 to
the UPS shutdown register to allow the UPS to cut power, then
triggers system shutdown via logind.
"""

import os
import time
import subprocess
import sys

SYSFS = "/sys/class/power_supply/ups_battery"
LOW_VOL = 3500          # mV per cell
LOW_PERCENT = 5         # % battery capacity
MIN_CURRENT = 50        # mA
SUSTAIN_COUNT = 30      # 30 × 2s = 60s
CHECK_INTERVAL = 2      # seconds
I2C_BUS = 1
UPS_ADDR = 0x2d


def read_sysfs_attr(name: str) -> int | None:
    """Read an integer from a sysfs power_supply attribute."""
    path = os.path.join(SYSFS, name)
    try:
        with open(path, "r") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


def read_cell_voltage(n: int) -> int | None:
    """Read cell voltage n (1-4) in mV."""
    return read_sysfs_attr(f"cell_voltage_{n}")


def read_current() -> int | None:
    """Read battery current in µA, return mA."""
    val = read_sysfs_attr("current_now")
    if val is None:
        return None
    return val // 1000  # µA → mA


def read_capacity() -> int | None:
    """Read battery capacity in percent (0-100)."""
    return read_sysfs_attr("capacity")


def write_shutdown_register():
    """Write 0x55 to UPS register 0x01 to allow power cut."""
    cmd = f"i2cset -y {I2C_BUS} {UPS_ADDR:#x} 0x01 0x55"
    try:
        subprocess.run(cmd, shell=True, check=True, timeout=5)
        return True
    except subprocess.CalledProcessError:
        return False


def check_i2c_device() -> bool:
    """Verify the UPS I2C device is still present."""
    try:
        result = subprocess.run(
            ["i2cdetect", "-y", "-r", str(I2C_BUS),
             f"{UPS_ADDR:#x}", f"{UPS_ADDR:#x}"],
            capture_output=True, text=True, timeout=5
        )
        return "2d" in result.stdout.lower()
    except subprocess.CalledProcessError:
        return False


def send_warning(seconds_left: int, reason: str):
    """Send desktop notification and wall broadcast about impending shutdown."""
    msg = (f"Battery level critically low! ({reason})\n"
           f"System will auto-shutdown in ~{seconds_left} seconds.\n"
           f"Please connect power adapter immediately.")

    # terminal broadcast (works for all logged-in users, SSH or local)
    try:
        subprocess.run(["wall", msg], timeout=3)
    except Exception:
        pass

    # desktop notification (needs DISPLAY + user DBus)
    try:
        subprocess.run([
            "notify-send", "-u", "critical",
            "-t", "15000",
            "BATTERY LOW - SHUTDOWN IMMINENT", msg
        ], timeout=3, env={
            **os.environ,
            "DISPLAY": ":0",
            "XAUTHORITY": "/home/robotics/.Xauthority",
        })
    except Exception:
        pass


def do_shutdown():
    """Perform the UPS-initiated shutdown sequence."""
    print(f"[{time.strftime('%Y-%m-%d %H:%M:%S')}] "
          "Low voltage sustained — initiating shutdown", file=sys.stderr)

    if not check_i2c_device():
        print("UPS I2C device not detected — forcing shutdown anyway",
              file=sys.stderr)
    else:
        if write_shutdown_register():
            print("Shutdown register written (0x55 → reg 0x01)", file=sys.stderr)
            time.sleep(1)
        else:
            print("Failed to write shutdown register", file=sys.stderr)

    subprocess.run(["loginctl", "poweroff"], check=False)
    # Fallback in case loginctl isn't available
    subprocess.run(["systemctl", "poweroff", "-i"], check=False)


def main():
    low_count = 0

    # Wait for sysfs to appear (kernel module may still be loading)
    waited = 0
    while not os.path.isdir(SYSFS):
        if waited >= 30:
            print("Timeout waiting for ups_battery sysfs. Exiting.",
                  file=sys.stderr)
            sys.exit(1)
        time.sleep(2)
        waited += 2

    print(f"[{time.strftime('%Y-%m-%d %H:%M:%S')}] "
          "UPS shutdown monitor started", file=sys.stderr)

    while True:
        try:
            v1 = read_cell_voltage(1)
            v2 = read_cell_voltage(2)
            v3 = read_cell_voltage(3)
            v4 = read_cell_voltage(4)
            current = read_current()
            capacity = read_capacity()

            # If any read failed, skip this cycle (don't accumulate)
            if None in (v1, v2, v3, v4, current, capacity):
                time.sleep(CHECK_INTERVAL)
                continue

            any_low = (v1 < LOW_VOL or v2 < LOW_VOL or
                       v3 < LOW_VOL or v4 < LOW_VOL or
                       capacity < LOW_PERCENT)

            if any_low and current < MIN_CURRENT:
                low_count += 1
                if low_count == 1:
                    trigger = ("cell voltage < 3500mV" if
                               (v1 < LOW_VOL or v2 < LOW_VOL or v3 < LOW_VOL or v4 < LOW_VOL)
                               else f"capacity < {LOW_PERCENT}%")
                    send_warning(60, trigger)
                remaining = 60 - 2 * low_count
                if remaining > 0:
                    print(f"[{time.strftime('%Y-%m-%d %H:%M:%S')}] "
                          f"Voltage low — shutdown in {remaining}s "
                          f"(cells: {v1}/{v2}/{v3}/{v4}mV, "
                          f"capacity: {capacity}%)",
                          file=sys.stderr)
                if low_count >= SUSTAIN_COUNT:
                    do_shutdown()
                    break  # unreachable, but clean
            else:
                low_count = 0

            time.sleep(CHECK_INTERVAL)

        except Exception as e:
            print(f"Error: {e}", file=sys.stderr)
            time.sleep(CHECK_INTERVAL)


if __name__ == "__main__":
    main()
