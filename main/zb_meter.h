/*
 * XIAO ESP32C6 Energy Meter — merged project, phase A
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * Zigbee side: the validated mock On/Off SERVER end device (joins the
 * coordinator, gateway registers it). Metering side: the BL0939 polling task
 * runs alongside and prints real V/I/P/energy to the console. This validates
 * that both subsystems run together before swapping the On/Off endpoint for
 * the real metering clusters (phase B).
 */

#pragma once

/* Channel plan must overlap the coordinator. Gateway formed on channel 13. */
#define ESP_ZIGBEE_PRIMARY_CHANNEL_MASK   ((1U << 13))
#define ESP_ZIGBEE_SECONDARY_CHANNEL_MASK (0x07FFF800U)

#define ESP_ZIGBEE_MOCK_LAMP_EP_ID (1)

#define ESP_ZIGBEE_STORAGE_PARTITION_NAME "zb_storage"

#define ESP_MANUFACTURER_NAME "\x04""XIAO"
#define ESP_MODEL_IDENTIFIER  "\x09""2CH-METER"

/* Status LED — this board routes Control_LED to GPIO19 (D8), not the bare
 * XIAO's GPIO15. The mock lamp toggles this. */
#define MOCK_LAMP_GPIO        19
#define MOCK_LAMP_ACTIVE_LOW  1

#define ESP_ZIGBEE_ZED_CONFIG()                         \
    {                                                   \
        .device_type = EZB_NWK_DEVICE_TYPE_END_DEVICE,  \
        .install_code_policy = false,                   \
        .zed_config = {                                 \
            .ed_timeout = EZB_NWK_ED_TIMEOUT_64MIN,     \
            .keep_alive = 4000,                         \
        },                                              \
    }

#if CONFIG_SOC_IEEE802154_SUPPORTED
#define ESP_ZIGBEE_PLATFORM_CONFIG()                                 \
    {                                                                \
        .storage_partition_name = ESP_ZIGBEE_STORAGE_PARTITION_NAME, \
        .radio_config = {                                            \
            .radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE,              \
        },                                                           \
    }
#else
#warning "This firmware targets an IEEE 802.15.4-enabled SoC (ESP32-C6)."
#endif

#define ESP_ZIGBEE_DEFAULT_CONFIG()                      \
    {                                                    \
        .device_config = ESP_ZIGBEE_ZED_CONFIG(),        \
        .platform_config = ESP_ZIGBEE_PLATFORM_CONFIG(), \
    };
