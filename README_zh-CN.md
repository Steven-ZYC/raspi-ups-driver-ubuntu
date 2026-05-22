# UPS HAT E 电池驱动 for Raspberry Pi 5

将 UPS HAT E 扩展板注册为 Linux 内核的**原生系统电池**，
使 Ubuntu 24.04、UPower 和 GNOME Shell 能够像显示笔记本电池一样显示 UPS 状态。

---

## 目录

1. [概述](#概述)
2. [硬件](#硬件)
3. [系统架构](#系统架构)
4. [本项目做了什么（以及为什么）](#本项目做了什么以及为什么)
5. [I2C 接口详解](#i2c-接口详解)
6. [Power Supply 属性](#power-supply-属性)
7. [安装](#安装)
8. [验证](#验证)
9. [关机监控服务](#关机监控服务)
10. [DKMS 集成](#dkms-集成)
11. [文件结构](#文件结构)
12. [故障排查](#故障排查)

---

## 概述

UPS HAT E 是树莓派 5 的扩展板，通过 4 节串联锂电池提供**不间断供电**。
板上 MCU 持续采集电压、电流和电量数据，并通过 **I2C**（地址 `0x2d`）以寄存器文件的形式对外暴露。

本项目包含三个核心组件：

| 组件 | 职责 |
|------|------|
| **内核驱动** (`ups_hat_battery.ko`) | 每 2 秒轮询 I2C 寄存器；将数据发布到 Linux `power_supply` 子系统 |
| **设备树覆盖** (`ups-hat.dtbo`) | 告知内核在 GPIO I2C 总线的 `0x2d` 地址上存在一个 `ups-hat,battery` 设备 |
| **关机监控** (`ups_shutdown.py`) | 通过 sysfs 监控电芯电压，在电量极低时触发安全关机 |

驱动加载后，GNOME 的电池图标、`upower -d` 和
`/sys/class/power_supply/ups_battery/` 都会实时反映 UPS 状态。

---

## 硬件

- **扩展板型号**：UPS HAT E（4S 锂电 UPS，适配树莓派 5）
- **连接方式**：GPIO 排针（引脚 3/5 — I2C1 SDA/SCL，外加 5V/GND）
- **I2C 地址**：`0x2d`
- **电池类型**：4 节 18650 串联锂离子电芯
- **板载 MCU**：负责电芯均衡、充放电管理和安全保护

---

## 系统架构

```
┌──────────────────────────────────────────────────────────┐
│                      Raspberry Pi 5                       │
│                                                           │
│  ┌──────────────────────────────────────────────────┐    │
│  │              用户空间                              │    │
│  │                                                   │    │
│  │   GNOME Shell  ◄── UPower ◄── upowerd            │    │
│  │       │                        │                  │    │
│  │       │              /org/freedesktop/UPower/     │    │
│  │       │              devices/battery_ups_battery  │    │
│  │       │                                          │    │
│  │  ┌────▼──────────────────────────────────────┐   │    │
│  │  │  ups_shutdown.py（systemd 服务）            │   │    │
│  │  │  读取 sysfs，必要时写 I2C 关机寄存器        │   │    │
│  │  └───────────────────────────────────────────┘   │    │
│  └────────────────────▲─────────────────────────────┘    │
│                       │ sysfs                             │
│  ┌────────────────────┼─────────────────────────────┐    │
│  │  内核空间           │                             │    │
│  │                    │                             │    │
│  │  ┌─────────────────▼──────────────────────────┐  │    │
│  │  │  power_supply 子系统                        │  │    │
│  │  │  /sys/class/power_supply/ups_battery/      │  │    │
│  │  └─────────────────▲──────────────────────────┘  │    │
│  │                    │                              │    │
│  │  ┌─────────────────┴──────────────────────────┐  │    │
│  │  │  ups_hat_battery.ko（本驱动）               │  │    │
│  │  │  - 2 秒周期轮询（delayed_work）             │  │    │
│  │  │  - I2C 块读取                               │  │    │
│  │  │  - 发布：电量、电压、电流、状态等            │  │    │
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
        │  │  MCU（I2C 从机 @ 0x2d）  │  │
        │  │                          │  │
        │  │  寄存器:                  │  │
        │  │   0x02 — 状态            │  │
        │  │   0x10 — VBUS 遥测       │  │
        │  │   0x20 — 电池数据        │  │
        │  │   0x30 — 各电芯电压       │  │
        │  │   0x01 — 关机命令        │  │
        │  └──────────────────────────┘  │
        │                                │
        │  4S 锂离子电池组                │
        │  (4 × 18650 电芯)              │
        └────────────────────────────────┘
```

核心设计理念：**内核驱动不直接与电池通信**。板载 MCU 负责所有电芯监控、
均衡和保护；驱动只需通过 I2C 轮询 MCU 的寄存器文件，将数据转换为内核
`power_supply` 框架的标准格式即可。

---

## 本项目做了什么（以及为什么）

### 问题

没有本驱动时，UPS HAT 的遥测数据对操作系统是不可见的。你可以用 Python
脚本配合 `i2cget` 来读取，但那只是用户态的权宜之计：没有桌面集成、没有
UPower 支持、没有低电量通知，也无法与系统关机流程优雅配合。

### 解决方案（即本项目的实现）

1. **编写内核驱动** (`src/ups_hat_battery.c`) — 注册为 `POWER_SUPPLY_TYPE_BATTERY`
   设备。内核的 power_supply 子系统正是笔记本电池使用的同一套机制，桌面
   环境天然就能识别和显示。

2. **创建设备树覆盖** (`overlay/ups-hat.dts`) — 内核在启动时自动创建 I2C
   设备实例，无需手动 `echo` 到 `new_device`。

3. **配置 DKMS** (`dkms.conf`) — 内核升级时**自动重新编译**驱动模块，
   无需手动干预。

4. **编写关机监控守护进程** (`scripts/ups_shutdown.py`) — 以 systemd 服务
   运行，通过驱动的 sysfs 接口监控各电芯电压，在电量极低时执行
   `loginctl poweroff` 安全关机。同时写 UPS 关机寄存器，让 HAT 在 Pi
   停机后切断电源。

5. **打包完整安装流程** — Makefile 提供 `install` / `uninstall` 目标，
   一条命令即可完成全部部署。

### 为什么用内核驱动而不是 Python 守护进程？

| 方案 | 桌面集成 | CPU 开销 | 可靠性 | I2C 无竞态 |
|------|---------|---------|--------|-----------|
| Python 轮询 | 无（不是 power_supply） | 每秒唤醒用户态 | 进程可能崩溃 | 需与关机脚本协调 |
| **内核驱动** | **完整（UPower、GNOME）** | **可忽略** | **运行在内核中** | **I2C 总线唯一持有者** |

内核驱动是 I2C 总线的唯一持有者。关机监控脚本通过 **sysfs** 读取数据，
绝不直接访问 I2C，因此不存在总线竞争。

---

## I2C 接口详解

MCU 在 I2C 总线 1、地址 `0x2d` 上呈现一组寄存器。

### 寄存器映射

| 寄存器 | 长度 | 访问 | 内容 |
|--------|------|------|------|
| `0x01` | 1 B | 写 | 关机命令（写 `0x55` 以允许断电） |
| `0x02` | 1 B | 读 | 状态位域（见下文） |
| `0x10` | 6 B | 读 | VBUS 遥测：电压、电流、功率（3× u16 小端序） |
| `0x20` | 12 B | 读 | 电池数据：电压、电流、电量%、剩余容量、TTE、TTF（6× u16 小端序） |
| `0x30` | 8 B | 读 | 各电芯电压 V1–V4（4× u16 小端序） |

### 状态寄存器位定义（`0x02`）

```
Bit 7 — 充电中
Bit 6 — 快充中
Bit 5 — 放电中
```

驱动将这些位映射为 `POWER_SUPPLY_STATUS_CHARGING` /
`POWER_SUPPLY_STATUS_DISCHARGING` / `POWER_SUPPLY_STATUS_NOT_CHARGING`。

### VBUS 遥测（`0x10`，6 字节）

```
偏移  0–1: VBUS 电压 (u16 LE, mV)
      2–3: VBUS 电流 (u16 LE, mA)
      4–5: VBUS 功率 (u16 LE, mW)
```

### 电池数据（`0x20`，12 字节）

```
偏移  0–1:  电池电压       (u16 LE, mV)
      2–3:  电池电流       (s16 LE, mA, 负值表示放电)
      4–5:  电量百分比     (u16 LE, 0–100 %)
      6–7:  剩余容量       (u16 LE, mAh)
      8–9:  剩余放电时间   (u16 LE, 分钟)
     10–11: 充满所需时间   (u16 LE, 分钟)
```

### 电芯电压（`0x30`，8 字节）

```
偏移  0–1: 电芯 1 电压 (u16 LE, mV)
      2–3: 电芯 2 电压 (u16 LE, mV)
      4–5: 电芯 3 电压 (u16 LE, mV)
      6–7: 电芯 4 电压 (u16 LE, mV)
```

---

## Power Supply 属性

驱动通过标准 UPower / sysfs 暴露以下属性：

| 属性 | sysfs 属性名 | 示例值 | 说明 |
|------|-------------|--------|------|
| 状态 | `status` | `Charging` / `Discharging` | 由状态寄存器位推导 |
| 电量 | `capacity` | `85` | 0–100 %，直接来自 MCU |
| 电压 | `voltage_now` | `14850000` | µV（14.85 V，4S 电池组） |
| 电流 | `current_now` | `-1200000` | µA，负值 = 放电 |
| 电荷量 | `charge_now` | `2600000` | µAh 剩余容量 |
| TTE | `time_to_empty_now` | `120` | 放电剩余分钟数 |
| TTF | `time_to_full_now` | `45` | 充满所需分钟数 |
| 最低电压 | `voltage_min_design` | `6300000` | ≈ 2× 3150 mV (µV) |
| 最高电压 | `voltage_max_design` | `16800000` | ≈ 4× 4200 mV (µV) |
| 制造商 | `manufacturer` | `UPS HAT` | |
| 型号 | `model_name` | `UPS HAT E` | |
| 电池技术 | `technology` | `Li-ion` | |

### 自定义 sysfs 属性

除标准 power_supply 属性外，驱动在同一 sysfs 目录下创建了额外的设备属性：

| 属性 | 单位 | 说明 |
|------|------|------|
| `cell_voltage_1` | mV | 电芯 1 电压 |
| `cell_voltage_2` | mV | 电芯 2 电压 |
| `cell_voltage_3` | mV | 电芯 3 电压 |
| `cell_voltage_4` | mV | 电芯 4 电压 |
| `vbus_voltage` | mV | Type-C 输入电压 |
| `vbus_current` | mA | Type-C 输入电流 |
| `vbus_power` | mW | Type-C 输入功率 |

所有属性均为只读（0444）。查看方式：

```bash
ls /sys/class/power_supply/ups_battery/
```

---

## 安装

### 前置条件

- 树莓派 5，运行 Ubuntu 24.04（或 Raspberry Pi OS，已安装内核头文件）
- 已启用 I2C（`sudo raspi-config` → Interface Options → I2C）
- UPS HAT E 已物理连接到 GPIO 排针

### 快速安装

```bash
cd /path/to/ups-hat-battery
sudo make install
```

这一条命令会依次完成：

1. 针对当前运行内核编译驱动模块
2. 注册到 **DKMS**（内核升级时自动重编译）
3. 编译并安装设备树覆盖
4. 安装关机监控 systemd 服务
5. 将 `dtoverlay=ups-hat` 追加到 `/boot/firmware/config.txt`

**重启**以激活设备树覆盖并加载驱动。

### 分步安装

```bash
# 1. 安装依赖
sudo apt-get install linux-headers-raspi dkms device-tree-compiler

# 2. 编译内核模块
make module

# 3. 通过 DKMS 安装
sudo make dkms_install

# 4. 安装设备树覆盖
sudo make dtbo_install

# 5. 安装关机监控
sudo install -D -m 755 scripts/ups_shutdown.py /usr/local/sbin/ups_shutdown.py
sudo install -D -m 644 systemd/ups-shutdown.service /etc/systemd/system/ups-shutdown.service
sudo systemctl daemon-reload
sudo systemctl enable ups-shutdown.service

# 6. 重启
sudo reboot
```

### 卸载

```bash
sudo make uninstall
sudo reboot
```

---

## 验证

### 1. 检查内核模块

```bash
lsmod | grep ups_hat_battery
dmesg | grep ups_hat_battery
```

预期输出：
```
ups_hat_battery: UPS HAT E battery driver registered at 0x2d
```

### 2. 检查 sysfs

```bash
ls /sys/class/power_supply/ups_battery/
cat /sys/class/power_supply/ups_battery/capacity
cat /sys/class/power_supply/ups_battery/status
```

### 3. 检查 UPower

```bash
upower -d | grep -A 20 ups
```

应该能看到 `battery_ups_battery` 设备条目，包含电量、电压和状态字段。

### 4. GNOME 桌面

如果你运行的是 GNOME Shell，系统托盘会出现电池图标，实时显示 UPS
电量。悬停可查看百分比和充放电状态。

---

## 关机监控服务

### 为什么需要

MCU 虽然提供硬件低压保护，但仅依赖它在 Pi 正在写 SD 卡时直接断电是
不安全的。关机监控服务在**硬件保护触发之前**执行有序关机。

### 工作原理

```
ups_shutdown.py（systemd 服务）
        │
        │  每 2 秒读取 /sys/class/power_supply/ups_battery/
        │
        ▼
   4 节电芯电压全部 < 3150 mV？
   电池电流 < 50 mA？
        │
        │  （两个条件同时满足，连续 30 次 = 60 秒）
        ▼
   YES ──► 写 0x55 到 I2C 寄存器 0x01（允许断电）
        │   loginctl poweroff
        │
   NO  ──► 计数器归零，继续监控
```

关键设计决策：

- **读 sysfs 而非直接读 I2C**。内核驱动是 I2C 总线的唯一持有者，关机监控
  通过驱动的 sysfs 接口读取同一份数据，不存在总线竞争。
- **60 秒持续阈值**。防止负载瞬间波动导致的短暂电压下降触发误关机。
- **优雅关机**。使用 `loginctl poweroff`，systemd 先有序停止所有服务，
  再安全停机。

### 服务管理

```bash
sudo systemctl status ups-shutdown.service
sudo journalctl -u ups-shutdown.service -f
```

---

## DKMS 集成

DKMS（动态内核模块支持）确保在树莓派内核包升级时自动重新编译驱动。

```
dkms.conf
─────────────────────────────
PACKAGE_NAME="ups-hat-battery"
PACKAGE_VERSION="1.0"
DEST_MODULE_LOCATION="/kernel/drivers/power/supply"
AUTOINSTALL="yes"
```

内核更新后，DKMS 会在新内核启动前用新的内核头文件重新编译
`ups_hat_battery.ko`，确保模块在重启后立即可用。

查看 DKMS 状态：

```bash
sudo dkms status
```

---

## 文件结构

```
ups-hat-battery/
├── src/
│   └── ups_hat_battery.c       # 内核驱动源码
├── overlay/
│   ├── ups-hat.dts             # 设备树覆盖源码
│   └── ups-hat.dtbo            # 编译产物（make 生成）
├── scripts/
│   ├── install.sh              # 独立交互式安装脚本
│   └── ups_shutdown.py         # 低压关机监控守护进程
├── systemd/
│   └── ups-shutdown.service    # 关机监控 systemd 单元
├── Makefile                    # 编译、DKMS、覆盖、安装目标
├── dkms.conf                   # DKMS 模块注册
└── ups_hat_battery.ko          # 预编译内核模块（当前内核版本）
```

---

## 故障排查

### GNOME / `upower -d` 中没有电池

```bash
# 模块是否加载？
lsmod | grep ups_hat_battery

# I2C 设备是否可见？
i2cdetect -y 1 | grep 2d
# 预期：网格中出现 "2d"（而非 "--"）

# 设备树覆盖是否生效？
dmesg | grep -i ups

# power_supply 是否已注册？
ls /sys/class/power_supply/ups_battery/
```

### 模块编译失败

```bash
# 确认内核头文件版本与运行内核一致
uname -r
dpkg -l | grep linux-headers

# 安装匹配的内核头文件
sudo apt-get install linux-headers-$(uname -r)
```

### 0x2d 地址看不到 I2C 设备

1. 检查 HAT 是否牢固插在 GPIO 排针上
2. 确认 I2C 已启用：`ls /dev/i2c-1`
3. 用 `i2cdetect -y 1` 检查 — 如果显示 `UU` 而非 `2d`，说明已有其他
   驱动占用了该地址
4. 尝试 `sudo i2cdetect -y 1`（I2C 可能需要 root 权限）

### 内核升级后 DKMS 编译失败

```bash
sudo dkms remove -m ups-hat-battery -v 1.0 --all
sudo rm -rf /usr/src/ups-hat-battery-1.0
sudo make dkms_install
```
