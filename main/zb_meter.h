/*
 * XIAO ESP32C6 Energy Meter — Zigbee metering interface
 *
 * This file is in the Public Domain (or CC0 licensed, at your option.)
 *
 * Two independent CT channels -> two Zigbee endpoints, each a standalone
 * "Metering Device" (HA device ID 0x0501): Basic + Electrical Measurement
 * (0x0B04) + Simple Metering (0x0702). No On/Off cluster anywhere — this
 * board has no relay, it's measurement-only, like a clamp-on energy meter.
 *
 * Device-type identification (for the gateway to recognize this later):
 *   - app_device_id on both endpoints = 0x0501 (HA "Metering Device").
 *     This is the same device-type slot the BITUO SPM01 reports.
 *   - Cluster fingerprint per endpoint: Basic(0x0000) + Electrical
 *     Measurement(0x0B04) + Metering(0x0702), NO On/Off(0x0006). That
 *     cluster combination (elec-meas + metering, no on/off) is what
 *     distinguishes "this is a meter" from "this is a smart plug" on the
 *     gateway side, the same way the existing gateway already tells smart
 *     plugs apart from door sensors by cluster fingerprint rather than
 *     trusting device_id alone (see esp_gateway_main.c's
 *     detect_device_type()). Two endpoints on one device, both with this
 *     fingerprint, tells the gateway "dual-channel meter" if it ever
 *     groups endpoints by ieee_addr.
 *   - genBasic ModelIdentifier differs per endpoint ("2CH-METER-CH1" vs
 *     "-CH2") so the two channels are distinguishable even before the
 *     gateway looks at any cluster data.
 *
 * Data model is modeled on commercial standard-ZCL energy monitors
 * (e.g. BITUO SPM01, zigbee2mqtt-supported) rather than Tuya's proprietary
 * 0xEF00 datapoints (e.g. TS0601 bidirectional energy meter), so it plugs
 * into any ZCL-speaking gateway/hub without vendor-specific DP parsing.
 * The bidirectional (import/export) concept from the TS0601 reference is
 * kept, just expressed the standard-ZCL way: CurrentSummationDelivered +
 * CurrentSummationReceived on the Metering cluster, fed from the BL0939's
 * signed per-channel power/energy readings (see energy_accum.h).
 */

#pragma once

/* ─── network / storage (unchanged from the original mock) ─────────────── */

#define ESP_ZIGBEE_PRIMARY_CHANNEL_MASK   ((1U << 13))
#define ESP_ZIGBEE_SECONDARY_CHANNEL_MASK (0x07FFF800U)

#define ESP_ZIGBEE_STORAGE_PARTITION_NAME "zb_storage"

/* ─── endpoints: one per CT channel ─────────────────────────────────────── */

#define ESP_ZIGBEE_METER_CH1_EP_ID  (1)
#define ESP_ZIGBEE_METER_CH2_EP_ID  (2)

/* HA device ID for "Metering Device" (see Zigbee HA device ID list).
 * Both endpoints register as this — there's no dedicated "energy meter"
 * device ID in the HA spec beyond this one, and it's the same one real
 * standard-ZCL meters (BITUO SPM01) use. */
#ifndef EZB_HA_METER_INTERFACE_DEVICE_ID
#define EZB_HA_METER_INTERFACE_DEVICE_ID 0x0501
#endif

#define ESP_MANUFACTURER_NAME    "\x04""XIAO"
#define ESP_MODEL_IDENTIFIER_CH1 "\x0d""2CH-METER-CH1"
#define ESP_MODEL_IDENTIFIER_CH2 "\x0d""2CH-METER-CH2"

/* ─── cluster IDs ────────────────────────────────────────────────────────
 * Defensive #ifndef: if the SDK headers already define these (likely,
 * under whatever exact spelling they use), that definition wins and ours
 * is a no-op. If they don't (or spell it differently), our value is the
 * correct ZCL spec number regardless, and we always reference *our* name
 * consistently in zb_meter.c — so this compiles correctly either way. */
#ifndef EZB_ZCL_CLUSTER_ID_ELECTRICAL_MEASUREMENT
#define EZB_ZCL_CLUSTER_ID_ELECTRICAL_MEASUREMENT 0x0B04
#endif
#ifndef EZB_ZCL_CLUSTER_ID_METERING
#define EZB_ZCL_CLUSTER_ID_METERING 0x0702
#endif

/* ─── Electrical Measurement (0x0B04) attribute IDs ─────────────────────
 * All standard ZCL spec values. Same #ifndef defensive pattern as above. */
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_MEASUREMENT_TYPE_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_MEASUREMENT_TYPE_ID    0x0000
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_VOLTAGE_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_VOLTAGE_ID         0x0505
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_CURRENT_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_CURRENT_ID         0x0508
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_ACTIVE_POWER_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_ACTIVE_POWER_ID        0x050B
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_VOLTAGE_MULTIPLIER_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_VOLTAGE_MULTIPLIER_ID 0x0600
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_VOLTAGE_DIVISOR_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_VOLTAGE_DIVISOR_ID    0x0601
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_CURRENT_MULTIPLIER_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_CURRENT_MULTIPLIER_ID 0x0602
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_CURRENT_DIVISOR_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_CURRENT_DIVISOR_ID    0x0603
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_POWER_MULTIPLIER_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_POWER_MULTIPLIER_ID   0x0604
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_POWER_DIVISOR_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_POWER_DIVISOR_ID      0x0605
#endif

