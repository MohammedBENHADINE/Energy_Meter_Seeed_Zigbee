/*
 * XIAO ESP32C6 Energy Meter — Zigbee end-device code
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Two Zigbee endpoints, one per BL0939 CT channel. Each endpoint is a
 * standalone HA "Metering Device" (0x0501): Basic + Electrical
 * Measurement(0x0B04) + Simple Metering(0x0702). No On/Off cluster —
 * measurement-only, like a clamp-on energy meter (no relay on this board).
 *
 * This intentionally mirrors how a standard-ZCL commercial energy monitor
 * (e.g. BITUO SPM01, as listed on zigbee2mqtt) identifies itself, rather
 * than Tuya's proprietary 0xEF00 datapoint cluster (e.g. TS0601
 * bidirectional energy meter) — so any ZCL-speaking gateway/hub can
 * recognize and parse it without vendor-specific work. The TS0601
 * reference's "bidirectional" (import/export) idea is kept, just
 * expressed the standard way: CurrentSummationDelivered/Received, fed
 * from the BL0939's own signed per-channel pulse counter.
 *
 * API note: this targets ESP Zigbee SDK v2.x (espressif/esp-zigbee-lib
 * >=2.0.0, per idf_component.yml) — the `ezb_` "Core API" + esp_zigbee.h,
 * NOT the older v1.x `esp_zb_` API. See the chat writeup for which symbols
 * here are directly confirmed against the SDK's v2.x docs/examples vs.
 * pattern-derived from the confirmed naming convention (cluster/attribute
 * ID numbers are real ZCL spec values either way, guarded with #ifndef in
 * zb_meter.h so this compiles even if the SDK spells an enum differently).
 */

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "status_led.h"

#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "esp_zigbee.h"

#include "zb_meter.h"
#include "metering.h"
#include "energy_accum.h"

static const char *TAG = "ZB_METER";

#define METER_POLL_MS  2000   /* matches metering.c's own poll cadence */

/* Per-channel bidirectional energy state (see energy_accum.h). */
static energy_accum_t s_accum_ch1;
static energy_accum_t s_accum_ch2;

/* ─── small helpers ──────────────────────────────────────────────────────── */

/* Pack a uint64 value (already range-limited to 48 bits by the caller)
 * into the 6-byte little-endian buffer ZCL uses on the wire for 48-bit
 * attributes. Matches how the gateway's own code reads this back
 * (`memcpy(&raw, val, 6)` into a zeroed uint64 on a little-endian MCU). */
static void u48_pack_le(uint8_t out[6], uint64_t value)
{
    for (int i = 0; i < 6; i++) {
        out[i] = (uint8_t)(value & 0xFF);
        value >>= 8;
    }
}

/* Set a local attribute value, then immediately push an unsolicited
 * report for it. The set_attr_value call is what matters for gateways
 * that *poll* (Read Attribute) — like this project's own gateway, which
 * reads Electrical Measurement / Metering on a timer rather than waiting
 * for reports. The report_attr_cmd_req call is the bonus for ZCL
 * ecosystems that bind + listen for reports instead (Z2M, ZHA, deCONZ).
 * Both are confirmed v2.x APIs (ezb_zcl_set_attr_value /
 * ezb_zcl_report_attr_cmd_req) — see chat writeup. */
static void meter_push_attr(uint8_t ep, uint16_t cluster_id, uint16_t attr_id, void *value_p)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    /* Captured as plain int (not the SDK's actual status enum type, which
     * isn't confirmed) -- enum-to-int is always a safe implicit
     * conversion in C, so this doesn't require knowing that type's exact
     * name. ZCL status conventions are virtually always 0x00 = success;
     * anything else means this specific set failed and the attribute
     * store was NOT updated, which a poller like our own gateway would
     * see as "never changes" -- exactly the Board Temp symptom. */
    int set_status = (int)ezb_zcl_set_attr_value(ep, cluster_id, EZB_ZCL_CLUSTER_SERVER,
                            attr_id, EZB_ZCL_STD_MANUF_CODE, value_p, false);
    esp_zigbee_lock_release();
    if (set_status != 0) {
        ESP_LOGW(TAG, "[EP%d] set_attr_value FAILED: cluster=0x%04x attr=0x%04x status=0x%02x",
                 ep, cluster_id, attr_id, set_status);
    }

    ezb_zcl_report_attr_cmd_t report_cmd = {
        .cmd_ctrl = {
            .fc.direction       = EZB_ZCL_CMD_DIRECTION_TO_CLI,
            .dst_addr.addr_mode = EZB_ADDR_MODE_NONE,  /* sends via binding table */
            .src_ep             = ep,
            .cluster_id         = cluster_id,
        },
        .payload = {
            .attr_id = attr_id,
        },
    };
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_zcl_report_attr_cmd_req(&report_cmd);
    esp_zigbee_lock_release();
}

