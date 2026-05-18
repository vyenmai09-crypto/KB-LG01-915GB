// tx_sensor.c — SX1262 (E22-900M22S) LoRa TX/RX over CH347 USB-SPI on Raspberry Pi 5
//
// Build:    make           (or: gcc -O2 -Wall -o tx_sensor tx_sensor.c -lgpiod)
//
// Usage:    ./tx_sensor                              # default: RX (Ctrl-C to stop)
//           ./tx_sensor rx [timeout_s]               # RX (0 / omitted = forever)
//           ./tx_sensor tx [id T H mV status]        # send one SensorPacket
//           ./tx_sensor tx --loop N --interval MS    # send N packets periodically
//           ./tx_sensor -q rx                        # quiet mode (errors only)
//
// Hardware:
//   /dev/spidev11.0     CH347 USB-SPI, mode=0, 2 MHz
//   /dev/gpiochip0      line 6  = NRESET (BCM6,  idle HIGH)
//                       line 16 = BUZZER (BCM16, active-HIGH, idle LOW)
//   /dev/gpiochip14     line 1  = BUSY,    line 2 = DIO1   (CH347 GPIO)
//
//   Module: E22-900M22S = SX1262 HP PA (22 dBm). On-board 32 MHz XTAL is
//   self-powered — do NOT enable SetDio3AsTcxoCtrl, otherwise XOSC_START_ERR
//   leaves the PLL locked to RC and RX/TX won't interoperate with peers.
//
// LoRa air parameters (matches RadioLib defaults so an ESP32 + RadioLib peer
// receives without extra configuration):
//   freq=868 MHz, SF9, BW=250 kHz, CR=4/7, sync=0x1424 (private),
//   preamble=8, CRC on, explicit header, IQ normal, payload=14 (SensorPacket).

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/spi/spidev.h>
#include <gpiod.h>

// ---- runtime flags / signal handling ----
#include <signal.h>
static volatile sig_atomic_t g_stop = 0;
static int g_quiet = 0;
static void on_sigint(int sig) { (void)sig; g_stop = 1; }
#define LOG(...)  do { if (!g_quiet) fprintf(stderr, __VA_ARGS__); } while (0)

// ---- pinout / params ----
#define SPI_DEV          "/dev/spidev11.0"
#define SPI_HZ           2000000
#define RPI_CHIP         "/dev/gpiochip0"
#define LINE_NRST        6
#define LINE_BUZZER      16        // BCM16 — active buzzer, HIGH = beep
#define CH347_CHIP       "/dev/gpiochip14"
#define LINE_BUSY        1
#define LINE_DIO1        2

#define RF_FREQ_HZ       868000000UL
#define TX_POWER_DBM     22        // SX1262 HP PA, max +22 dBm
#define SF               9
#define BW_CODE          0x05      // 250 kHz
#define CR_CODE          0x03      // 4/7  (RadioLib default)
#define PREAMBLE_LEN     8
#define SYNC_WORD        0x1424    // private network (RadioLib default)

// ---- SX126x opcodes ----
#define OP_SET_STANDBY              0x80
#define OP_SET_TX                   0x83
#define OP_SET_RX                   0x82
#define OP_SET_REGULATOR_MODE       0x96
#define OP_CALIBRATE                0x89
#define OP_CALIBRATE_IMAGE          0x98
#define OP_SET_PA_CONFIG            0x95
#define OP_WRITE_REGISTER           0x0D
#define OP_READ_REGISTER            0x1D
#define OP_WRITE_BUFFER             0x0E
#define OP_READ_BUFFER              0x1E
#define OP_SET_DIO_IRQ_PARAMS       0x08
#define OP_GET_IRQ_STATUS           0x12
#define OP_CLR_IRQ_STATUS           0x02
#define OP_SET_DIO2_AS_RFSW         0x9D
#define OP_SET_RF_FREQUENCY         0x86
#define OP_SET_PACKET_TYPE          0x8A
#define OP_SET_TX_PARAMS            0x8E
#define OP_SET_MODULATION_PARAMS    0x8B
#define OP_SET_PACKET_PARAMS        0x8C
#define OP_SET_BUFFER_BASE_ADDR     0x8F
#define OP_GET_STATUS               0xC0
#define OP_GET_RX_BUFFER_STATUS     0x13
#define OP_GET_PACKET_STATUS        0x14
#define OP_GET_DEVICE_ERRORS        0x17
#define OP_CLR_DEVICE_ERRORS        0x07

#define REG_OCP_CONFIG              0x08E7
#define REG_LORA_SYNC_MSB           0x0740

#define IRQ_TX_DONE                 0x0001
#define IRQ_RX_DONE                 0x0002
#define IRQ_HEADER_ERR              0x0020
#define IRQ_CRC_ERR                 0x0040
#define IRQ_TIMEOUT                 0x0200
#define IRQ_ALL                     0xFFFF

