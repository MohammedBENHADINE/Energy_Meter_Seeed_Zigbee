/*
 * Metering task implementation.
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "metering.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "metering";

#define METERING_POLL_MS  2000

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
    vTaskDelay(pdMS_TO_TICKS(200));  /* let the chip settle after config writes */

    bl0939_reading_t r;
    while (1) {
        if (bl0939_read(&r) == ESP_OK) {
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_latest = r;
                s_have_reading = true;
                xSemaphoreGive(s_lock);
            }
            ESP_LOGI(TAG,
                "V=%.1f | I1=%.3f I2=%.3f A | P1=%.1f P2=%.1f W | Etot=%.4f kWh",
                r.voltage, r.current_1, r.current_2, r.power_1, r.power_2,
                r.energy_total);
        }
        vTaskDelay(pdMS_TO_TICKS(METERING_POLL_MS));
    }
}

void metering_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    xTaskCreate(metering_task, "metering", 4096, NULL, 4, NULL);
}