/* ─── push one channel's latest reading into its endpoint's attributes ──── */

static void meter_update_channel(uint8_t ep, energy_accum_t *acc,
                                  const bl0939_reading_t *r, int ch)
{
    float voltage      = r->voltage;
    float current      = (ch == 1) ? r->current_1 : r->current_2;
    float active_power = (ch == 1) ? r->power_1   : r->power_2;
    int32_t raw_cf     = (ch == 1) ? r->cf1_cnt   : r->cf2_cnt;

    /* --- chip-measured quantities (straight from the BL0939) --- */
    uint16_t v_raw = (uint16_t)lroundf(voltage      * METER_VOLTAGE_DIVISOR);
    uint16_t i_raw = (uint16_t)lroundf(current      * METER_CURRENT_DIVISOR);
    int16_t  p_raw = (int16_t)lroundf(active_power  * METER_POWER_DIVISOR);

    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_ELECTRICAL_MEASUREMENT,
                     EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_VOLTAGE_ID, &v_raw);
    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_ELECTRICAL_MEASUREMENT,
                     EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_CURRENT_ID, &i_raw);
    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_ELECTRICAL_MEASUREMENT,
                     EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_ACTIVE_POWER_ID, &p_raw);

    /* apparent_power (S = V × I) is kept as an internal value only -- it
     * feeds the Power Factor fallback formula below and the debug log,
     * but is no longer exposed as its own ZCL attribute: it's derived,
     * not something the BL0939 measures directly. */
    float apparent_power = voltage * current;

    /* --- power factor: hardware measurement preferred over derived.
     * BL0939 A_CORNER/B_CORNER give the real phase angle between V and I
     * zero-crossings (updated every 60s via bl0939_read_phase()).
     * Falls back to P/S until phase_valid = true. */
    float pf;
    if (r->phase_valid) {
        pf = (ch == 1) ? r->power_factor_1 : r->power_factor_2;
    } else {
        pf = (apparent_power > 0.5f) ? (active_power / apparent_power) : 1.0f;
    }
    if (pf >  1.0f) pf =  1.0f;
    if (pf < -1.0f) pf = -1.0f;
    int8_t pf_raw = (int8_t)lroundf(pf * 100.0f);
    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_ELECTRICAL_MEASUREMENT,
                     EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_POWER_FACTOR_ID, &pf_raw);

    /* --- board temperature (BL0939 TPS1 on-chip die sensor).
     * Same physical sensor on both channels; both endpoints carry it
     * so each endpoint is fully self-contained. Unit: int16, 0.01°C. */
    int16_t temp_raw = (int16_t)lroundf(r->temp_internal_c * 100.0f);
    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_TEMPERATURE_MEASUREMENT,
                     EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MEASURED_VALUE_ID, &temp_raw);

    /* --- bidirectional energy (from BL0939 signed CF pulse counter) --- */
    energy_accum_update(acc, raw_cf);
    uint64_t delivered_centikwh = energy_accum_delivered_centikwh(acc);
    uint64_t received_centikwh  = energy_accum_received_centikwh(acc);

    uint8_t delivered_u48[6];
    uint8_t received_u48[6];
    u48_pack_le(delivered_u48, delivered_centikwh);
    u48_pack_le(received_u48,  received_centikwh);

    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_METERING,
                     EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID, delivered_u48);
    meter_push_attr(ep, EZB_ZCL_CLUSTER_ID_METERING,
                     EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_RECEIVED_ID, received_u48);

    ESP_LOGD(TAG, "[EP%d] V=%.1f I=%.3f P=%.1f S=%.1f PF=%.2f(%s) T=%.1f°C"
                  " | del=%.2f kWh rec=%.2f kWh",
             ep, voltage, current, active_power, apparent_power, pf,
             r->phase_valid ? "hw" : "drv", r->temp_internal_c,
             delivered_centikwh / 100.0f, received_centikwh / 100.0f);
}

