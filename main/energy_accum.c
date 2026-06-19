/*
 * Bidirectional energy accumulator — implementation.
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "energy_accum.h"
#include "bl0939.h"   /* for BL0939_EREF — keeps the kWh conversion in one place */

/* The CF register is 24 bits, sign-extended by le24_s() in bl0939.c. */
#define CF_BITS  24
#define CF_MOD   (1L << CF_BITS)        /* 16,777,216 */
#define CF_HALF  (CF_MOD / 2)           /* 8,388,608  */

/* Delta between two signed 24-bit-derived readings, corrected for at most
 * one wraparound. Between 2-second polls a single wrap is the most that's
 * physically plausible at any sane power level. */
static int32_t cf_delta(int32_t now, int32_t prev)
{
    int32_t d = now - prev;
    if (d > CF_HALF)  d -= CF_MOD;
    if (d < -CF_HALF) d += CF_MOD;
    return d;
}

void energy_accum_init(energy_accum_t *acc)
{
    if (!acc) return;
    acc->prev_raw_cf    = 0;
    acc->have_prev      = false;
    acc->forward_pulses = 0;
    acc->reverse_pulses = 0;
}

void energy_accum_update(energy_accum_t *acc, int32_t raw_cf_now)
{
    if (!acc) return;

    if (!acc->have_prev) {
        acc->prev_raw_cf = raw_cf_now;
        acc->have_prev   = true;
        return; /* nothing to diff against yet */
    }

    int32_t delta = cf_delta(raw_cf_now, acc->prev_raw_cf);
    acc->prev_raw_cf = raw_cf_now;

    if (delta >= 0) {
        acc->forward_pulses += (uint64_t)delta;
    } else {
        acc->reverse_pulses += (uint64_t)(-delta);
    }
}

/* pulses / BL0939_EREF == kWh (see bl0939.c's energy_1/energy_2 decode).
 * We want centi-kWh (kWh * 100) to match the gateway's seMetering parsing,
 * so multiply by 100 before the final round. Using double only at this
 * read-time conversion (never accumulated) keeps this exact regardless of
 * how large the pulse counts get over the device's lifetime. */
static uint64_t pulses_to_centikwh(uint64_t pulses)
{
    double centikwh = ((double)pulses * 100.0) / (double)BL0939_EREF;
    return (uint64_t)(centikwh + 0.5);
}

uint64_t energy_accum_delivered_centikwh(const energy_accum_t *acc)
{
    return acc ? pulses_to_centikwh(acc->forward_pulses) : 0;
}

uint64_t energy_accum_received_centikwh(const energy_accum_t *acc)
{
    return acc ? pulses_to_centikwh(acc->reverse_pulses) : 0;
}