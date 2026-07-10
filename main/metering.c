/*
 * Metering task implementation.
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * Polling cadence (single task, cycle counter):
 *
 *   Every 10 s  (METERING_POLL_MS):
 *     - 35-byte packet → V, I×2, P×2, Temperature
 *     - BL0939 RMS registers refresh every 400 ms (hardware default);
 *       10 s gives 25 fresh hardware updates between reads.
 *
 *   Every 60 s  (SLOW_POLL_CYCLES × METERING_POLL_MS = 6 × 10 s):
 *     - Energy (CFA_CNT, CFB_CNT) — from the same 35-byte packet, but only
 *       logged/reported on the slow cycle. The IC integrates continuously
 *       in hardware; reading less often loses nothing.
 *     - Phase angle (A_CORNER 0x0C, B_CORNER 0x0D) — separate individual
 *       register reads (~20 ms each), not in the 35-byte packet.
 *
 *   Energy note: CFA_CNT/CFB_CNT have no hardware total register.
 *   energy_total = energy_1 + energy_2 is summed in code. Both counters
 *   reset to zero on any power loss — the BL0939 has no non-volatile memory.
 */

#include "metering.h"
#include "bl0939.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "metering";

/* Fast poll: V, I, P, Temperature — every 10 seconds */
#define METERING_POLL_MS    10000

/* Slow poll: Energy + Phase angle — every SLOW_POLL_CYCLES × 10 s = 60 s */
#define SLOW_POLL_CYCLES    6

static SemaphoreHandle_t s_lock;
static bl0939_reading_t  s_latest;
static bool              s_have_reading = false;

bool metering_get_latest(bl0939_reading_t *out)
{
    if (!out || !s_lock) return false;
    bool ok = false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_have_reading) {
            *out = s_latest;
            ok = true;
        }
        xSemaphoreGive(s_lock);
    }
    return ok;
}

static void metering_task(void *arg)
{
    if (bl0939_init() != ESP_OK) {
        ESP_LOGE(TAG, "BL0939 init failed; task exiting");
        vTaskDelete(NULL);
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(200));   /* let chip settle after config writes */

    bl0939_reading_t r;
    uint32_t cycle = 0;

    while (1) {
        /* ── Fast read: 35-byte packet (every 10 s) ──────────────────── */
        if (bl0939_read(&r) == ESP_OK) {

            bool slow = (cycle % SLOW_POLL_CYCLES == 0);

            /* ── Slow reads: energy + phase (every 60 s) ─────────────── */
            if (slow) {
                if (bl0939_read_phase(&r) != ESP_OK) {
                    ESP_LOGW(TAG, "Phase read failed — phase_valid=false");
                }
            }

            /* ── Update shared snapshot ──────────────────────────────── */
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_latest = r;
                s_have_reading = true;
                xSemaphoreGive(s_lock);
            }

            /* ── Fast console log (every 10 s): V, I, P, Temperature ── */
            ESP_LOGI(TAG,
                "V=%.1f V | I1=%.3f A  I2=%.3f A | P1=%.1f W  P2=%.1f W | Tdie=%.1f C",
                r.voltage,
                r.current_1, r.current_2,
                r.power_1,   r.power_2,
                r.temp_internal_c);

            /* ── Slow console log (every 60 s): Energy + Phase ───────── */
            if (slow) {
                ESP_LOGI(TAG,
                    "E1=%.4f  E2=%.4f  Etot=%.4f kWh",
                    r.energy_1, r.energy_2, r.energy_total);

                if (r.phase_valid) {
                    ESP_LOGI(TAG,
                        "Phase CH1=%.2f deg  CH2=%.2f deg",
                        r.phase_angle_1 * (180.0f / 3.14159265f),
                        r.phase_angle_2 * (180.0f / 3.14159265f));
                }
            }

        } else {
            ESP_LOGW(TAG, "BL0939 read failed");
        }

        cycle++;
        vTaskDelay(pdMS_TO_TICKS(METERING_POLL_MS));
    }
}

void metering_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    xTaskCreate(metering_task, "metering", 4096, NULL, 4, NULL);
}