// ---- SensorPacket (must match Arduino #pragma pack(push,1)) ----
#pragma pack(push, 1)
typedef struct {
    uint16_t deviceId;
    float    temperature;
    float    humidity;
    uint16_t batteryMV;
    uint8_t  status;
    uint8_t  reserved;
} SensorPacket;
#pragma pack(pop)
_Static_assert(sizeof(SensorPacket) == 14, "SensorPacket must be 14 bytes");

// ---- globals ----
static int spi_fd = -1;
static struct gpiod_chip          *rpi_chip   = NULL;
static struct gpiod_chip          *ch347_chip = NULL;
static struct gpiod_line_request  *rst_req    = NULL;
static struct gpiod_line_request  *buzz_req   = NULL;
static struct gpiod_line_request  *busy_req   = NULL;

// ---- timing ----
static void sleep_ms(unsigned ms) {
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}
static void sleep_us(unsigned us) {
    struct timespec t = { us / 1000000, (long)(us % 1000000) * 1000L };
    nanosleep(&t, NULL);
}
static double now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

// ---- gpio helpers (libgpiod v2) ----
static struct gpiod_line_request *
request_output(struct gpiod_chip *chip, unsigned offset,
               enum gpiod_line_value initial, const char *consumer) {
    struct gpiod_line_settings *s = gpiod_line_settings_new();
    if (!s) return NULL;
    gpiod_line_settings_set_direction(s, GPIOD_LINE_DIRECTION_OUTPUT);
    gpiod_line_settings_set_output_value(s, initial);
    struct gpiod_line_config *lc = gpiod_line_config_new();
    gpiod_line_config_add_line_settings(lc, &offset, 1, s);
    struct gpiod_request_config *rc = gpiod_request_config_new();
    gpiod_request_config_set_consumer(rc, consumer);
    struct gpiod_line_request *req = gpiod_chip_request_lines(chip, rc, lc);
    gpiod_request_config_free(rc);
    gpiod_line_config_free(lc);
    gpiod_line_settings_free(s);
    return req;
}
static struct gpiod_line_request *
request_inputs(struct gpiod_chip *chip, const unsigned *offsets, size_t n,
               const char *consumer) {
    struct gpiod_line_settings *s = gpiod_line_settings_new();
    if (!s) return NULL;
    gpiod_line_settings_set_direction(s, GPIOD_LINE_DIRECTION_INPUT);
    struct gpiod_line_config *lc = gpiod_line_config_new();
    gpiod_line_config_add_line_settings(lc, offsets, n, s);
    struct gpiod_request_config *rc = gpiod_request_config_new();
    gpiod_request_config_set_consumer(rc, consumer);
    struct gpiod_line_request *req = gpiod_chip_request_lines(chip, rc, lc);
    gpiod_request_config_free(rc);
    gpiod_line_config_free(lc);
    gpiod_line_settings_free(s);
    return req;
}
static int gpio_busy(void) {
    return gpiod_line_request_get_value(busy_req, LINE_BUSY) == GPIOD_LINE_VALUE_ACTIVE;
}
static int gpio_dio1(void) {
    return gpiod_line_request_get_value(busy_req, LINE_DIO1) == GPIOD_LINE_VALUE_ACTIVE;
}
static void gpio_rst_set(int high) {
    gpiod_line_request_set_value(rst_req, LINE_NRST,
        high ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE);
}
static void gpio_buzzer_set(int high) {
    if (!buzz_req) return;
    gpiod_line_request_set_value(buzz_req, LINE_BUZZER,
        high ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE);
}
static void buzzer_beep(int times, unsigned on_ms, unsigned off_ms) {
    for (int i = 0; i < times; i++) {
        gpio_buzzer_set(1); sleep_ms(on_ms);
        gpio_buzzer_set(0); if (i + 1 < times) sleep_ms(off_ms);
    }
}
// Return true if BUSY went low within timeout_ms (no warning print spam).
static bool wait_busy(unsigned timeout_ms, const char *label) {
    double t0 = now_ms();
    while (gpio_busy()) {
        if (now_ms() - t0 > timeout_ms) {
            fprintf(stderr, "  [WARN] BUSY timeout %ums (%s)\n", timeout_ms, label);
            return false;
        }
        sleep_us(200);
    }
    return true;
}

// ---- SPI ----
static int spi_open(void) {
    spi_fd = open(SPI_DEV, O_RDWR);
    if (spi_fd < 0) { perror("open spi"); return -1; }
    uint8_t mode = 0, bits = 8;
    uint32_t hz = SPI_HZ;
    if (ioctl(spi_fd, SPI_IOC_WR_MODE, &mode) < 0) { perror("WR_MODE"); return -1; }
    if (ioctl(spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0) { perror("WR_BITS"); return -1; }
    if (ioctl(spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &hz) < 0) { perror("WR_HZ"); return -1; }
    return 0;
}
static int spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len) {
    struct spi_ioc_transfer tr = {
        .tx_buf = (uintptr_t)tx,
        .rx_buf = (uintptr_t)rx,
        .len = len,
        .speed_hz = SPI_HZ,
        .bits_per_word = 8,
    };
    int r = ioctl(spi_fd, SPI_IOC_MESSAGE(1), &tr);
    if (r < 0) perror("spi xfer");
    return r;
}

