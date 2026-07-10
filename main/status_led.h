/*
 * status_led.h — LED status indicator and boot-button handler
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * LED (GPIO19, active-low):
 *   IDLE     — slow blink 1s on / 1s off  : stack initialising or unjoined
 *   STEERING — fast blink 100ms on/off    : actively scanning / joining
 *   JOINED   — off                        : operating normally
 *
 * Button (GPIO9, BOOT, active-low + internal pull-up):
 *   Interrupt-driven on both edges — zero CPU overhead between events.
 *   Long press > 3s triggers network leave + fresh steering (re-pair).
 *   Short press is ignored.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define STATUS_LED_GPIO       19    /* D8, active-low */
#define BOOT_BUTTON_GPIO       9    /* BOOT button, active-low */
#define BUTTON_LONG_PRESS_MS  3000  /* ms threshold for long press */

typedef enum {
    LED_STATE_IDLE     = 0,   /* slow blink — unjoined / stack init */
    LED_STATE_STEERING = 1,   /* fast blink — actively joining */
    LED_STATE_JOINED   = 2,   /* off        — operating normally */
} led_state_t;

/* Set the current LED state — thread-safe, callable from any context */
void status_led_set(led_state_t state);

/* Start the LED task and interrupt-driven button task */
void status_led_start(void);

#ifdef __cplusplus
}
#endif