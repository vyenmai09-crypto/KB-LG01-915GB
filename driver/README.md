# CH34x MPHSI Master 内核驱动

适用于 **CH347T**（Mode 1：UART + SPI + I2C + GPIO）的 Linux 内核模块。加载后会在系统中注册 SPI 主控、I2C 主控和 GPIO 控制器三类设备节点，可被用户态程序（spidev、i2c-dev、libgpiod 等）直接使用。

> 本目录只构建并安装内核模块本身，不涉及上层应用。仓库根目录下的 `tx_sensor.c` 是基于本驱动的 SX1262 LoRa 应用示例，参见根目录 `README.md`。

---

## 目录

- [1. 系统要求](#1-系统要求)
- [2. 编译](#2-编译)
- [3. 安装](#3-安装)
- [4. 加载与卸载](#4-加载与卸载)
- [5. 验证](#5-验证)
- [6. 设备节点](#6-设备节点)
- [7. GPIO 引脚映射](#7-gpio-引脚映射)
- [8. 扩展更多 GPIO](#8-扩展更多-gpio)
- [9. 清理与卸载](#9-清理与卸载)
- [10. 故障排查](#10-故障排查)
- [11. 源码结构](#11-源码结构)

---

## 1. 系统要求

| 项 | 说明 |
|----|------|
| 内核 | Linux 5.x / 6.x（支持 spidev、i2c-dev、gpiolib） |
| 工具 | `gcc`、`make` |
| 头文件 | 当前内核对应的 `linux-headers-$(uname -r)` |
| 权限 | 编译普通用户即可；安装/加载需要 `sudo` |

### 安装依赖

```bash
# Debian / Ubuntu / Raspberry Pi OS
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r)

# CentOS / RHEL
sudo yum install -y gcc make kernel-devel kernel-headers
```

> 若 `linux-headers-$(uname -r)` 找不到，先 `sudo apt update` 或参考发行版文档安装匹配版本的内核头文件。

---

## 2. 编译

```bash
cd driver
make
```

成功后当前目录会生成 `ch34x_mphsi_master.ko`。

```bash
$ ls *.ko
ch34x_mphsi_master.ko
```

---

## 3. 安装

### 方式 A — 一键脚本（推荐）

```bash
sudo ./install.sh
```

脚本流程：`make clean` → `make` → `make install` → `modprobe ch34x_mphsi_master`。

### 方式 B — 手动

```bash
sudo make install        # 复制 .ko 到 /lib/modules/$(uname -r)/kernel/drivers/usb/misc/
sudo depmod -a           # make install 已自动调用，可省略
sudo modprobe ch34x_mphsi_master
```

### 开机自动加载

```bash
echo ch34x_mphsi_master | sudo tee /etc/modules-load.d/ch34x.conf
```

---

## 4. 加载与卸载

```bash
sudo modprobe ch34x_mphsi_master    # 加载（推荐，处理依赖）
sudo modprobe -r ch34x_mphsi_master # 卸载

# Makefile 也提供了直接 insmod/rmmod 的快捷目标（不推荐，仅调试用）
sudo make load
sudo make unload
```

---

## 5. 验证

```bash
# 1. 模块已加载
lsmod | grep ch34x

# 2. 内核日志
sudo dmesg | tail -20

# 3. 设备节点已生成
ls /dev/spidev* /dev/i2c-* /dev/gpiochip*
gpiodetect | grep ch34x
```

`dmesg` 中应能看到类似：

```
ch34x_mphsi_master: probe of x-x:1.0 succeeded
spi-master spiX: registered master
i2c i2c-N: ch34x_mphsi_master I2C adapter
gpiochipN: registered with 3 lines
```

---

## 6. 设备节点

加载驱动并插入 CH347T 后，系统会出现以下节点（具体编号视已有设备而定）：

| 节点 | 协议 | 提供方 | 说明 |
|------|------|--------|------|
| `/dev/ttyACM0` | UART | 内核 `cdc_acm` | CH347T 的 UART 走 USB CDC-ACM，无需本驱动 |
| `/dev/spidev11.0` | SPI 主控 | `ch34x_mphsi_master` | 默认编号 11，跟在树莓派板载 SPI 之后 |
| `/dev/i2c-N` | I2C 主控 | `ch34x_mphsi_master` | 新增的一路 I2C 总线 |
| `/dev/gpiochipN` | GPIO | `ch34x_mphsi_master` | 含 3 条 GPIO 线 |

> 提示：插拔 CH347T 前后对比 `ls /dev/spidev* /dev/i2c-* /dev/gpiochip*` 即可确定本驱动新增的节点编号。

---

## 7. GPIO 引脚映射

CH347T 数据手册定义了 8 个可复用 GPIO（GPIO0~7），但在 Mode 1 下大多被 SPI/I2C/UART 复用。本驱动仅暴露 **3 条** 未被占用的 GPIO 线：

| gpiochip 偏移 | label | 芯片引脚 | 内部 GPIO 编号 | 默认方向 | 中断 |
|---------------|-------|----------|----------------|----------|------|
| 0 | `gpio4` | 15 | 4 | 输出 | ✓ |
| 1 | `gpio6` | 2  | 6 | 输入 | ✓（硬件 IRQ） |
| 2 | `gpio7` | 13 | 7 | 输出 | ✓ |

定义位置：`ch34x_mphsi_master_usb.c` 中的 `ch347t_board_config[]`。

### libgpiod 操作示例

```bash
# 假设 gpiodetect 显示本驱动是 gpiochip14
gpioinfo gpiochip14            # 列出 3 条线
gpioget  gpiochip14 1          # 读 gpio6（输入）
gpioset  gpiochip14 0=1        # gpio4 输出高
gpioset  gpiochip14 2=0        # gpio7 输出低
```

---

## 8. 扩展更多 GPIO

如需启用更多引脚（前提是物理引出且未被其他功能占用）：

1. 编辑 `ch34x_mphsi_master_usb.c` 中的 `ch347t_board_config[]`，新增条目：

   ```c
   { pin, name, gpio_index, GPIO_MODE_xxx, hwirq }
   ```

2. 修改 `ch34x_mphsi.h` 中的 `CH347T_MPHSI_GPIOS` 为新的总数。

3. 重新构建并替换：

   ```bash
   sudo modprobe -r ch34x_mphsi_master
   make clean && make
   sudo make install
   sudo modprobe ch34x_mphsi_master
   ```

---

## 9. 清理与卸载

### 清理编译产物

```bash
make clean
```

会删除 `*.o`、`*.ko`、`*.mod*`、`.*.cmd`、`Module.symvers`、`modules.order`、`.tmp_versions/` 等。

如残留隐藏文件未被清理，可补一条彻底清理：

```bash
rm -rf .tmp_versions *.symvers *.order .*.cmd *.mod.* *.ko *.o
```

### 卸载驱动

```bash
sudo modprobe -r ch34x_mphsi_master   # 先卸载内存中的模块
sudo make uninstall                    # 删除 /lib/modules/.../ 下的 .ko
```

---

## 10. 故障排查

| 现象 | 可能原因 | 解决方法 |
|------|---------|---------|
| `make` 报 `No rule to make target ...build` | 内核头文件未安装或版本不匹配 | `sudo apt install -y linux-headers-$(uname -r)` |
| `insmod` 失败：`Invalid module format` | 头文件版本与运行内核不一致 | 升级或回退到匹配的内核头文件 |
| `modprobe` 失败：`Required key not available` | 启用了 Secure Boot 模块签名校验 | 关闭 Secure Boot，或自签 `.ko` 后导入 MOK |
| `lsmod` 中未出现 `ch34x` | 设备未识别或未加载成功 | `dmesg | tail` 查看 USB 描述符与 probe 日志 |
| 没有 `/dev/spidev11.0` | 未插入 CH347T 或 probe 失败 | 检查 `lsusb | grep 1a86`，再看 `dmesg` |
| `gpiodetect` 没有 `ch34x` | GPIO 子模块注册失败 | `dmesg | grep -i gpio`；通常是内核 gpiolib 未启用 |
| SPI/I2C 性能很差 | 用了过低速率 | 应用层把 SPI 速率设到 2 MHz 及以上；I2C 用标准 100k/400k |
| `permission denied` 访问 `/dev/spidev11.0` | 用户不在 `spi`/`i2c`/`gpio` 组 | `sudo usermod -aG spi,i2c,gpio $USER` 后重新登录 |

### 收集诊断信息

```bash
uname -r
lsusb | grep 1a86
lsmod | grep ch34x
dmesg | grep -i ch34x\|usb\|spi\|i2c\|gpio | tail -40
gpiodetect
ls -l /dev/spidev* /dev/i2c-* /dev/gpiochip*
```

---

## 11. 源码结构

| 文件 | 作用 |
|------|------|
| `ch34x_mphsi_master_usb.c` | USB probe/disconnect、板级配置 `ch347t_board_config[]`、模块入口 |
| `ch34x_mphsi_master_spi.c` | SPI 主控制器实现（注册 `spi_master`） |
| `ch34x_mphsi_master_i2c.c` | I2C 主控制器实现（注册 `i2c_adapter`） |
| `ch34x_mphsi_master_gpio.c` | GPIO 控制器实现（注册 `gpio_chip`） |
| `ch34x_mphsi.h` | 共享头文件，含寄存器/常量/数据结构定义 |
| `Makefile` | 内核模块构建规则（`all`/`modules`/`install`/`uninstall`/`clean`/`load`/`unload`） |
| `install.sh` | 一键编译 + 安装 + 加载脚本 |
| `README.md` | 本说明 |

---

## 许可证

参见仓库根目录 LICENSE（如有）。CH347T 数据手册版权归 WCH（南京沁恒微电子）所有。