// ---- SX126x command helpers ----
// Send opcode + write-only params (no response read)
static void sx_cmd(uint8_t opcode, const uint8_t *params, size_t n) {
    wait_busy(500, "cmd");
    uint8_t tx[16] = { opcode }, rx[16];
    if (n + 1 > sizeof(tx)) { fprintf(stderr, "params too long\n"); return; }
    if (n) memcpy(tx + 1, params, n);
    spi_xfer(tx, rx, n + 1);
}
static void sx_cmd1(uint8_t op, uint8_t a) { uint8_t p[1]={a}; sx_cmd(op,p,1); }
static void sx_cmd2(uint8_t op, uint8_t a, uint8_t b) { uint8_t p[2]={a,b}; sx_cmd(op,p,2); }
static void sx_cmd3(uint8_t op, uint8_t a, uint8_t b, uint8_t c) { uint8_t p[3]={a,b,c}; sx_cmd(op,p,3); }
static void sx_cmd4(uint8_t op, uint8_t a, uint8_t b, uint8_t c, uint8_t d) { uint8_t p[4]={a,b,c,d}; sx_cmd(op,p,4); }

// GetStatus: response byte at index 1 of [opcode, status]. Strip top bit
// (CH347 occasionally flips it during PA TX).
static uint8_t sx_get_status(void) {
    wait_busy(500, "GetStatus");
    uint8_t tx[2] = { OP_GET_STATUS, 0x00 }, rx[2] = {0};
    spi_xfer(tx, rx, 2);
    return rx[1] & 0x7F;
}

// GetIrqStatus: 6-byte response, walk to find a 16-bit value with bits[15:10]==0
// (SX126x IRQ only uses the low 10 bits). Skips CH347 noise prefix bytes (0xA2).
static uint16_t sx_get_irq_status(void) {
    wait_busy(500, "GetIrq");
    uint8_t tx[8] = { OP_GET_IRQ_STATUS, 0,0,0,0,0,0,0 }, rx[8] = {0};
    spi_xfer(tx, rx, 8);
    // tx[0] is opcode, response starts from index 1; scan for clean IRQ
    for (int i = 1; i + 1 < 8; i++) {
        uint16_t v = ((uint16_t)rx[i] << 8) | rx[i+1];
        if ((v & 0xFC00) == 0) return v;
    }
    return ((uint16_t)rx[1] << 8) | rx[2];
}

static uint16_t sx_get_device_errors(void) {
    wait_busy(500, "GetDevErr");
    uint8_t tx[8] = { OP_GET_DEVICE_ERRORS, 0,0,0,0,0,0,0 }, rx[8] = {0};
    spi_xfer(tx, rx, 8);
    for (int i = 1; i + 1 < 8; i++) {
        uint16_t v = ((uint16_t)rx[i] << 8) | rx[i+1];
        if ((v & 0xFE00) == 0) return v & 0x01FF;
    }
    return (((uint16_t)rx[1] << 8) | rx[2]) & 0x01FF;
}

static void sx_clear_irq(uint16_t mask) { sx_cmd2(OP_CLR_IRQ_STATUS, (mask>>8)&0xFF, mask&0xFF); }
static void sx_clear_dev_err(void)      { sx_cmd2(OP_CLR_DEVICE_ERRORS, 0, 0); }

static void sx_write_register(uint16_t addr, const uint8_t *data, size_t n) {
    wait_busy(500, "WrReg");
    uint8_t tx[64], rx[64];
    if (n + 3 > sizeof(tx)) { fprintf(stderr, "reg write too long\n"); return; }
    tx[0] = OP_WRITE_REGISTER;
    tx[1] = (addr >> 8) & 0xFF;
    tx[2] = addr & 0xFF;
    memcpy(tx + 3, data, n);
    spi_xfer(tx, rx, n + 3);
}

// Read register: opcode + 2 addr bytes + 1 NOP + N data bytes (response shifted by 1)
static void sx_read_register(uint16_t addr, uint8_t *data, size_t n) {
    wait_busy(500, "RdReg");
    uint8_t tx[64] = {0}, rx[64] = {0};
    if (n + 4 > sizeof(tx)) { fprintf(stderr, "reg read too long\n"); return; }
    tx[0] = OP_READ_REGISTER;
    tx[1] = (addr >> 8) & 0xFF;
    tx[2] = addr & 0xFF;
    spi_xfer(tx, rx, n + 4);
    memcpy(data, rx + 4, n);
}

static void sx_write_buffer(uint8_t offset, const uint8_t *data, size_t n) {
    wait_busy(500, "WrBuf");
    uint8_t tx[260], rx[260];
    tx[0] = OP_WRITE_BUFFER;
    tx[1] = offset;
    memcpy(tx + 2, data, n);
    spi_xfer(tx, rx, n + 2);
}

