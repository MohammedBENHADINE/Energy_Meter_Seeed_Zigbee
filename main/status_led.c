/*
 * status_led.c — LED status indicator and boot-button handler
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * LED (GPIO19, active-low):
 *   IDLE     — slow blink 1s on / 1s off  : stack initialising or unjoined
 *   STEERING — fast blink 100ms on/off    : actively scanning / joining
 *   JOINED   — off                        : operating normally
 *
 * Button (GPIO9, BOOT, active-low + internal pull-up):
 *   Uses GPIO interrupt on both edges — zero CPU overhead between events.
 *   ISR records timestamp and posts edge type to a queue.
 *   A dedicated task computes press duration and acts on long press (>3s):
 *     leave network + trigger fresh steering.
 */

#include "status_led.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_zigbee.h"
#include "ezbee/zha.h"

static const char *TAG = "status_led";

/* ─── shared LED state ───────────────────────────────────────────────────── */

static volatile led_state_t s_led_state = LED_STATE_IDLE;

void status_led_set(led_state_t state)
{
    __atomic_store_n(&s_led_state, state, __ATOMIC_SEQ_CST);
}

/* ─── LED task ───────────────────────────────────────────────────────────── */

static inline void led_on(void)  { gpio_set_level(STATUS_LED_GPIO, 0); }
static inline void led_off(void) { gpio_set_level(STATUS_LED_GPIO, 1); }

static void led_task(void *arg)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << STATUS_LED_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    led_off();

    while (1) {
        switch (__atomic_load_n(&s_led_state, __ATOMIC_SEQ_CST)) {

        case LED_STATE_IDLE:
            led_on();
            vTaskDelay(pdMS_TO_TICKS(1000));
            led_off();
            vTaskDelay(pdMS_TO_TICKS(1000));
            break;

        case LED_STATE_STEERING:
            led_on();
            vTaskDelay(pdMS_TO_TICKS(100));
            led_off();
            vTaskDelay(pdMS_TO_TICKS(100));
            break;

        case LED_STATE_JOINED:
            led_off();
            vTaskDelay(pdMS_TO_TICKS(200));
            break;

        default:
            led_off();
            vTaskDelay(pdMS_TO_TICKS(200));
            break;
        }
    }
}

/* ─── button interrupt + task ────────────────────────────────────────────── */
/* The ISR records the time of each edge and posts it to a queue.
 * The button task computes how long the button was held and acts. */

typedef struct {
    int     level;      /* 0 = pressed (falling), 1 = released (rising) */
    int64_t timestamp;  /* esp_timer_get_time() in µs at the moment of edge */
} btn_event_t;

static QueueHandle_t s_btn_queue;

static void IRAM_ATTR btn_isr_handler(void *arg)
{
    btn_event_t ev = {
        .level     = gpio_get_level(BOOT_BUTTON_GPIO),
        .timestamp = esp_timer_get_time(),
    };
    xQueueSendFromISR(s_btn_queue, &ev, NULL);
}

static void button_task(void *arg)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_ANYEDGE,   /* interrupt on both edges */
    };
    gpio_config(&io);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BOOT_BUTTON_GPIO, btn_isr_handler, NULL);

    int64_t press_start = 0;
    btn_event_t ev;

    while (1) {
        /* Block indefinitely — zero CPU cost until an edge fires */
        if (xQueueReceive(s_btn_queue, &ev, portMAX_DELAY) == pdTRUE) {

            if (ev.level == 0) {
                /* Falling edge — button pressed */
                press_start = ev.timestamp;

            } else {
                /* Rising edge — button released */
                if (press_start == 0) continue;  /* spurious release */

                int64_t held_ms = (ev.timestamp - press_start) / 1000;
                press_start = 0;

                if (held_ms >= BUTTON_LONG_PRESS_MS) {
                    ESP_LOGW(TAG, "Long press %lldms — factory reset, fresh pairing", held_ms);
                    status_led_set(LED_STATE_STEERING);

                    /* ezb_bdb_factory_reset() wipes all Zigbee NVRAM (network
                     * key, short address, PAN ID, binding table) and triggers
                     * a full stack restart as factory-new. The normal boot flow
                     * then fires EZB_BDB_SIGNAL_DEVICE_FIRST_START → steering.
                     * This is the correct way to force a fresh join on a new
                     * network — steering alone won't work if the device still
                     * holds credentials from a different/dead network. */
                    esp_zigbee_lock_acquire(portMAX_DELAY);
                    esp_zigbee_factory_reset();
                    esp_zigbee_lock_release();
                } else {
                    ESP_LOGD(TAG, "Short press %lldms — ignored", held_ms);
                }
            }
        }
    }
}

/* ─── public init ────────────────────────────────────────────────────────── */

void status_led_start(void)
{
    s_btn_queue = xQueueCreate(4, sizeof(btn_event_t));
    xTaskCreate(led_task,    "led",    2048, NULL, 3, NULL);
    xTaskCreate(button_task, "button", 2048, NULL, 3, NULL);
}