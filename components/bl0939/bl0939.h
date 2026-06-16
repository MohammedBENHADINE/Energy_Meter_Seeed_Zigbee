/*
 * BL0939 dual-channel energy metering AFE — ESP-IDF driver (standalone test)
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * Protocol and conversion constants ported from the ESPHome `bl0939`
 * component (Seeed "smart home" fork with current-transformer-mode support).
 * UART: 4800 baud, 8N2. Read = send {0x55, 0xAA}, receive a fixed 35-byte
 * packet.
 *
 * CALIBRATION
 * -----------
 * The *REF constants below are the CURRENT-TRANSFORMER-MODE references, whose
 * magic numbers (0.3 ohm shunt, 24.9 ohm + 5x22k voltage network) match the
 * Seeed XIAO 2-Channel board's actual front-end per the V1.0 schematic. So
 * voltage/current/power/energy should read close to correct immediately, and
 * only need fine-trim against a reference meter rather than wholesale
 * recalibration. The raw counts are always exact regardless.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "driver/uart.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ─── wiring (XIAO ESP32C6) ─────────────────────────────────────────────── */
#define BL0939_UART_PORT   UART_NUM_1
#define BL0939_TX_GPIO     16   /* D6 -> BL0939 RX/SDI */
#define BL0939_RX_GPIO     17   /* D7 <- BL0939 TX/SDO */
#define BL0939_BAUD        4800

/* ─── conversion references ─────────────────────────────────────────────────
 * value_in_units = raw_register / reference
 *
 * CURRENT-TRANSFORMER MODE — these are derived from the Seeed XIAO 2-Channel
 * board's actual front-end component values (verified against the V1.0
 * schematic), so they should be close to correct out of the box:
 *   0.3   = current sense resistor R6/R7/R23/R24 (0.3 ohm 1%)
 *   24.9  = voltage path series resistor R13 (24.9 ohm 1%)
 *   22000 = voltage divider element (5 x 22k, ZMPT107 network)
 *   1.218 = BL0939 internal Vref (V)
 *
 * Source: Seeed "smart home" BL0939 fork (current_transformer_mode). If you
 * later fine-trim against a reference meter, adjust these four lines only. */
#define BL0939_IREF  (324004.0f * 0.3f / 1.218f)
#define BL0939_UREF  (79931.0f * 24.9f * 1000.0f / (1.218f * 5.0f * 22000.0f))
#define BL0939_PREF  (4046.0f * 0.3f * 24.9f * 1000.0f / (1.218f * 1.218f * 5.0f * 22000.0f))
#define BL0939_EREF  (3.6e6f * 4046.0f * 0.3f * 24.9f * 1000.0f / (1638.4f * 256.0f * 1.218f * 1.218f * 5.0f * 22000.0f))

/* Direct-connection-mode references (Sonoff Dual R3 v2 front-end) kept for
 * reference only — NOT used on the Seeed CT-based board:
 *   IREF = 324004 / 1.218
 *   UREF = 79931 * 0.51 * 1000 / (1.218 * (5*390 + 0.51))
 *   PREF = 4046 * 0.51 * 1000 / (1.218^2 * (5*390 + 0.51))
 *   EREF = 3.6e6 * 4046 * 0.51 * 1000 / (1638.4 * 256 * 1.218^2 * (5*390 + 0.51)) */

/* ─── decoded reading ───────────────────────────────────────────────────── */
typedef struct {
    float voltage;       /* V (RMS), shared */
    float current_1;     /* A (RMS), channel 1 */
    float current_2;     /* A (RMS), channel 2 */
    float power_1;       /* W, channel 1 (signed: bidirectional) */
    float power_2;       /* W, channel 2 */
    float energy_1;      /* kWh, channel 1 (cumulative pulse count) */
    float energy_2;      /* kWh, channel 2 */
    float energy_total;  /* kWh, sum */
    int32_t cf1_cnt;     /* raw channel-1 energy pulse count */
    int32_t cf2_cnt;     /* raw channel-2 energy pulse count */
} bl0939_reading_t;

/* Initialise UART and write the BL0939 config registers. */
esp_err_t bl0939_init(void);

/* Request a packet, read + validate it, and decode into `out`.
 * Returns ESP_OK on a valid packet, ESP_ERR_* otherwise. Blocking with
 * a short timeout; call from a task on your polling cadence. */
esp_err_t bl0939_read(bl0939_reading_t *out);

#ifdef __cplusplus
}
#endif