// Read buffer: opcode + offset + 1 NOP + N data bytes; payload starts at rx[3].
static void sx_read_buffer(uint8_t offset, uint8_t *data, size_t n) {
    wait_busy(500, "RdBuf");
    uint8_t tx[260] = {0}, rx[260] = {0};
    if (n + 3 > sizeof(tx)) { fprintf(stderr, "buf read too long\n"); return; }
    tx[0] = OP_READ_BUFFER;
    tx[1] = offset;
    spi_xfer(tx, rx, n + 3);
    memcpy(data, rx + 3, n);
}

// GetRxBufferStatus -> [opcode, status, payloadLen, rxStartPtr]
static void sx_get_rx_buf_status(uint8_t *payload_len, uint8_t *start_ptr) {
    wait_busy(500, "GetRxBuf");
    uint8_t tx[4] = { OP_GET_RX_BUFFER_STATUS, 0,0,0 }, rx[4] = {0};
    spi_xfer(tx, rx, 4);
    if (payload_len) *payload_len = rx[2];
    if (start_ptr)   *start_ptr   = rx[3];
}

// GetPacketStatus (LoRa) -> [opcode, status, rssiPkt, snrPkt, signalRssiPkt]
static void sx_get_pkt_status(int *rssi_dbm, float *snr_db) {
    wait_busy(500, "GetPktStat");
    uint8_t tx[5] = { OP_GET_PACKET_STATUS, 0,0,0,0 }, rx[5] = {0};
    spi_xfer(tx, rx, 5);
    if (rssi_dbm) *rssi_dbm = -((int)rx[2]) / 2;
    if (snr_db)   *snr_db = ((int8_t)rx[3]) / 4.0f;
}

// ---- High-level ops (mirror RadioLib SX126x) ----
static void sx_set_standby_rc(void)   { sx_cmd1(OP_SET_STANDBY, 0x00); }
static void sx_set_packet_lora(void)  { sx_cmd1(OP_SET_PACKET_TYPE, 0x01); }
static void sx_set_dcdc(void)         { sx_cmd1(OP_SET_REGULATOR_MODE, 0x01); }
static void sx_set_buf_base(uint8_t tx, uint8_t rx) { sx_cmd2(OP_SET_BUFFER_BASE_ADDR, tx, rx); }
static void sx_set_dio2_as_rfsw(void) { sx_cmd1(OP_SET_DIO2_AS_RFSW, 0x01); }
static void sx_calibrate(uint8_t mask) {
    sx_cmd1(OP_CALIBRATE, mask);
    sleep_ms(5);
    wait_busy(5000, "calibrate");
}
static void sx_calibrate_image(uint32_t freq) {
    uint8_t f1, f2;
    if      (freq > 900000000) { f1=0xE1; f2=0xE9; }
    else if (freq > 850000000) { f1=0xD7; f2=0xDB; }
    else if (freq > 770000000) { f1=0xC1; f2=0xC5; }
    else if (freq > 460000000) { f1=0x75; f2=0x81; }
    else                       { f1=0x6B; f2=0x6F; }
    sx_cmd2(OP_CALIBRATE_IMAGE, f1, f2);
    sleep_ms(5);
    wait_busy(2000, "cal_image");
}
static void sx_set_rf_freq(uint32_t hz) {
    // rf = hz * 2^25 / 32_000_000  =  hz / 0.953674...
    uint64_t rf = ((uint64_t)hz << 25) / 32000000UL;
    sx_cmd4(OP_SET_RF_FREQUENCY,
            (rf >> 24) & 0xFF, (rf >> 16) & 0xFF,
            (rf >>  8) & 0xFF,  rf        & 0xFF);
}
static void sx_set_pa_sx1262_22dBm(void) {
    // RadioLib SX1262 22dBm path: paDutyCycle=0x04, hpMax=0x07, deviceSel=0x00, paLut=0x01
    // (E22-900M22S uses SX1262 HP PA, not SX1261 LP PA.)
    sx_cmd4(OP_SET_PA_CONFIG, 0x04, 0x07, 0x00, 0x01);
}
static void sx_set_tx_params(int8_t dbm, uint8_t ramp) {
    sx_cmd2(OP_SET_TX_PARAMS, (uint8_t)dbm, ramp);
}
static void sx_set_mod_params(uint8_t sf, uint8_t bw, uint8_t cr, uint8_t ldro) {
    sx_cmd4(OP_SET_MODULATION_PARAMS, sf, bw, cr, ldro);
}
static void sx_set_packet_params(uint16_t preamble, uint8_t hdr_type,
                                 uint8_t payload_len, uint8_t crc, uint8_t iq) {
    uint8_t p[6] = {
        (preamble >> 8) & 0xFF, preamble & 0xFF,
        hdr_type & 0x01, payload_len, crc & 0x01, iq & 0x01,
    };
    sx_cmd(OP_SET_PACKET_PARAMS, p, 6);
}
static void sx_set_dio_irq(uint16_t irq, uint16_t dio1) {
    uint8_t p[8] = {
        (irq>>8)&0xFF, irq&0xFF,
        (dio1>>8)&0xFF, dio1&0xFF,
        0,0, 0,0,
    };
    sx_cmd(OP_SET_DIO_IRQ_PARAMS, p, 8);
}
static void sx_set_lora_sync(uint16_t sw) {
    uint8_t b[2] = { (sw>>8)&0xFF, sw&0xFF };
    sx_write_register(REG_LORA_SYNC_MSB, b, 2);
}
static void sx_set_ocp(uint8_t ocp) {
    sx_write_register(REG_OCP_CONFIG, &ocp, 1);
}
static void sx_set_tx(uint32_t timeout_steps) {
    sx_cmd3(OP_SET_TX,
            (timeout_steps>>16)&0xFF, (timeout_steps>>8)&0xFF, timeout_steps&0xFF);
}
static void sx_set_rx(uint32_t timeout_steps) {
    // 0x000000 = single mode, no timeout; 0xFFFFFF = continuous RX
    sx_cmd3(OP_SET_RX,
            (timeout_steps>>16)&0xFF, (timeout_steps>>8)&0xFF, timeout_steps&0xFF);
}

