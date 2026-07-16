/*
 * BL0939 dual-channel energy metering AFE — ESP-IDF driver (standalone test)
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 */

#include <string.h>
#include <math.h>
#include "bl0939.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bl0939";

/* ─── protocol constants (from BL0939 datasheet / ESPHome) ──────────────── */
#define BL0939_READ_COMMAND   0x55
#define BL0939_FULL_PACKET    0xAA
#define BL0939_PACKET_HEADER  0x55
#define BL0939_WRITE_COMMAND  0xA5

#define BL0939_REG_IA_FAST_RMS_CTRL  0x10
#define BL0939_REG_IB_FAST_RMS_CTRL  0x1E
#define BL0939_REG_MODE              0x18
#define BL0939_REG_SOFT_RESET        0x19
#define BL0939_REG_USR_WRPROT        0x1A
#define BL0939_REG_TPS_CTRL          0x1B

#define BL0939_PACKET_LEN  35

/* Config writes performed at init (6 bytes each). Values straight from the
 * BL0939 reference: soft reset, unlock write, mode (energy pulse on, 50Hz,
 * 800ms RMS update), TPS ctrl, and the two fast-RMS thresholds. */
static const uint8_t BL0939_INIT[6][6] = {
    {BL0939_WRITE_COMMAND, BL0939_REG_SOFT_RESET,       0x5A, 0x5A, 0x5A, 0x33},
    {BL0939_WRITE_COMMAND, BL0939_REG_USR_WRPROT,       0x55, 0x00, 0x00, 0xEB},
    {BL0939_WRITE_COMMAND, BL0939_REG_MODE,             0x00, 0x10, 0x00, 0x32},
    {BL0939_WRITE_COMMAND, BL0939_REG_TPS_CTRL,         0xFF, 0x47, 0x00, 0xF9},
    {BL0939_WRITE_COMMAND, BL0939_REG_IA_FAST_RMS_CTRL, 0x1C, 0x18, 0x00, 0x16},
    {BL0939_WRITE_COMMAND, BL0939_REG_IB_FAST_RMS_CTRL, 0x1C, 0x18, 0x00, 0x08},
};