static void meter_poll_task(void *pvParameters)
{
    energy_accum_init(&s_accum_ch1);
    energy_accum_init(&s_accum_ch2);

    while (1) {
        bl0939_reading_t r;
        if (metering_get_latest(&r)) {
            meter_update_channel(ESP_ZIGBEE_METER_CH1_EP_ID, &s_accum_ch1, &r, 1);
            meter_update_channel(ESP_ZIGBEE_METER_CH2_EP_ID, &s_accum_ch2, &r, 2);
        }
        vTaskDelay(pdMS_TO_TICKS(METER_POLL_MS));
    }
}

/* ─── commissioning (unchanged logic from the validated mock) ──────────── */

static bool esp_zigbee_app_signal_handler(const ezb_app_signal_t *app_signal)
{
    ezb_app_signal_type_t signal_type = ezb_app_signal_get_type(app_signal);

    switch (signal_type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Initialize Zigbee stack");
        status_led_set(LED_STATE_IDLE);
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        break;
    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal));
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Device started up in%s factory-reset mode", ezb_bdb_is_factory_new() ? "" : " non");
            if (ezb_bdb_is_factory_new()) {
                status_led_set(LED_STATE_STEERING);
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
            } else {
                /* Non-factory-new: we have stored credentials — trigger steering
                 * so the stack actually attempts to rejoin the network. Without
                 * this, the device just sits idle after the reboot signal. */
                ESP_LOGI(TAG, "Device reboot — rejoining network");
                status_led_set(LED_STATE_STEERING);
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
            }
        } else if (status == EZB_BDB_STATUS_IN_PROGRESS) {
            /* Stack is busy — do not re-trigger, just wait for the next signal */
            ESP_LOGD(TAG, "%s in progress — waiting", ezb_app_signal_to_string(signal_type));
        } else {
            /* Genuine failure — retry initialization after a short pause.
             * We cannot vTaskDelay here (stack context), so just log and
             * let the stack recover; it will re-fire the signal. */
            status_led_set(LED_STATE_IDLE);
            ESP_LOGW(TAG, "%s failed (0x%02x) — will retry",
                     ezb_app_signal_to_string(signal_type), status);
            ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        }
    } break;
    case EZB_BDB_SIGNAL_STEERING: {
        ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal));
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ezb_extpanid_t extended_pan_id;
            ezb_nwk_get_extended_panid(&extended_pan_id);
            ESP_LOGI(TAG, "Joined network successfully: PAN ID(0x%04hx, EXT: 0x%llx), Channel(%d), Short Address(0x%04hx)",
                     ezb_nwk_get_panid(), extended_pan_id.u64, ezb_nwk_get_current_channel(), ezb_nwk_get_short_address());
            status_led_set(LED_STATE_JOINED);
        } else {
            ESP_LOGW(TAG, "Failed to join network with status(0x%02x), retrying", status);
            status_led_set(LED_STATE_STEERING);
            ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
        }
    } break;
    case EZB_ZDO_SIGNAL_LEAVE:
        ESP_LOGW(TAG, "Left the network");
        status_led_set(LED_STATE_IDLE);
        break;
    default:
        ESP_LOGI(TAG, "Zigbee APP Signal: %s(type: 0x%02x)", ezb_app_signal_to_string(signal_type), signal_type);
        break;
    }
    return true;
}

/* ─── ZCL core action handler ───────────────────────────────────────────
 * Nothing on this device is writable (measurement-only, no relay), so
 * there's no SetAttributeValue handling to do — just log anything
 * unexpected and the default-response confirmations, same as the
 * original mock. */

