/*
 * Bidirectional energy accumulator for the BL0939's signed CF pulse counter.
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * WHY THIS EXISTS
 * ----------------
 * bl0939_reading_t::cf1_cnt / cf2_cnt is a SIGNED 24-bit register (see the
 * le24_s() decode in bl0939.c) that accumulates energy pulses in hardware.
 * On a CT-mode board like this one it moves in both directions: it climbs
 * while power is being drawn (forward / "delivered") and falls back while
 * power flows the other way (export / "received") — mirroring the signed
 * power_1 / power_2 readings the driver already exposes.
 *
 * ZCL's Simple Metering cluster wants two attributes that each only ever
 * COUNT UP since power-on: CurrentSummationDelivered and
 * CurrentSummationReceived. A raw signed register can't be reported
 * directly as either one (it goes down sometimes). So each poll we look at
 * the delta since the previous reading and file it into one bucket or the
 * other:
 *
 *     delta >= 0  -> added to the "delivered" bucket
 *     delta <  0  -> abs(delta) added to the "received" bucket
 *
 * Both buckets are uint64_t and therefore monotonically increasing for the
 * life of the process, which is exactly what the ZCL attributes need.
 *
 * 24-BIT WRAPAROUND
 * -----------------
 * The hardware register is only 24 bits (~±8.39M counts). Over the
 * lifetime of a real meter it WILL wrap as energy keeps accumulating, even
 * though it can't move anywhere near that far between two consecutive
 * 2-second polls. cf_delta() below detects an implausibly large jump and
 * folds it back into range by one modulus step, which is the standard fix
 * for this class of problem.
 *
 * WHAT THIS DOES NOT DO
 * ----------------------
 * Persistence. Both buckets live in RAM and reset to 0 on every reboot,
 * same as the rest of this firmware today. Fine for bench testing; if you
 * want a meter whose lifetime totals survive a power cycle, these two
 * uint64_t fields are exactly what you'd periodically snapshot to NVS.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t  prev_raw_cf;     /* last signed CF register value seen */
    bool     have_prev;       /* false until the first sample arrives */
    uint64_t forward_pulses;  /* cumulative pulses while energy flowed forward */
    uint64_t reverse_pulses;  /* cumulative pulses while energy flowed backward */
} energy_accum_t;

/* Zero out an accumulator. Call once per channel at startup. */
void energy_accum_init(energy_accum_t *acc);

/* Feed the latest raw signed CF register reading (bl0939_reading_t::cf1_cnt
 * or cf2_cnt). Safe to call on every poll; the first call just seeds
 * prev_raw_cf and contributes nothing (no prior sample to diff against). */
void energy_accum_update(energy_accum_t *acc, int32_t raw_cf_now);

/* Convert accumulated pulses to centi-kWh (kWh * 100), matching the
 * gateway's existing hard-coded `/100.0f` Metering-cluster convention. */
uint64_t energy_accum_delivered_centikwh(const energy_accum_t *acc);
uint64_t energy_accum_received_centikwh(const energy_accum_t *acc);

#ifdef __cplusplus
}
#endif