// ---- reset (mirror Python: idle HIGH, pulse HIGH→LOW 1ms→HIGH 50ms→LOW 20ms)
static void sx_reset(void) {
    gpio_rst_set(0);                // LOW pulse start (asserted)
    sleep_ms(1);
    gpio_rst_set(1);                // HIGH for 50ms
    sleep_ms(50);
    gpio_rst_set(0);                // back to LOW
    sleep_ms(20);
    wait_busy(500, "after reset");
}

// ---- begin (calibration + LoRa setup) ----
static int sx_begin(void) {
    sx_reset();

    // Probe: status should not be 0x00 / 0x7F / 0xFF (which mean MISO not driven)
    uint8_t s = sx_get_status();
    LOG("[BEGIN] probe STATUS=0x%02X\n", s);
    if (s == 0x00 || s == 0x7F) {
        sleep_ms(50);
        sx_reset();
        s = sx_get_status();
        LOG("[BEGIN] re-probe STATUS=0x%02X\n", s);
    }

    LOG("[BEGIN] standby(RC)\n");
    sx_set_standby_rc();

    // The E22-900M22S 32 MHz XTAL is self-powered. Enabling SetDio3AsTcxoCtrl
    // (at any voltage) leaves DevErr bit 5 = XOSC_START_ERR set and the PLL
    // running off RC, so RX/TX won't interoperate with peers. We skip it.
    LOG("[BEGIN] (skip DIO3->TCXO; using default XTAL path)\n");
    sx_clear_dev_err();

    LOG("[BEGIN] full calibrate\n");
    sx_calibrate(0x7F);
    sleep_ms(10);
    uint16_t err = sx_get_device_errors();
    LOG("[BEGIN] DevErr after calibrate = 0x%04X\n", err);
    if (err & 0x0020)
        fprintf(stderr, "[BEGIN] WARNING: XOSC_START_ERR — TCXO/XTAL issue.\n");
    if (err) sx_clear_dev_err();

    LOG("[BEGIN] regulator = DC-DC\n");
    sx_set_dcdc();

    LOG("[BEGIN] buffer base 0/0\n");
    sx_set_buf_base(0, 0);

    LOG("[BEGIN] packet type = LoRa\n");
    sx_set_packet_lora();

    LOG("[BEGIN] calibrate image @%.1f MHz\n", RF_FREQ_HZ / 1e6);
    sx_calibrate_image(RF_FREQ_HZ);

    LOG("[BEGIN] RF freq = %.3f MHz\n", RF_FREQ_HZ / 1e6);
    sx_set_rf_freq(RF_FREQ_HZ);

    LOG("[BEGIN] PA config (SX1262 HP, target %d dBm)\n", TX_POWER_DBM);
    sx_set_pa_sx1262_22dBm();
    sx_set_tx_params(TX_POWER_DBM, 0x04);

    LOG("[BEGIN] modulation SF%d BW=0x%02X CR=0x%02X\n", SF, BW_CODE, CR_CODE);
    sx_set_mod_params(SF, BW_CODE, CR_CODE, 0);

    LOG("[BEGIN] sync word = 0x%04X\n", SYNC_WORD);
    sx_set_lora_sync(SYNC_WORD);

    LOG("[BEGIN] OCP = 140 mA (0x38)\n");
    sx_set_ocp(0x38);
    // SX1262 high-power errata (datasheet 15.2): TxClampConfig (0x08D8)
    // bits[4:1] must be 0xF for output power above +20 dBm.
    {
        uint8_t v = 0;
        sx_read_register(0x08D8, &v, 1);
        v |= 0x1E;
        sx_write_register(0x08D8, &v, 1);
        LOG("[BEGIN] TxClamp 0x08D8 -> 0x%02X\n", v);
    }

    LOG("[BEGIN] DIO2 -> RF switch\n");
    sx_set_dio2_as_rfsw();

    s = sx_get_status();
    err = sx_get_device_errors();
    LOG("[BEGIN] DONE STATUS=0x%02X mode=%d cmd=%d DevErr=0x%04X\n",
        s, (s>>4)&0x07, (s>>1)&0x07, err);
    return 0;
}

