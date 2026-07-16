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
    /* ── Core measurements (all from the 35-byte packet) ───────────────── */
    float voltage;          /* V (RMS), shared single VP input */
    float current_1;        /* A (RMS), channel 1 (IA) */
    float current_2;        /* A (RMS), channel 2 (IB) */
    float power_1;          /* W active, ch1 (signed: negative = export) */
    float power_2;          /* W active, ch2 */
    float energy_1;         /* kWh, ch1 (algebraic: import − export) */
    float energy_2;         /* kWh, ch2 */
    float energy_total;     /* kWh, ch1 + ch2 */
    int32_t cf1_cnt;        /* raw energy pulse count ch1 (signed) */
    int32_t cf2_cnt;        /* raw energy pulse count ch2 (signed) */

    /* ── Fast RMS (bytes 1–3 and 13–15 in packet) ───────────────────────
     * Updated per half-cycle (~10ms). Used for overcurrent/leakage
     * detection. Compare raw value against IA/IB_FAST_RMS_CTRL[14:0]
     * threshold.  NOT for metering (too noisy). */
    uint32_t ia_fast_rms;
    uint32_t ib_fast_rms;

    /* ── Temperature (bytes 28–32 in packet) ────────────────────────────
     * TPS1 = internal die; TPS2 = external VT pin sensor.
     * Formulas from datasheet:
     *   Tx_internal = (170/448) × (TPS1_raw/2 − 32) − 45   [°C]
     *   TPS2_raw: full-scale 1024 → 0.55×VDD = 1.815V max. */
    float    temp_internal_c;  /* on-chip die temperature, °C */
    uint16_t tps1_raw;         /* raw 10-bit TPS1 value */
    uint16_t tps2_raw;         /* raw 10-bit TPS2 value (0 if not connected) */

    /* ── Derived (computed locally, no extra register reads) ────────────── */
    float apparent_power_1;    /* VA = voltage × current_1 */
    float apparent_power_2;

    /* ── Phase angle / power factor ─────────────────────────────────────
     * NOT in the 35-byte packet. Populated only if bl0939_read_phase()
     * is called separately (individual reads of A_CORNER 0x0C, B_CORNER 0x0D).
     * Formula: phase (rad) = 2π × CORNER_raw × (50.0 / 1e6), wrapped into
     * [0, 2π) since CORNER_raw can't physically exceed one AC cycle. */
    float phase_angle_1;       /* radians, in [0, 2π) */
    float phase_angle_2;
    /* SIGNED power factor: POSITIVE = lagging (inductive, angle in
     * [0,π)), NEGATIVE = leading (capacitive, angle in [π,2π)).
     * Plain cos(angle) can't distinguish these (it's an even function --
     * a lag and a lead of the same magnitude give the same cosine), so
     * this applies the sign explicitly based on which half the angle
     * falls in. See bl0939_read_phase() for the full derivation. */
    float power_factor_1;
    float power_factor_2;
    bool  phase_valid;         /* true only after bl0939_read_phase() succeeds */
} bl0939_reading_t;

/* Initialise UART and write the BL0939 config registers. */
esp_err_t bl0939_init(void);

/* Request the 35-byte full-packet, validate checksum, and decode all
 * available fields into `out` (voltage, currents, powers, energies, fast
 * RMS, temperature).  Phase angle fields are NOT populated here — call
 * bl0939_read_phase() afterwards if needed.  Blocking, ~100ms timeout. */
esp_err_t bl0939_read(bl0939_reading_t *out);

/* Read A_CORNER (0x0C) and B_CORNER (0x0D) via individual register reads
 * and compute phase angle + power factor for both channels.  Updates the
 * phase_* fields in `reading` and sets phase_valid = true on success.
 * Call after bl0939_read() when power factor is needed.  Adds ~20ms. */
esp_err_t bl0939_read_phase(bl0939_reading_t *reading);

#ifdef __cplusplus
}
#endif