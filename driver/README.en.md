# CH34x MPHSI Master — Linux Kernel Driver

Linux kernel module for the **CH347T** USB bridge (Mode 1: UART + SPI + I2C + GPIO).
Once loaded, the module registers an SPI master, an I2C master, and a GPIO controller
that can be accessed from user space via `spidev`, `i2c-dev`, and `libgpiod`.

> This directory only builds and installs the kernel module itself. The `tx_sensor.c`
> in the repository root is an SX1262 LoRa application that uses this driver — see the
> top-level `README.md` for that part.

---

## Table of Contents

- [1. Requirements](#1-requirements)
- [2. Build](#2-build)
- [3. Install](#3-install)
- [4. Load / Unload](#4-load--unload)
- [5. Verify](#5-verify)
- [6. Device Nodes](#6-device-nodes)
- [7. GPIO Pin Mapping](#7-gpio-pin-mapping)
- [8. Adding More GPIO Lines](#8-adding-more-gpio-lines)
- [9. Clean and Uninstall](#9-clean-and-uninstall)
- [10. Troubleshooting](#10-troubleshooting)
- [11. Source Layout](#11-source-layout)

---

## 1. Requirements

| Item | Description |
|------|-------------|
| Kernel | Linux 5.x / 6.x with `spidev`, `i2c-dev`, `gpiolib` enabled |
| Tools | `gcc`, `make` |
| Headers | `linux-headers-$(uname -r)` matching the running kernel |
| Privileges | Building can be done as a normal user; installing/loading needs `sudo` |

### Install dependencies

```bash
# Debian / Ubuntu / Raspberry Pi OS
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r)

# CentOS / RHEL
sudo yum install -y gcc make kernel-devel kernel-headers
```

> If `linux-headers-$(uname -r)` cannot be found, run `sudo apt update` first or
> consult your distribution for the correct headers package.

---

## 2. Build

```bash
cd driver
make
```

On success the current directory contains `ch34x_mphsi_master.ko`:

```bash
$ ls *.ko
ch34x_mphsi_master.ko
```

---

## 3. Install

### Option A — one-shot script (recommended)

```bash
sudo ./install.sh
```

The script runs `make clean` → `make` → `make install` → `modprobe ch34x_mphsi_master`.

### Option B — manual

```bash
sudo make install        # copies .ko to /lib/modules/$(uname -r)/kernel/drivers/usb/misc/
sudo depmod -a           # already invoked by `make install`, optional
sudo modprobe ch34x_mphsi_master
```

### Auto-load at boot

```bash
echo ch34x_mphsi_master | sudo tee /etc/modules-load.d/ch34x.conf
```

---

## 4. Load / Unload

```bash
sudo modprobe ch34x_mphsi_master      # load (recommended; resolves deps)
sudo modprobe -r ch34x_mphsi_master   # unload

# The Makefile also provides shortcuts using insmod/rmmod (debug only)
sudo make load
sudo make unload
```

---

## 5. Verify

```bash
# 1. Module is loaded
lsmod | grep ch34x

# 2. Kernel log
sudo dmesg | tail -20

# 3. Device nodes appeared
ls /dev/spidev* /dev/i2c-* /dev/gpiochip*
gpiodetect | grep ch34x
```

`dmesg` should contain something similar to:

```
ch34x_mphsi_master: probe of x-x:1.0 succeeded
spi-master spiX: registered master
i2c i2c-N: ch34x_mphsi_master I2C adapter
gpiochipN: registered with 3 lines
```

---

## 6. Device Nodes

After loading the driver and plugging in the CH347T, the following nodes appear
(actual numbers depend on existing devices):

| Node | Protocol | Provider | Notes |
|------|----------|----------|-------|
| `/dev/ttyACM0` | UART | kernel `cdc_acm` | CH347T UART uses USB CDC-ACM; this driver is not involved |
| `/dev/spidev11.0` | SPI master | `ch34x_mphsi_master` | Default index 11, after the Pi built-in SPI |
| `/dev/i2c-N` | I2C master | `ch34x_mphsi_master` | New I2C bus |
| `/dev/gpiochipN` | GPIO | `ch34x_mphsi_master` | Contains 3 GPIO lines |

> Tip: compare `ls /dev/spidev* /dev/i2c-* /dev/gpiochip*` before and after plugging
> in the CH347T to identify the new node numbers.

---

## 7. GPIO Pin Mapping

The CH347T datasheet defines 8 multiplexable GPIOs (GPIO0..7), but in Mode 1 most of
them are muxed to SPI/I2C/UART. This driver therefore exposes only **3 unused lines**:

| gpiochip offset | label | Chip pin | Internal GPIO # | Default direction | IRQ |
|-----------------|-------|----------|-----------------|-------------------|-----|
| 0 | `gpio4` | 15 | 4 | Output | Yes |
| 1 | `gpio6` | 2  | 6 | Input  | Yes (hardware IRQ) |
| 2 | `gpio7` | 13 | 7 | Output | Yes |

Defined in `ch34x_mphsi_master_usb.c` as `ch347t_board_config[]`.

### libgpiod examples

```bash
# Suppose gpiodetect shows this driver as gpiochip14
gpioinfo gpiochip14            # list all 3 lines
gpioget  gpiochip14 1          # read gpio6 (input)
gpioset  gpiochip14 0=1        # drive gpio4 high
gpioset  gpiochip14 2=0        # drive gpio7 low
```

---

## 8. Adding More GPIO Lines

To enable additional pins (only meaningful if they are physically broken out and not
muxed to other functions):

1. Edit `ch347t_board_config[]` in `ch34x_mphsi_master_usb.c` and add entries:

   ```c
   { pin, name, gpio_index, GPIO_MODE_xxx, hwirq }
   ```

2. Update `CH347T_MPHSI_GPIOS` in `ch34x_mphsi.h` to the new total.

3. Rebuild and reload:

   ```bash
   sudo modprobe -r ch34x_mphsi_master
   make clean && make
   sudo make install
   sudo modprobe ch34x_mphsi_master
   ```

---

## 9. Clean and Uninstall

### Clean build artifacts

```bash
make clean
```

Removes `*.o`, `*.ko`, `*.mod*`, `.*.cmd`, `Module.symvers`, `modules.order`,
`.tmp_versions/`, etc.

If hidden files remain, force-clean with:

```bash
rm -rf .tmp_versions *.symvers *.order .*.cmd *.mod.* *.ko *.o
```

### Uninstall the driver

```bash
sudo modprobe -r ch34x_mphsi_master   # remove from running kernel
sudo make uninstall                    # delete .ko from /lib/modules/.../
```

---

## 10. Troubleshooting

| Symptom | Likely cause | Fix |
|---------|-------------|-----|
| `make` fails: `No rule to make target ...build` | Kernel headers missing or version mismatch | `sudo apt install -y linux-headers-$(uname -r)` |
| `insmod` fails: `Invalid module format` | Headers do not match running kernel | Reinstall matching headers or boot the matching kernel |
| `modprobe` fails: `Required key not available` | Secure Boot module-signature enforcement | Disable Secure Boot, or self-sign the `.ko` and enroll the MOK |
| `lsmod` shows no `ch34x` | Device not detected or probe failed | `dmesg | tail` to inspect USB descriptor / probe log |
| `/dev/spidev11.0` missing | CH347T not plugged in or probe failed | `lsusb | grep 1a86`, then check `dmesg` |
| `gpiodetect` shows no `ch34x` | GPIO sub-module failed to register | `dmesg | grep -i gpio`; usually means kernel `gpiolib` is disabled |
| Slow SPI/I2C throughput | Frequency too low | Set SPI to >= 2 MHz in user space; use 100k/400k for I2C |
| `permission denied` on `/dev/spidev11.0` | User not in the right group | `sudo usermod -aG spi,i2c,gpio $USER`, then re-login |

### Collect diagnostics

```bash
uname -r
lsusb | grep 1a86
lsmod | grep ch34x
dmesg | grep -i ch34x\|usb\|spi\|i2c\|gpio | tail -40
gpiodetect
ls -l /dev/spidev* /dev/i2c-* /dev/gpiochip*
```

---

## 11. Source Layout

| File | Purpose |
|------|---------|
| `ch34x_mphsi_master_usb.c` | USB probe/disconnect, board config `ch347t_board_config[]`, module entry points |
| `ch34x_mphsi_master_spi.c` | SPI master controller (registers `spi_master`) |
| `ch34x_mphsi_master_i2c.c` | I2C master controller (registers `i2c_adapter`) |
| `ch34x_mphsi_master_gpio.c` | GPIO controller (registers `gpio_chip`) |
| `ch34x_mphsi.h` | Shared header — registers, constants, data structures |
| `Makefile` | Kernel module build rules (`all` / `modules` / `install` / `uninstall` / `clean` / `load` / `unload`) |
| `install.sh` | One-shot build + install + load script |
| `README.md` | Chinese version of this document |
| `README.en.md` | This document |

---

## License

See the LICENSE file at the repository root (if present). CH347T datasheet
copyright belongs to WCH (Nanjing Qinheng Microelectronics).