// ---- transmit ----
static int sx_transmit(const uint8_t *payload, size_t len, double timeout_s) {
    if (len > 255) return -1;

    // Do NOT issue SetStandby(STDBY_RC) here — doing so retriggers TCXO
    // start and can leave DevErr=XOSC_START_ERR before SetTx.
    sx_clear_dev_err();
    sleep_ms(2);
    {
        uint16_t pre_err = sx_get_device_errors();
        if (pre_err) LOG("[TX] pre-tx DevErr=0x%04X (cleared)\n", pre_err);
        sx_clear_dev_err();
    }

    sx_set_packet_params(PREAMBLE_LEN, 0 /* explicit */, len, 1 /* CRC on */, 0 /* IQ */);

    uint16_t irq_mask = IRQ_TX_DONE | IRQ_TIMEOUT;
    sx_set_dio_irq(irq_mask, irq_mask);
    sx_clear_irq(IRQ_ALL);
    sx_write_buffer(0, payload, len);

    uint8_t s = sx_get_status();
    LOG("[TX] pre-SetTx STATUS=0x%02X mode=%d cmd=%d\n",
        s, (s>>4)&0x07, (s>>1)&0x07);

    double t0 = now_ms();
    sx_set_tx(0);

    bool in_tx = false;
    uint16_t irq = 0;
    while ((now_ms() - t0) / 1000.0 < timeout_s) {
        if (g_stop) break;
        sleep_ms(5);
        if (gpio_dio1()) {
            irq = sx_get_irq_status();
            if (irq & irq_mask) { LOG("[TX] DIO1 high, IRQ=0x%04X\n", irq); break; }
        }
        s = sx_get_status();
        uint8_t mode = (s >> 4) & 0x07;
        uint8_t cmd  = (s >> 1) & 0x07;
        if (mode == 6) in_tx = true;
        else if (in_tx && mode != 6 && mode != 0) {
            LOG("[TX] mode left TX (mode=%d) -> TxDone inferred\n", mode);
            irq = IRQ_TX_DONE; break;
        }
        // SX126x cmd status 5 = "Command TX done" (persistent after TX completes
        // even if we missed the mode==6 transition due to CH347 SPI noise).
        if (cmd == 5 && (mode == 2 || mode == 3)) {
            LOG("[TX] cmd=5 (Command TX done) mode=%d -> TxDone\n", mode);
            irq = IRQ_TX_DONE; break;
        }
    }
    double elapsed = now_ms() - t0;
    if (irq == 0) irq = sx_get_irq_status();
    s = sx_get_status();
    uint16_t err = sx_get_device_errors();
    LOG("[TX] elapsed=%.0fms IRQ=0x%04X STATUS=0x%02X mode=%d cmd=%d DevErr=0x%04X\n",
        elapsed, irq, s, (s>>4)&0x07, (s>>1)&0x07, err);
    sx_clear_irq(IRQ_ALL);
    return (irq & IRQ_TX_DONE) ? 0 : -1;
}

// ---- receive ----
// timeout_s == 0 means continuous RX (wait forever for one packet).
static int sx_receive(uint8_t *out_buf, size_t buf_size, size_t *out_len,
                     int *out_rssi, float *out_snr, double timeout_s) {
    sx_clear_dev_err();
    // Set max payload to 255 so we receive whatever the TX sent (explicit header).
    sx_set_packet_params(PREAMBLE_LEN, 0 /* explicit */, 255, 1 /* CRC on */, 0 /* IQ */);

    uint16_t irq_mask = IRQ_RX_DONE | IRQ_TIMEOUT | IRQ_CRC_ERR | IRQ_HEADER_ERR;
    sx_set_dio_irq(irq_mask, irq_mask);
    sx_clear_irq(IRQ_ALL);

    bool continuous = (timeout_s <= 0.0);
    sx_set_rx(continuous ? 0xFFFFFFu : 0u);  // continuous or single (no timeout)
    LOG("[RX] Listening (%s)...\n", continuous ? "continuous" : "single");

    double t0 = now_ms();
    uint16_t irq = 0;
    while (1) {
        if (g_stop) {
            fprintf(stderr, "[RX] interrupted by user\n");
            return -8;
        }
        if (!continuous && (now_ms() - t0) / 1000.0 >= timeout_s) {
            fprintf(stderr, "[RX] host-side timeout %.1fs\n", timeout_s);
            return -2;
        }
        sleep_ms(5);
        if (gpio_dio1()) {
            irq = sx_get_irq_status();
            if (irq & irq_mask) break;
        }
    }
    double elapsed = now_ms() - t0;
    sx_clear_irq(IRQ_ALL);

    fprintf(stderr, "[RX] elapsed=%.0fms IRQ=0x%04X\n", elapsed, irq);
    if (irq & IRQ_TIMEOUT)    { fprintf(stderr, "[RX] radio timeout\n");  return -3; }
    if (irq & IRQ_CRC_ERR)    { fprintf(stderr, "[RX] CRC error\n");      return -4; }
    if (irq & IRQ_HEADER_ERR) { fprintf(stderr, "[RX] Header error\n");   return -5; }
    if (!(irq & IRQ_RX_DONE)) { fprintf(stderr, "[RX] no RX_DONE\n");     return -6; }

    uint8_t plen = 0, sptr = 0;
    sx_get_rx_buf_status(&plen, &sptr);
    if (plen == 0 || plen > buf_size) {
        fprintf(stderr, "[RX] payload len out of range: %u\n", plen);
        return -7;
    }
    sx_read_buffer(sptr, out_buf, plen);
    if (out_len) *out_len = plen;
    sx_get_pkt_status(out_rssi, out_snr);
    return 0;
}