static void esp_zigbee_zcl_core_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    switch (callback_id) {
    case EZB_ZCL_CORE_SET_ATTR_VALUE_CB_ID: {
        ezb_zcl_set_attr_value_message_t *m = (ezb_zcl_set_attr_value_message_t *)message;
        if (m) {
            ESP_LOGW(TAG, "Unexpected write attempt: endpoint(%d) cluster(0x%04x)",
                      m->info.dst_ep, m->info.cluster_id);
        }
    } break;
    case EZB_ZCL_CORE_DEFAULT_RSP_CB_ID: {
        ezb_zcl_cmd_default_rsp_message_t *default_rsp = (ezb_zcl_cmd_default_rsp_message_t *)message;
        ESP_LOGI(TAG, "Received ZCL Default Response with status(0x%02x)", default_rsp->in.status_code);
    } break;
    default:
        ESP_LOGW(TAG, "ZCL Core Action: ID(0x%04lx)", callback_id);
        break;
    }
}

/* ─── endpoint construction: Basic + Electrical Measurement + Metering ──
 *
 * Electrical Measurement naming below is now CONFIRMED — your build's
 * compiler error caught my original guess: the SDK spells it out in
 * full (ezb_zcl_electrical_measurement_...), not the v1.x-style
 * "electrical_meas" abbreviation. Fixed throughout this function.
 *
 * STILL UNVERIFIED: ezb_zcl_metering_create_cluster_desc(),
 * ezb_zcl_metering_cluster_desc_add_attr(), and the meter_cfg field
 * names (current_summation_delivered/status/unit_of_measure) are still
 * pattern-derived the same way electrical_meas was before your build
 * corrected it. Expect a similar compiler hint here if the name's off —
 * paste the error and I'll fix it the same way (this is exactly how the
 * electrical_measurement fix above happened: your compiler is more
 * authoritative than my guesses, since it's reading your actual headers). */

