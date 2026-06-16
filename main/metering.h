/*
 * Metering task — owns the BL0939 polling loop and a thread-safe snapshot
 * of the latest readings, so the Zigbee task can read values without
 * touching the UART directly.
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#include <stdbool.h>
#include "bl0939.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the BL0939 polling task. Initialises the driver, then polls every
 * METERING_POLL_MS and stores the latest valid reading. */
void metering_start(void);

/* Copy the most recent reading into `out`. Returns true if at least one
 * valid reading has been captured since boot. Thread-safe. */
bool metering_get_latest(bl0939_reading_t *out);

#ifdef __cplusplus
}
#endif