/* ─── little-endian 24-bit decoders (wire order: low, mid, high) ────────── */
static uint32_t le24_u(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

static int32_t le24_s(const uint8_t *p)
{
    /* sign-extend the 24-bit value (high byte is signed) */
    int32_t v = (int32_t)p[0] | ((int32_t)p[1] << 8) | ((int32_t)(int8_t)p[2] << 16);
    return v;
}

/* ─── checksum: sum of bytes [0..33] + read cmd, low byte, XOR 0xFF ─────── */
static bool checksum_ok(const uint8_t *pkt)
{
    uint8_t sum = BL0939_READ_COMMAND;
    for (int i = 0; i < BL0939_PACKET_LEN - 1; i++) {
        sum += pkt[i];
    }
    sum ^= 0xFF;
    if (sum != pkt[BL0939_PACKET_LEN - 1]) {
        ESP_LOGW(TAG, "checksum mismatch: calc 0x%02X != recv 0x%02X",
                 sum, pkt[BL0939_PACKET_LEN - 1]);
        return false;
    }
    return true;
}

/* ─── public API ────────────────────────────────────────────────────────── */

esp_err_t bl0939_init(void)
{
    const uart_config_t cfg = {
        .baud_rate = BL0939_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_2,        /* BL0939 requires 2 stop bits */
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(BL0939_UART_PORT, 256, 256, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(BL0939_UART_PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(BL0939_UART_PORT, BL0939_TX_GPIO, BL0939_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    /* Write the 6 config registers, 1ms apart (matches ESPHome setup). */
    for (int i = 0; i < 6; i++) {
        uart_write_bytes(BL0939_UART_PORT, BL0939_INIT[i], 6);
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    uart_flush(BL0939_UART_PORT);

    ESP_LOGI(TAG, "BL0939 init done (UART%d, TX=%d RX=%d, %d baud 8N2)",
             BL0939_UART_PORT, BL0939_TX_GPIO, BL0939_RX_GPIO, BL0939_BAUD);
    return ESP_OK;
}

esp_err_t bl0939_read(bl0939_reading_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;

    /* Clear stale bytes, then request a full packet. */
    uart_flush_input(BL0939_UART_PORT);
    const uint8_t req[2] = {BL0939_READ_COMMAND, BL0939_FULL_PACKET};
    uart_write_bytes(BL0939_UART_PORT, req, sizeof(req));

    uint8_t pkt[BL0939_PACKET_LEN];
    int n = uart_read_bytes(BL0939_UART_PORT, pkt, BL0939_PACKET_LEN, pdMS_TO_TICKS(200));
    if (n != BL0939_PACKET_LEN) {
        ESP_LOGW(TAG, "short read: got %d of %d bytes", n, BL0939_PACKET_LEN);
        return ESP_ERR_TIMEOUT;
    }

    if (pkt[0] != BL0939_PACKET_HEADER) {
        ESP_LOGW(TAG, "bad header 0x%02X", pkt[0]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!checksum_ok(pkt)) {
        return ESP_ERR_INVALID_CRC;
    }

    /* Field offsets within the 35-byte packet (see bl0939.h notes):
     *  [1..3] ia_fast (skip)  [4..6] IA_RMS   [7..9] IB_RMS   [10..12] V_RMS
     *  [13..15] ib_fast(skip) [16..18] A_WATT [19..21] B_WATT
     *  [22..24] CFA_CNT       [25..27] CFB_CNT ... [34] checksum */
    uint32_t ia_rms = le24_u(&pkt[4]);
    uint32_t ib_rms = le24_u(&pkt[7]);
    uint32_t v_rms  = le24_u(&pkt[10]);
    int32_t  a_watt = le24_s(&pkt[16]);
    int32_t  b_watt = le24_s(&pkt[19]);
    int32_t  cfa    = le24_s(&pkt[22]);
    int32_t  cfb    = le24_s(&pkt[25]);

    out->voltage      = (float)v_rms  / BL0939_UREF;
    out->current_1    = (float)ia_rms / BL0939_IREF;
    out->current_2    = (float)ib_rms / BL0939_IREF;
    out->power_1      = (float)a_watt / BL0939_PREF;
    out->power_2      = (float)b_watt / BL0939_PREF;
    out->cf1_cnt      = cfa;
    out->cf2_cnt      = cfb;
    out->energy_1     = (float)cfa / BL0939_EREF;
    out->energy_2     = (float)cfb / BL0939_EREF;
    out->energy_total = out->energy_1 + out->energy_2;

    /* Fast RMS (bytes 1–3 = IA_FAST_RMS, bytes 13–15 = IB_FAST_RMS) */
    out->ia_fast_rms = le24_u(&pkt[1]);
    out->ib_fast_rms = le24_u(&pkt[13]);

    /* Temperature — TPS1 bytes 28–29 (LE), byte 30 = 0x00 reserved
     * TPS2 bytes 31–32, byte 33 = 0x00 reserved
     * Both are 10-bit values stored little-endian in 2 bytes. */
    out->tps1_raw = (uint16_t)pkt[28] | ((uint16_t)(pkt[29] & 0x03) << 8);
    out->tps2_raw = (uint16_t)pkt[31] | ((uint16_t)(pkt[32] & 0x03) << 8);
    /* Internal temperature formula (datasheet 2.11):
     * Tx = (170/448) × (TB/2 − 32) − 45   where TB = tps1_raw */
    if (out->tps1_raw > 0) {
        out->temp_internal_c = (170.0f / 448.0f) * ((float)out->tps1_raw / 2.0f - 32.0f) - 45.0f;
    } else {
        out->temp_internal_c = -99.0f;  /* not available */
    }

    /* Derived: apparent power = V × I (no phase info needed) */
    out->apparent_power_1 = out->voltage * out->current_1;
    out->apparent_power_2 = out->voltage * out->current_2;

    /* Phase fields not populated here — call bl0939_read_phase() separately */
    out->phase_valid = false;

    return ESP_OK;
}

/* ─── individual register read helper ──────────────────────────────────── */
/* BL0939 single-register read: send {0x55, addr}, receive 4 bytes
 * {DATA_L, DATA_M, DATA_H, CHECKSUM}.
 * Checksum = (~(0x55 + addr + DATA_L + DATA_M + DATA_H)) & 0xFF */
static esp_err_t bl0939_read_reg(uint8_t addr, uint32_t *value)
{
    uart_flush_input(BL0939_UART_PORT);
    const uint8_t req[2] = {BL0939_READ_COMMAND, addr};
    uart_write_bytes(BL0939_UART_PORT, req, 2);

    uint8_t resp[4];
    int n = uart_read_bytes(BL0939_UART_PORT, resp, 4, pdMS_TO_TICKS(100));
    if (n != 4) return ESP_ERR_TIMEOUT;

    uint8_t chk = ~((BL0939_READ_COMMAND + addr + resp[0] + resp[1] + resp[2]) & 0xFF);
    if (chk != resp[3]) return ESP_ERR_INVALID_CRC;

    *value = (uint32_t)resp[0] | ((uint32_t)resp[1] << 8) | ((uint32_t)resp[2] << 16);
    return ESP_OK;
}

esp_err_t bl0939_read_phase(bl0939_reading_t *reading)
{
    if (!reading) return ESP_ERR_INVALID_ARG;

    uint32_t a_corner = 0, b_corner = 0;
    esp_err_t err;

    err = bl0939_read_reg(0x0C, &a_corner);
    if (err != ESP_OK) { ESP_LOGW(TAG, "A_CORNER read failed: %s", esp_err_to_name(err)); return err; }

    err = bl0939_read_reg(0x0D, &b_corner);
    if (err != ESP_OK) { ESP_LOGW(TAG, "B_CORNER read failed: %s", esp_err_to_name(err)); return err; }

    /* A_CORNER and B_CORNER are 16-bit unsigned (only low 16 bits valid) */
    uint16_t ca = (uint16_t)(a_corner & 0xFFFF);
    uint16_t cb = (uint16_t)(b_corner & 0xFFFF);

    /* Phase angle formula, straight from the datasheet (section 2.9):
     *   phase (rad) = 2π × CORNER × (fc / f0)
     * fc = 50Hz (AC line), f0 = 1MHz (sampling). Applied directly to the
     * raw register value -- the datasheet does not document any modulo
     * or range-restriction step here, so this driver doesn't invent one. */
    reading->phase_angle_1 = 2.0f * 3.14159265f * (float)ca * (50.0f / 1000000.0f);
    reading->phase_angle_2 = 2.0f * 3.14159265f * (float)cb * (50.0f / 1000000.0f);

    /* Signed power factor -- convention: POSITIVE = lagging (inductive,
     * angle in [0°,180°)), NEGATIVE = leading (capacitive, angle in
     * [180°,360°)). This IS grounded in the datasheet: section 1.7.1's
     * performance table separately characterizes "Phase lead" (labelled
     * capacitive) vs "Phase lag" (labelled inductive) as distinct
     * conditions the chip is sensitive to -- confirming the angle is
     * meant to carry that distinction.
     *
     * Plain cosf(angle) -- what this used to be -- is an even function:
     * cos(58.63°) == cos(301.37°) == cos(-58.63°). A 58.63° lag and a
     * 58.63° lead produce the exact same value, so the old code could
     * never represent a leading (capacitive) power factor at all, even
     * when the load genuinely was capacitive.
     *
     * pf = angle<=180° ? +cos(angle) : -cos(angle) separates the two
     * cases. Note this DOES have a jump right at exactly 180° -- that's
     * not a bug to smooth over, it's the genuine physical boundary
     * between "mostly lagging, mostly reactive" and "mostly leading,
     * mostly reactive" (the same way longitude wraps at ±180°); a load
     * sitting exactly there is degenerate (~0 real power) regardless. */
    reading->power_factor_1 = (reading->phase_angle_1 <= 3.14159265f)
                                   ?  cosf(reading->phase_angle_1)
                                   : -cosf(reading->phase_angle_1);
    reading->power_factor_2 = (reading->phase_angle_2 <= 3.14159265f)
                                   ?  cosf(reading->phase_angle_2)
                                   : -cosf(reading->phase_angle_2);
    reading->phase_valid = true;

    return ESP_OK;
}