# Linux Virtual BMC Hardware Monitor & Watchdog Driver (`vbmc_guardian`)

[![Linux Kernel Driver CI](https://github.com/michael7412541/linux-vbmc-wdt-driver/actions/workflows/kernel-ci.yml/badge.svg)](https://github.com/michael7412541/linux-vbmc-wdt-driver/actions/workflows/kernel-ci.yml)
[![License: GPL v2](https://img.shields.io/badge/License-GPL_v2-green.svg)](LICENSE)

An end-to-end **Linux Kernel Platform Driver + User-Space BMC Health Daemon** simulating a realistic Server Baseboard Management Controller (BMC) / Industrial IPC hardware monitoring and watchdog IP block.

Designed to run **both** on real embedded SoC targets via Device Tree (`ioread32`/`iowrite32` MMIO) **and** on any standard x86_64 Linux PC / Cloud VM with zero physical hardware required via an internal register-accurate hardware simulation engine.

---

## Key Firmware & Linux Kernel Features

- **Linux Device Model & Device Tree (`platform_driver` + `.dts` Overlay)**
  - Matches `"acme,vbmc-guardian"` via `of_match_table` and parses DT properties (`reg`, `timeout-sec`).
  - Automatically instantiates a virtual `platform_device` on x86_64 systems for instant out-of-the-box `insmod` testing.
- **Register-Level Hardware Abstraction (`vbmc_regs.h`)**
  - Models a 64-byte MMIO register bank including **Write-1-to-Clear (W1C)** interrupt status registers (`IRQ_STATUS`) and **Magic Unlock Keys** (`0x5A5AA5A5` / `0x76543210`) for hardware watchdog protection.
- **Top-Half / Bottom-Half Split & Concurrency Control**
  - **Top-Half (`timer_list` in softirq/atomic context):** Samples virtual ADC sensors (board temp, fan RPM, 12V rail), decrements watchdog counter, latches hardware IRQ bits under `spin_lock_irqsave()`, wakes `poll()` waiters, and schedules bottom-half work.
  - **Bottom-Half (`work_struct` in process context):** Executes autonomous firmware failsafe logic (engaging 100% emergency fan PWM boost upon critical thermal trip) and structured kernel logging.
  - **Process Serialization (`struct mutex`):** Protects multi-step `unlocked_ioctl` configuration paths.
- **Multi-Channel User-Kernel Interfaces**
  - **Character Device (`/dev/vbmc0` via `miscdevice`):** Implements `open`, `read`, `unlocked_ioctl` (`_IOR`/`_IOW` typed structs), and **event-driven `poll()` (`wait_queue_head_t`)** for zero-CPU-polling fault notification.
  - **Linux Watchdog Subsystem (`/dev/watchdogX`):** Integrates with `CONFIG_WATCHDOG_CORE` (`devm_watchdog_register_device`), supporting `start`, `stop`, `ping`, `set_timeout`, and `get_timeleft`.
  - **Sysfs Attributes (`/sys/devices/platform/vbmc_guardian*/telemetry/`):** Exposes `temp_mc`, `fan_rpm`, `volt_12v_mv`, and runtime `fault_inject`.
  - **Debugfs Register Dump (`/sys/kernel/debug/vbmc_guardian/regdump`):** Uses `seq_file` to inspect live hexadecimal MMIO registers during bring-up/debugging.
- **Event-Driven User-Space Daemon & CLI (`userspace/`)**
  - `vbmc_daemon`: Sleeps on `poll(/dev/vbmc0)`, reacts immediately to thermal/fan/voltage/bark interrupts, acknowledges W1C IRQ flags, kicks the hardware watchdog, and disarms cleanly on `SIGINT`/`SIGTERM`.
  - `vbmc_ctl`: Diagnostic CLI for reading telemetry, tuning thresholds, and injecting live faults (`overtemp`, `fan`, `uvlo`).

---

## System Architecture

```mermaid
flowchart TB
    subgraph Userspace["User Space"]
        Daemon["vbmc_daemon<br/>(poll + WDT keepalive)"]
        CLI["vbmc_ctl<br/>(Diagnostics & Fault Injection)"]
        SysfsUser["Sysfs / Debugfs Tools<br/>(cat / echo)"]
    end

    subgraph Kernel["Linux Kernel Space (vbmc_guardian.ko)"]
        CharDev["/dev/vbmc0 (miscdevice)<br/>read | unlocked_ioctl | poll"]
        WdtCore["Linux Watchdog Core<br/>/dev/watchdogX"]
        Sysfs["Sysfs Group (telemetry/)<br/>& Debugfs (seq_file regdump)"]
        WQ["Wait Queue (event_wq)<br/>Zero-polling async wakeup"]
        BH["Bottom-Half Workqueue (alert_work)<br/>Autonomous 100% Fan Boost Failsafe"]
        TH["Top-Half Kernel Timer (sim_timer)<br/>Atomic Context + spin_lock_irqsave"]
        RegBank["MMIO Register Abstraction<br/>(ioread32/iowrite32 or 16x32-bit Sim Regs)<br/>W1C IRQ_STATUS | Magic WDT_KEY"]
    end

    Daemon <-->|"poll() / ioctl()"| CharDev
    CLI <-->|"ioctl()"| CharDev
    SysfsUser <--> Sysfs
    CharDev --> RegBank
    WdtCore --> RegBank
    Sysfs --> RegBank
    TH -->|"1 Hz ADC + WDT Tick"| RegBank
    TH -->|"Rising-edge IRQ"| WQ
    WQ -.->|"Wakeup"| CharDev
    TH -->|"schedule_work()"| BH
    BH -->|"Engage VBMC_CTRL_FAN_BOOST"| RegBank
```

---

## Simulated Hardware Register Map (`0x00` – `0x3C`)

| Offset | Register | Access | Description |
| :--- | :--- | :---: | :--- |
| `0x00` | `CHIP_ID` | RO | Silicon ID (`0x56424D43` = `"VBMC"`) |
| `0x04` | `CTRL` | RW | `BIT(0)` Mon En, `BIT(1)` WDT En, `BIT(2)` Emergency Fan Boost, `BIT(3)` Global IRQ En |
| `0x08` | `STATUS` | RO | Live controller status (`READY`, `WDT_RUNNING`, `THERM_TRIP`, `FAN_ALERT`) |
| `0x0C` | `IRQ_MASK` | RW | Interrupt enable mask (`1` = unmasked) |
| `0x10` | `IRQ_STATUS` | **W1C** | Latched pending events (`TEMP_WARN`, `TEMP_CRIT`, `FAN_FAULT`, `VOLT_DROOP`, `WDT_BARK`, `WDT_BITE`) |
| `0x14` | `WDT_LOAD` | RW* | Watchdog timeout reload value in seconds (*requires `WDT_KEY` unlock) |
| `0x18` | `WDT_COUNT` | RO | Current watchdog countdown seconds remaining |
| `0x1C` | `WDT_KEY` | WO | Magic key register (`0x5A5AA5A5` = unlock `WDT_LOAD`, `0x76543210` = reload ping) |
| `0x20` | `TEMP_DATA` | RO | Board temperature in millidegrees Celsius (`38500` = `38.5 °C`) |
| `0x24` | `TEMP_WARN` | RW | Thermal warning threshold (`75000` mC default) |
| `0x28` | `TEMP_CRIT` | RW | Thermal critical trip threshold (`88000` mC default) |
| `0x2C` | `FAN_RPM` | RO | Cooling fan tachometer reading (`3200` RPM nominal, `7800` RPM boost) |
| `0x30` | `VOLT_12V` | RO | Main 12V rail voltage in millivolts (`12050` mV nominal) |
| `0x34` | `FAULT_INJ` | RW | Hardware fault injection register (`OVERTEMP`, `FAN_STALL`, `UVLO_12V`) |
| `0x38` | `BITE_CNT` | RO | Cumulative watchdog bite reset counter |

---

## Quick Start (Ubuntu / Debian / Raspberry Pi OS)

### 1. Install Kernel Headers & Build Everything
```bash
sudo apt-get update
sudo apt-get install -y build-essential kmod device-tree-compiler linux-headers-$(uname -r)

make
```

### 2. Load the Kernel Driver & Inspect Interfaces
```bash
sudo insmod driver/vbmc_guardian.ko initial_timeout=15

# Read character device summary
cat /dev/vbmc0

# Read raw hardware register dump via debugfs
sudo cat /sys/kernel/debug/vbmc_guardian/regdump
```

### 3. Inject an Over-Temperature Fault & Observe Autonomous Mitigation
Open two terminals:
```bash
# Terminal 1: Run event-driven BMC health daemon
sudo ./userspace/vbmc_daemon

# Terminal 2: Inject thermal runaway fault
sudo ./userspace/vbmc_ctl fault overtemp
sleep 3
sudo ./userspace/vbmc_ctl status
sudo ./userspace/vbmc_ctl fault clear
```

### 4. Run Full Automated Integration Test Suite
```bash
sudo make test
```

---

## Repository Structure

```text
├── driver/
│   ├── vbmc_guardian.c           # Linux kernel platform/watchdog/misc/sysfs/debugfs driver
│   ├── vbmc_regs.h               # Hardware MMIO register offsets & bitfield definitions
│   └── Makefile                  # Kbuild out-of-tree module Makefile
├── include/uapi/
│   └── vbmc_ioctl.h              # Shared kernel/userspace IOCTL ABI definitions
├── userspace/
│   ├── vbmc_daemon.c             # Event-driven poll() BMC monitor & watchdog daemon
│   ├── vbmc_ctl.c                # CLI control & fault-injection tool
│   └── Makefile
├── dts/
│   └── vbmc-guardian-overlay.dts # Device Tree Overlay for AST2600 / Embedded ARM
├── tests/
│   └── smoke_test.sh             # End-to-end automated kernel module test script
├── docs/
│   └── INTERVIEW_GUIDE.md        # Detailed firmware/driver study guide & interview Q&A
└── .github/workflows/
    └── kernel-ci.yml             # Builds & live-tests .ko on Ubuntu 22.04 & 24.04 VMs
```

## Study & Interview Guide

See [`docs/INTERVIEW_GUIDE.md`](docs/INTERVIEW_GUIDE.md) for a step-by-step walkthrough of the driver's internals and answers to the top Linux Driver / BMC Firmware interview questions.