static ezb_af_ep_desc_t create_meter_endpoint(uint8_t ep_id, const char *model_identifier)
{
    /* --- Basic cluster (confirmed pattern) --- */
    ezb_zcl_basic_cluster_server_config_t basic_cfg = {
        .zcl_version  = EZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = EZB_ZCL_BASIC_POWER_SOURCE_DEFAULT_VALUE,
    };
    ezb_zcl_cluster_desc_t basic_desc = ezb_zcl_basic_create_cluster_desc(&basic_cfg, EZB_ZCL_CLUSTER_SERVER);
    ezb_zcl_basic_cluster_desc_add_attr(basic_desc, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, (void *)ESP_MANUFACTURER_NAME);
    ezb_zcl_basic_cluster_desc_add_attr(basic_desc, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, (void *)model_identifier);

    /* --- Electrical Measurement cluster (pattern-derived, see note above) --- */
    uint32_t measurement_type = 0x00000001; /* bit0: Active measurement, AC — the only thing actually chip-measured */
    ezb_zcl_electrical_measurement_cluster_server_config_t elec_cfg = {
        .measurement_type = measurement_type,
    };
    ezb_zcl_cluster_desc_t elec_desc =
        ezb_zcl_electrical_measurement_create_cluster_desc(&elec_cfg, EZB_ZCL_CLUSTER_SERVER);

    uint16_t zero_u16 = 0;
    int16_t  zero_s16 = 0;
    int8_t   zero_s8  = 0;
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_VOLTAGE_ID, &zero_u16);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_RMS_CURRENT_ID, &zero_u16);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_ACTIVE_POWER_ID, &zero_s16);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_POWER_FACTOR_ID, &zero_s8);

    uint16_t v_mul = 1, v_div = METER_VOLTAGE_DIVISOR;
    uint16_t i_mul = 1, i_div = METER_CURRENT_DIVISOR;
    uint16_t p_mul = 1, p_div = METER_POWER_DIVISOR;
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_VOLTAGE_MULTIPLIER_ID, &v_mul);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_VOLTAGE_DIVISOR_ID, &v_div);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_CURRENT_MULTIPLIER_ID, &i_mul);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_CURRENT_DIVISOR_ID, &i_div);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_POWER_MULTIPLIER_ID, &p_mul);
    ezb_zcl_electrical_measurement_cluster_desc_add_attr(elec_desc, EZB_ZCL_ATTR_ELECTRICAL_MEASUREMENT_AC_POWER_DIVISOR_ID, &p_div);

    /* --- Simple Metering cluster (pattern-derived, see note above) ---
     * CurrentSummationDelivered/Status/UnitOfMeasure are the cluster's
     * mandatory attributes; everything else is added as optional. */
    uint8_t zero_u48[6] = {0};
    ezb_zcl_metering_cluster_server_config_t meter_cfg = {
        .current_summation_delivered = 0,   /* see u48 note in chat writeup if this field turns out to be a byte array instead of an integer */
        .status                      = 0x00,
        .unit_of_measure             = 0x00, /* 0x00 = kWh */
    };
    ezb_zcl_cluster_desc_t metering_desc =
        ezb_zcl_metering_create_cluster_desc(&meter_cfg, EZB_ZCL_CLUSTER_SERVER);

    ezb_zcl_metering_cluster_desc_add_attr(metering_desc, EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_RECEIVED_ID, zero_u48);

    uint32_t energy_mul = METER_ENERGY_MULTIPLIER;
    uint32_t energy_div = METER_ENERGY_DIVISOR;
    uint8_t  summation_formatting = 0xE2; /* suppress leading zeros, 6 digits left, 2 right of decimal */
    uint8_t  metering_device_type = 0x00; /* 0x00 = Electric Metering */
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc, EZB_ZCL_ATTR_METERING_MULTIPLIER_ID, &energy_mul);
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc, EZB_ZCL_ATTR_METERING_DIVISOR_ID, &energy_div);
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc, EZB_ZCL_ATTR_METERING_SUMMATION_FORMATTING_ID, &summation_formatting);
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc, EZB_ZCL_ATTR_METERING_METERING_DEVICE_TYPE_ID, &metering_device_type);

    /* --- Temperature Measurement cluster (0x0402) ---
     * BL0939 on-chip die temperature from TPS1 register (bytes 28-29 of
     * the 35-byte packet). Same sensor on both channels; both endpoints
     * carry it so each is self-contained. MeasuredValue init = 0x8000
     * (ZCL "not available") until first real reading arrives.
     *
     * FIX ATTEMPT #2: the previous {0} blank-init was the actual gap, not
     * a duplicate-attribute conflict (that theory is now falsified -- the
     * device log showed identical status=0x01 failures with or without
     * the extra add_attr() call). Compare against the Metering cluster's
     * config just below this function, which uses NAMED designated
     * initializers (.current_summation_delivered, .status,
     * .unit_of_measure) for its own mandatory attributes -- and Metering's
     * CurrentSummationDelivered demonstrably DOES update correctly via
     * this same push mechanism. Temperature's config never got the same
     * treatment; {0} is a blank placeholder, not a verified value. Trying
     * the equivalent named field here, following the exact same naming
     * convention (ZCL "MeasuredValue" -> snake_case) as the three other
     * confirmed field names in this file. If this field name is wrong,
     * the compiler error will name the real one -- same resolution path
     * that already fixed the Electrical Measurement cluster naming
     * earlier in this project. */
    ezb_zcl_temperature_measurement_cluster_server_config_t temp_cfg = {
        .measured_value = (int16_t)0x8000, /* ZCL "not available" sentinel */
    };
    ezb_zcl_cluster_desc_t temp_desc =
        ezb_zcl_temperature_measurement_create_cluster_desc(&temp_cfg, EZB_ZCL_CLUSTER_SERVER);

    /* Do NOT also add_attr() MeasuredValue here -- it's the cluster's
     * mandatory attribute, already created above from temp_cfg. */

    /* Add min/max as optional attributes — the config struct only holds the
     * mandatory MeasuredValue; min/max are added separately. */
    int16_t temp_min = METER_TEMP_MIN_RAW;
    int16_t temp_max = METER_TEMP_MAX_RAW;
    ezb_zcl_temperature_measurement_cluster_desc_add_attr(temp_desc,
        EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MIN_MEASURED_VALUE_ID, &temp_min);
    ezb_zcl_temperature_measurement_cluster_desc_add_attr(temp_desc,
        EZB_ZCL_ATTR_TEMPERATURE_MEASUREMENT_MAX_MEASURED_VALUE_ID, &temp_max);

    /* --- endpoint: bundle all clusters, identify as a Metering Device --- */
    ezb_af_ep_config_t ep_config = {
        .ep_id              = ep_id,
        .app_profile_id     = EZB_AF_HA_PROFILE_ID,
        .app_device_id      = EZB_HA_METER_INTERFACE_DEVICE_ID,
        .app_device_version = 0,
    };
    ezb_af_ep_desc_t ep_desc = ezb_af_create_endpoint_desc(&ep_config);

    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, basic_desc));
    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, elec_desc));
    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, metering_desc));
    ESP_ERROR_CHECK(ezb_af_endpoint_add_cluster_desc(ep_desc, temp_desc));

    return ep_desc;
}