/* Scaling actually used on the wire (raw = round(value * factor)):
 *   voltage: 0.1 V steps   (raw = round(volts * 10))
 *   current: 1   mA steps  (raw = round(amps  * 1000))  <- matches the
 *            gateway's own hard-coded fallback default (i_div=1000), and
 *            the common real-world TS011F-style convention.
 *   power:   0.1 W steps   (raw = round(watts * 10))
 */
#define METER_VOLTAGE_DIVISOR  10
#define METER_CURRENT_DIVISOR  1000
#define METER_POWER_DIVISOR    10

/* ─── Simple Metering (0x0702) attribute IDs ────────────────────────────── */
#ifndef EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID
#define EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID 0x0000
#endif
#ifndef EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_RECEIVED_ID
#define EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_RECEIVED_ID  0x0001
#endif
#ifndef EZB_ZCL_ATTR_METERING_STATUS_ID
#define EZB_ZCL_ATTR_METERING_STATUS_ID                      0x0200
#endif
#ifndef EZB_ZCL_ATTR_METERING_UNIT_OF_MEASURE_ID
#define EZB_ZCL_ATTR_METERING_UNIT_OF_MEASURE_ID             0x0300
#endif
#ifndef EZB_ZCL_ATTR_METERING_MULTIPLIER_ID
#define EZB_ZCL_ATTR_METERING_MULTIPLIER_ID                  0x0301
#endif
#ifndef EZB_ZCL_ATTR_METERING_DIVISOR_ID
#define EZB_ZCL_ATTR_METERING_DIVISOR_ID                     0x0302
#endif
#ifndef EZB_ZCL_ATTR_METERING_SUMMATION_FORMATTING_ID
#define EZB_ZCL_ATTR_METERING_SUMMATION_FORMATTING_ID        0x0303
#endif
#ifndef EZB_ZCL_ATTR_METERING_METERING_DEVICE_TYPE_ID
#define EZB_ZCL_ATTR_METERING_METERING_DEVICE_TYPE_ID        0x0306
#endif

/* Metering scale: raw = round(kWh * 100), i.e. Multiplier=1, Divisor=100.
 * NOT a free choice — this matches the gateway's existing hard-coded
 * `/100.0f` in zb_action_handler / zb_read_attr_resp_handler, which does
 * NOT read back Metering's own Multiplier/Divisor attributes. We still
 * set Multiplier/Divisor correctly per spec for any other ZCL-compliant
 * client, but the raw values themselves must stay on the /100 convention
 * if/when this particular gateway is updated to parse this device. */
#define METER_ENERGY_MULTIPLIER 1
#define METER_ENERGY_DIVISOR    100

/* ─── ZCL config-report cadence for the live Electrical Measurement attrs ─
 * Reportable-change thresholds are in raw (post-scaling) units. */
#define METER_REPORT_MIN_INTERVAL_S      2   /* don't report faster than this */
#define METER_REPORT_MAX_INTERVAL_S      60  /* always report at least this often */
#define METER_VOLTAGE_REPORTABLE_CHANGE  2   /* 0.2 V  (divisor 10) */
#define METER_CURRENT_REPORTABLE_CHANGE  20  /* 20 mA  (divisor 1000) */
#define METER_POWER_REPORTABLE_CHANGE    5   /* 0.5 W  (divisor 10) */

/* ─── Electrical Measurement — additional attribute IDs ──────────────────── */
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_APPARENT_POWER_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_APPARENT_POWER_ID      0x050F
#endif
#ifndef EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_POWER_FACTOR_ID
#define EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_POWER_FACTOR_ID        0x0510
#endif

/* ─── Temperature Measurement (0x0402) ───────────────────────────────────────
 * Exposes the BL0939 on-chip die temperature (TPS1 register, bytes 28-29
 * of the 35-byte UART packet). Standard ZCL cluster recognized by any
 * coordinator. MeasuredValue unit: int16 in 0.01 °C steps. */
#ifndef EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT
#define EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT                 0x0402
#endif
#ifndef EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID
#define EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID     0x0000
#endif
#ifndef EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MIN_MEASURED_VALUE_ID
#define EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MIN_MEASURED_VALUE_ID 0x0001
#endif
#ifndef EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MAX_MEASURED_VALUE_ID
#define EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MAX_MEASURED_VALUE_ID 0x0002
#endif

/* BL0939 operating range per datasheet section 1.7.2, in 0.01°C units */
#define METER_TEMP_MIN_RAW  (-4000)   /* -40.00 °C */
#define METER_TEMP_MAX_RAW  (10500)   /* 105.00 °C */

/* ─── re-pair button (D1 / GPIO1 on the XIAO ESP32C6) ───────────────────
 * Wire D1 to GND only — NOT to 5V. ESP32-C6 GPIOs are 3.3V logic, not 5V
 * tolerant; shorting D1 to 5V risks damaging that pin. Internal pull-up
 * is enabled in software, so D1-to-GND is all the wiring needed (matches
 * Seeed's own D1 button reference wiring: pull-up + active-low to GND).
 * Hold for REPAIR_BUTTON_HOLD_MS to confirm — avoids a stray bounce or
 * accidental brush against GND triggering a full re-pair by accident. */
#define REPAIR_BUTTON_GPIO     GPIO_NUM_1
#define REPAIR_BUTTON_POLL_MS  50
#define REPAIR_BUTTON_HOLD_MS  3000

/* ─── device config (unchanged from the original mock; still valid v2.x) ─ */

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
    }