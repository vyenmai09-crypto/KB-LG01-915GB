# CH34x MPHSI Master — Linux Driver + SX1262 LoRa Sensor Tool

This repository bundles two components:

| Component | Directory / File | Purpose |
|-----------|-----------------|---------|
| **CH34x kernel driver** | `driver/` | Exposes CH347T USB bridge as SPI, I2C, and GPIO controllers under Linux |
| **LoRa sensor tool** | `tx_sensor.c` / `Makefile` | Sends and receives 14-byte sensor packets over SX1262 (E22-900M22S) via the CH347 SPI bus |

---

## Table of Contents

1. [Hardware](#1-hardware)
2. [Prerequisites](#2-prerequisites)
3. [Driver Installation](#3-driver-installation)
4. [Device Nodes After Driver Load](#4-device-nodes-after-driver-load)
5. [GPIO Lines Exposed by the Driver](#5-gpio-lines-exposed-by-the-driver)
6. [Building tx_sensor](#6-building-tx_sensor)
7. [Usage](#7-usage)
8. [SensorPacket Wire Format](#8-sensorpacket-wire-format)
9. [LoRa Parameters](#9-lora-parameters)
10. [Output Reference](#10-output-reference)
11. [Design Notes / Pitfalls](#11-design-notes--pitfalls)
12. [Interop with ESP32 + RadioLib](#12-interop-with-esp32--radiolib)
13. [Troubleshooting](#13-troubleshooting)
14. [File List](#14-file-list)

---

## 1. Hardware

| Signal  | Linux device              | Notes |
|---------|--------------------------|-------|
| SPI bus | `/dev/spidev11.0` (CH347) | Mode 0, 2 MHz |
| NRESET  | `/dev/gpiochip0` line 6  | Active-low reset; idle HIGH |
| BUSY    | `/dev/gpiochip14` line 1 | HIGH = chip busy |
| DIO1    | `/dev/gpiochip14` line 2 | Interrupt / TX-done indicator |
| BUZZER  | `/dev/gpiochip0` line 16 | GPIO 16, active HIGH |

> The E22-900M22S module has an on-board, self-powered crystal oscillator.
> **Do NOT** call `SetDio3AsTcxoCtrl`. Doing so causes `XOSC_START_ERR` and prevents transmission.

---

## 2. Prerequisites

### 2.1 Kernel build tools (for the driver)

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r)
```

### 2.2 libgpiod (for tx_sensor)

```bash
sudo apt install -y libgpiod-dev
```

---

## 3. Driver Installation

### Option A — install script (recommended)

```bash
cd driver
sudo chmod +x install.sh
sudo ./install.sh
```

The script runs `make clean && make`, copies the `.ko` into the kernel module tree, runs `depmod -a`, and loads the module with `modprobe`.

### Option B — manual steps

```bash
cd driver

# Build
make

# Install into kernel module tree
sudo make install      # copies to /lib/modules/$(uname -r)/kernel/drivers/usb/misc/

# Load immediately
sudo modprobe ch34x_mphsi_master

# Verify
lsmod | grep ch34x
dmesg | tail -20
```

### Persistent loading on boot

```bash
echo ch34x_mphsi_master | sudo tee /etc/modules-load.d/ch34x.conf
```

### Uninstall / remove

```bash
sudo rmmod ch34x_mphsi_master
cd driver && sudo make uninstall   # removes the .ko file
```

### Clean build artifacts

```bash
cd driver && make clean
```

---

## 4. Device Nodes After Driver Load

Plug in the CH347T USB device, then compare `ls` output before and after:

```bash
ls /dev/spidev* /dev/i2c-* /dev/gpiochip*
```

| Node | Protocol | Provider | Notes |
|------|----------|---------|-------|
| `/dev/ttyACM0` | UART | kernel `cdc_acm` | CH347T UART uses USB CDC-ACM; no extra driver needed |
| `/dev/spidev11.0` | SPI master | `ch34x_mphsi_master` | Controller number 11 follows the Pi built-in SPI |
| `/dev/i2c-N` | I2C master | `ch34x_mphsi_master` | Bus number depends on existing devices |
| `/dev/gpiochipN` | GPIO | `ch34x_mphsi_master` | Contains 3 lines (gpio4 / gpio6 / gpio7) |

Use `gpiodetect` to find the exact `gpiochipN` number for the CH34x chip.

---

## 5. GPIO Lines Exposed by the Driver

CH347T (Mode 1: UART + SPI + I2C) exposes **3 GPIO lines** to the Linux GPIO subsystem:

| gpiochip offset | Label  | Chip pin | Internal GPIO # | Direction | IRQ capable |
|----------------|--------|----------|----------------|-----------|-------------|
| 0 | `gpio4` | 15 | 4 | Output | Yes |
| 1 | `gpio6` | 2  | 6 | Input  | Yes (hardware IRQ) |
| 2 | `gpio7` | 13 | 7 | Output | Yes |

> Other CH347T GPIO pins (GPIO0-3, GPIO5) are either muxed to SPI/I2C/UART functions or not physically exposed.

### Inspect and control

```bash
# List all chips and find the CH34x one
gpiodetect

# Show all 3 lines (replace N with actual chip number)
gpioinfo gpiochipN

# Read gpio6 (input, offset 1)
gpioget gpiochipN 1

# Drive gpio4 high (output, offset 0)
gpioset gpiochipN 0=1

# Drive gpio7 low (output, offset 2)
gpioset gpiochipN 2=0
```

### Adding more GPIO lines

Edit `ch34x_mphsi_master_usb.c` → `ch347t_board_config[]`, add entries of the form:

```c
{ pin, name, gpio_index, GPIO_MODE_xxx, hwirq }
```

Then update `CH347T_MPHSI_GPIOS` in `ch34x_mphsi.h` to match the new count and rebuild:

```bash
cd driver && make && sudo make install && sudo modprobe -r ch34x_mphsi_master && sudo modprobe ch34x_mphsi_master
```

---

## 6. Building tx_sensor

```bash
# From the repository root
make          # produces ./tx_sensor
make clean    # remove binary
make install  # install to /usr/local/bin  (needs sudo)
make uninstall

# Or compile manually
gcc -O2 -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L \
    -o tx_sensor tx_sensor.c -lgpiod
```

---

## 7. Usage

### Global options (must come before the subcommand)

| Option | Description |
|--------|-------------|
| `-q` | Quiet mode: suppress debug output, keep result lines |
| `--help` / `-h` | Print usage summary |

### 7.1 Transmit mode

```bash
# Send one packet with defaults
./tx_sensor tx

# Send one packet with custom values
./tx_sensor tx <deviceId> <temperature> <humidity> <batteryMV> <status>
# Example:
./tx_sensor tx 0x1234 26.7 55.5 3850 0x07

# Send 10 packets, 1000 ms apart
./tx_sensor tx --loop 10 --interval 1000 0x1234 26.7 55.5 3850 0x07

# Quiet loop — only print result lines
./tx_sensor -q tx --loop 5 0x1234 25.0 60.0 3700 0x01
```

### 7.2 Receive mode

```bash
# Continuous RX (Ctrl+C to stop)
./tx_sensor rx

# Receive exactly one packet then exit
./tx_sensor rx --single

# Quiet continuous RX
./tx_sensor -q rx
```

On each successful reception the buzzer on GPIO 16 beeps **3 times** (80 ms on / 80 ms off per beep).

Press **Ctrl+C** at any time for a clean shutdown (SIGINT is caught; the chip is put to standby before exit).

---

## 8. SensorPacket Wire Format

14 bytes, packed, little-endian:

```c
typedef struct __attribute__((packed)) {
    uint16_t deviceId;    // Device identifier
    float    temperature; // Degrees Celsius  (IEEE 754 single)
    float    humidity;    // Relative humidity %  (IEEE 754 single)
    uint16_t batteryMV;  // Battery voltage in mV
    uint8_t  status;      // Status / flag byte
    uint8_t  reserved;    // Always 0
} SensorPacket;           // Total: 14 bytes
```

---

## 9. LoRa Parameters

| Parameter | Value | Notes |
|-----------|-------|-------|
| Frequency | 868 MHz | |
| SF | 9 | Spreading factor |
| BW | 125 kHz (`0x05`) | Bandwidth code |
| CR | 4/7 (`0x03`) | Coding rate |
| Sync word | `0x1424` | Matches RadioLib default |
| Preamble | 8 symbols | |
| CRC | Enabled | |
| Header | Explicit | |
| IQ | Normal (not inverted) | |
| TX power | +22 dBm | HP PA: `paDutyCycle=0x04 hpMax=0x07 deviceSel=0x00` |
| OCP | `0x38` | 140 mA over-current protection |

All values are deliberately aligned with RadioLib's SX1262 defaults so that an unmodified ESP32 + RadioLib sketch can receive packets directly.

---

## 10. Output Reference

### Transmit

```
[TX] elapsed=102ms IRQ=0x0001 STATUS=0x2C mode=2 cmd=6 DevErr=0x0000
[TX 1] OK
[RESULT] TX 1/1 ok
```

| Field | Meaning |
|-------|---------|
| `elapsed` | Time from TX start to TX-done detection (ms) |
| `IRQ` | Interrupt status register (bit 0 = TX_DONE) |
| `STATUS` | Chip status byte (bits [6:4] = operating mode) |
| `mode` | Mode at detection time (2 = STDBY_XOSC, 6 = returned from TX) |
| `DevErr` | Device error register (0 = no errors) |

### Receive

```
[RX #1] DevID:4660 Temp:26.7 Hum:55.5 Bat:3850mV Status:0x07 RSSI:-65 SNR:8.5
```

---

## 11. Design Notes / Pitfalls

1. **SX1262 ≠ SX1261** — The 22 in E22-900M22S means 22 dBm (High-Power PA, SX1262).
   Use `paDutyCycle=0x04 hpMax=0x07 deviceSel=0x00 paLut=0x01`. Using SX1261 values
   results in silent TX failure (IRQ stays 0).

2. **Skip DIO3-TCXO entirely** — The module has a self-powered crystal oscillator.
   Calling `SetDio3AsTcxoCtrl` at any voltage causes `XOSC_START_ERR`; the RF stage
   becomes inoperable. Simply omit that command.

3. **TxClampConfig errata (SX1262 §15.2)** — At powers above +20 dBm, read register
   `0x08D8`, OR with `0x1E`, and write back before every TX. Skipping this causes
   anomalous output power.

4. **CH347 SPI read noise** — The CH347 USB bridge occasionally returns a high bit in
   the first STATUS byte. Mask it: `status = rx[1] & 0x7F`. TX-done detection uses three
   independent criteria (DIO1 level, IRQ bit 0, mode-field change) to be resilient to
   single-byte read errors.

5. **NRESET polarity** — Reset is active-LOW. The idle state must be HIGH
   (`GPIOD_LINE_VALUE_ACTIVE`). Releasing the line as an input or driving it LOW
   keeps the chip in reset.

---

## 12. Interop with ESP32 + RadioLib

On the ESP32 side, the default `SX1262::begin()` parameters match this tool exactly:

```cpp
// Arduino / RadioLib
SX1262 radio = new Module(CS, DIO1, RESET, BUSY);
radio.begin(868.0,   // frequency MHz
            125.0,   // bandwidth kHz
            9,       // SF
            7,       // CR (4/7)
            0x1424,  // sync word
            22,      // TX power dBm
            8,       // preamble length
            1.8,     // TCXO voltage — set to 0 if no TCXO
            false);  // useRegulatorLDO
```

Parse the received byte array into `SensorPacket` (little-endian, packed, 14 bytes).

---

## 13. Troubleshooting

| Symptom | Likely cause | Fix |
|---------|-------------|-----|
| `XOSC_START_ERR` in dmesg / TX fails immediately | DIO3-TCXO erroneously enabled | Ensure `SetDio3AsTcxoCtrl` is never called |
| TX times out, `IRQ=0x0000` | Wrong PA config (SX1261 values used) | Check `paDutyCycle`, `hpMax`, `deviceSel` |
| ESP32 receives nothing | LoRa parameter mismatch | Cross-check every field in §9 |
| Compile error: `gpiod_*` undefined | Missing `libgpiod-dev` | `sudo apt install -y libgpiod-dev` |
| Buzzer silent | GPIO 16 wiring or polarity | Test with `gpioset gpiochip0 16=1` |
| `STATUS` byte looks wrong | CH347 SPI noise | Already handled in code; if persists, check USB cable / hub |
| `insmod` fails / symbol mismatch | Kernel headers version mismatch | `sudo apt install linux-headers-$(uname -r)` then rebuild |
| No `/dev/spidev11.0` after modprobe | Module not loaded | `lsmod | grep ch34x`; check `dmesg` for errors |

---

## 14. File List

| Path | Description |
|------|-------------|
| `driver/ch34x_mphsi_master_usb.c` | USB probe / disconnect, board config, GPIO registration |
| `driver/ch34x_mphsi_master_spi.c` | SPI master controller implementation |
| `driver/ch34x_mphsi_master_i2c.c` | I2C master controller implementation |
| `driver/ch34x_mphsi_master_gpio.c` | GPIO controller implementation |
| `driver/ch34x_mphsi.h` | Shared driver header |
| `driver/Makefile` | Kernel module build rules |
| `driver/install.sh` | One-shot build + install + load script |
| `driver/README.md` | Driver-specific notes (Chinese) |
| `tx_sensor.c` | Single-file SX1262 LoRa sensor TX/RX tool (~750 lines) |
| `Makefile` | Build rules for `tx_sensor` |
| `README.md` | This document |