esp_err_t esp_zigbee_create_meter_device(void)
{
    ezb_af_device_desc_t dev_desc = ezb_af_create_device_desc();

    ezb_af_ep_desc_t ep1 = create_meter_endpoint(ESP_ZIGBEE_METER_CH1_EP_ID, ESP_MODEL_IDENTIFIER_CH1);
    ezb_af_ep_desc_t ep2 = create_meter_endpoint(ESP_ZIGBEE_METER_CH2_EP_ID, ESP_MODEL_IDENTIFIER_CH2);

    ESP_ERROR_CHECK(ezb_af_device_add_endpoint_desc(dev_desc, ep1));
    ESP_ERROR_CHECK(ezb_af_device_add_endpoint_desc(dev_desc, ep2));
    ESP_ERROR_CHECK(ezb_af_device_desc_register(dev_desc));

    ezb_zcl_core_action_handler_register(esp_zigbee_zcl_core_action_handler);

    return ESP_OK;
}

esp_err_t esp_zigbee_setup_commissioning(void)
{
    ezb_aps_secur_enable_distributed_security(false);
    ESP_ERROR_CHECK(ezb_bdb_set_primary_channel_set(ESP_ZIGBEE_PRIMARY_CHANNEL_MASK));
    ESP_ERROR_CHECK(ezb_bdb_set_secondary_channel_set(ESP_ZIGBEE_SECONDARY_CHANNEL_MASK));
    ESP_ERROR_CHECK(ezb_app_signal_add_handler(esp_zigbee_app_signal_handler));
    return ESP_OK;
}

static void esp_zigbee_stack_main_task(void *pvParameters)
{
    esp_zigbee_config_t config = ESP_ZIGBEE_DEFAULT_CONFIG();

    ESP_ERROR_CHECK(esp_zigbee_init(&config));
    ESP_ERROR_CHECK(esp_zigbee_setup_commissioning());
    ESP_ERROR_CHECK(esp_zigbee_create_meter_device());

    /* Safe to start polling now — both endpoints' attributes exist with
     * their zero-initialized defaults. Real readings start flowing as
     * soon as metering_start()'s task (in app_main) has its first sample. */
    xTaskCreate(meter_poll_task, "meter_poll", 4096, NULL, 4, NULL);

    ESP_ERROR_CHECK(esp_zigbee_start(false));

    esp_zigbee_launch_mainloop();

    esp_zigbee_deinit();
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nvs_flash_init_partition(ESP_ZIGBEE_STORAGE_PARTITION_NAME));

     /* External antenna: GPIO3 low = enable RF switch, GPIO14 high = external */
    gpio_config_t ant_io = {
        .pin_bit_mask = (1ULL << 3) | (1ULL << 14),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&ant_io);
    gpio_set_level(3,  0);
    gpio_set_level(14, 1);
    ESP_LOGI(TAG, "External antenna enabled");

    status_led_start();

    /* Metering subsystem: starts the BL0939 polling task independently of
     * Zigbee. meter_poll_task (above) reads its latest snapshot. */
    metering_start();

    ESP_LOGI(TAG, "Start ESP Zigbee Stack (2-channel energy meter: Electrical Measurement + Metering)");
    xTaskCreate(esp_zigbee_stack_main_task, "Zigbee_main", 4096, NULL, 5, NULL);
}