// ---- main ----
static void cleanup(void) {
    if (busy_req)   gpiod_line_request_release(busy_req);
    if (buzz_req)   { gpio_buzzer_set(0); gpiod_line_request_release(buzz_req); }
    if (rst_req)    gpiod_line_request_release(rst_req);
    if (ch347_chip) gpiod_chip_close(ch347_chip);
    if (rpi_chip)   gpiod_chip_close(rpi_chip);
    if (spi_fd >= 0) close(spi_fd);
}

static void usage(const char *p0) {
    fprintf(stderr,
        "Usage:\n"
        "  %s [-q] [rx|tx] [args...]\n"
        "\n"
        "  (no args)                          ≡ rx                (Ctrl-C to stop)\n"
        "  rx [timeout_s]                     receive forever; per-packet timeout\n"
        "                                       0 / omitted = no timeout\n"
        "  tx [id T H mV status]              send one SensorPacket\n"
        "  tx --loop N --interval MS [args]   send N packets every MS ms\n"
        "\n"
        "  -q                                 quiet (errors and parsed lines only)\n"
        "\n"
        "Examples:\n"
        "  %s rx\n"
        "  %s tx 0x1234 26.7 55.5 3850 0x07\n"
        "  %s tx --loop 10 --interval 2000 0x1234 25.0 60.0 3700 0x01\n",
        p0, p0, p0, p0);
}

static int hw_init(void) {
    rpi_chip = gpiod_chip_open(RPI_CHIP);
    if (!rpi_chip) { fprintf(stderr, "open %s: %s\n", RPI_CHIP, strerror(errno)); return 1; }
    ch347_chip = gpiod_chip_open(CH347_CHIP);
    if (!ch347_chip) { fprintf(stderr, "open %s: %s\n", CH347_CHIP, strerror(errno)); return 1; }

    // NRESET on Pi BCM6, idle HIGH
    rst_req = request_output(rpi_chip, LINE_NRST, GPIOD_LINE_VALUE_ACTIVE, "tx_sensor_rst");
    if (!rst_req) { fprintf(stderr, "request NRESET failed: %s\n", strerror(errno)); return 1; }
    // Buzzer on Pi BCM16, idle LOW (active-high)
    buzz_req = request_output(rpi_chip, LINE_BUZZER, GPIOD_LINE_VALUE_INACTIVE, "tx_sensor_buzz");
    if (!buzz_req) {
        fprintf(stderr, "request BUZZER failed: %s (continuing without buzzer)\n",
                strerror(errno));
    }
    // BUSY + DIO1 inputs on CH347
    unsigned ins[2] = { LINE_BUSY, LINE_DIO1 };
    busy_req = request_inputs(ch347_chip, ins, 2, "tx_sensor_in");
    if (!busy_req) { fprintf(stderr, "request BUSY/DIO1 failed: %s\n", strerror(errno)); return 1; }

    if (spi_open() < 0) return 1;
    if (sx_begin() < 0) { fprintf(stderr, "sx_begin failed\n"); return 2; }
    return 0;
}

static int do_tx(int argc, char **argv) {
    SensorPacket pkt = {
        .deviceId    = 0x0001,
        .temperature = 25.5f,
        .humidity    = 60.0f,
        .batteryMV   = 3700,
        .status      = 0x01,
        .reserved    = 0,
    };
    int loop_n = 1;
    int interval_ms = 1000;
    int positional = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--loop") == 0 && i + 1 < argc) {
            loop_n = atoi(argv[++i]);
            if (loop_n <= 0) loop_n = 1;
        } else if (strcmp(a, "--interval") == 0 && i + 1 < argc) {
            interval_ms = atoi(argv[++i]);
            if (interval_ms < 0) interval_ms = 0;
        } else {
            switch (positional++) {
                case 0: pkt.deviceId    = (uint16_t)strtoul(a, NULL, 0); break;
                case 1: pkt.temperature = (float)atof(a); break;
                case 2: pkt.humidity    = (float)atof(a); break;
                case 3: pkt.batteryMV   = (uint16_t)strtoul(a, NULL, 0); break;
                case 4: pkt.status      = (uint8_t)strtoul(a, NULL, 0); break;
                default: fprintf(stderr, "tx: extra argument: %s\n", a); return 1;
            }
        }
    }

    int success = 0;
    for (int i = 0; i < loop_n && !g_stop; i++) {
        LOG("[PAYLOAD #%d/%d] id=%u T=%.1fC H=%.1f%% V=%umV st=0x%02X\n",
            i + 1, loop_n, pkt.deviceId, pkt.temperature, pkt.humidity,
            pkt.batteryMV, pkt.status);

        int rc = sx_transmit((const uint8_t *)&pkt, sizeof(pkt), 6.0);
        if (rc == 0) { success++; printf("[TX %d] OK\n", i + 1); }
        else         {            printf("[TX %d] FAIL\n", i + 1); }
        fflush(stdout);

        if (i + 1 < loop_n && !g_stop && interval_ms > 0) {
            // Vary the simulated payload a little so peers can see distinct frames.
            pkt.temperature += 0.1f;
            sleep_ms(interval_ms);
        }
    }
    fprintf(stderr, "[RESULT] TX %d/%d ok\n", success, loop_n);
    return (success == loop_n) ? 0 : 3;
}

static int do_rx(int argc, char **argv) {
    // RX is continuous by default. A positive timeout_s caps how long we wait
    // for *each* packet. With timeout 0 we block forever (Ctrl-C to stop).
    double timeout_s = 0.0;
    if (argc >= 1) timeout_s = atof(argv[0]);

    LOG("[RX] Mode: %s. Press Ctrl-C to stop.\n",
        timeout_s > 0 ? "per-packet timeout" : "forever");

    int rx_count = 0;
    while (!g_stop) {
        uint8_t buf[255];
        size_t  plen = 0;
        int     rssi = 0;
        float   snr  = 0;

        int rc = sx_receive(buf, sizeof(buf), &plen, &rssi, &snr, timeout_s);
        if (rc == -8) break;             // SIGINT
        if (rc != 0) {
            // -2 host timeout, -3 radio timeout, -4 CRC, -5 header, -6 nodone, -7 len
            fprintf(stderr, "[RX] error rc=%d, retrying...\n", rc);
            sleep_ms(50);
            continue;
        }

        rx_count++;
        LOG("[RX] frame #%d  %zu bytes  RSSI=%d dBm  SNR=%.1f dB  hex=",
            rx_count, plen, rssi, snr);
        if (!g_quiet) {
            for (size_t i = 0; i < plen; i++) fprintf(stderr, "%02x", buf[i]);
            fprintf(stderr, "\n");
        }

        if (plen == sizeof(SensorPacket)) {
            SensorPacket pkt;
            memcpy(&pkt, buf, sizeof(pkt));
            printf("[RX #%d] DevID:%u  Temp:%.1f  Hum:%.1f  Bat:%umV  Status:0x%02X  RSSI:%d  SNR:%.1f\n",
                   rx_count, pkt.deviceId, pkt.temperature, pkt.humidity,
                   pkt.batteryMV, pkt.status, rssi, snr);
        } else {
            printf("[RX #%d] raw %zu bytes (not a SensorPacket)\n", rx_count, plen);
        }
        fflush(stdout);

        // Beep buzzer 3 short pulses to indicate reception.
        buzzer_beep(3, 80, 80);
    }
    fprintf(stderr, "[RESULT] received %d frame(s)\n", rx_count);
    return 0;
}

int main(int argc, char **argv) {
    atexit(cleanup);

    // Install SIGINT/SIGTERM handler so RX/TX loops can exit cleanly
    // (cleanup() will release GPIO lines and turn the buzzer off).
    struct sigaction sa = {0};
    sa.sa_handler = on_sigint;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    // Parse leading global flags (only -q for now).
    int idx = 1;
    while (idx < argc && argv[idx][0] == '-') {
        if (strcmp(argv[idx], "-h") == 0 || strcmp(argv[idx], "--help") == 0) {
            usage(argv[0]); return 0;
        }
        if (strcmp(argv[idx], "-q") == 0 || strcmp(argv[idx], "--quiet") == 0) {
            g_quiet = 1; idx++; continue;
        }
        fprintf(stderr, "unknown flag: %s\n", argv[idx]);
        usage(argv[0]); return 1;
    }

    const char *mode = "rx";
    int sub_argc = 0;
    char **sub_argv = NULL;
    if (idx < argc) {
        if (strcmp(argv[idx], "tx") == 0 || strcmp(argv[idx], "rx") == 0) {
            mode = argv[idx];
            sub_argc = argc - (idx + 1);
            sub_argv = argv + (idx + 1);
        } else {
            fprintf(stderr, "unknown mode: %s\n", argv[idx]);
            usage(argv[0]); return 1;
        }
    }

    int rc = hw_init();
    if (rc) return rc;

    if (strcmp(mode, "tx") == 0) return do_tx(sub_argc, sub_argv);
    return do_rx(sub_argc, sub_argv);
}
