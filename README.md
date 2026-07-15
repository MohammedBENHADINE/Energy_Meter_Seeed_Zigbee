# XIAO ESP32C6 — 2-Channel Zigbee Energy Meter

Custom ESP-IDF firmware for the [Seeed Studio XIAO 2-Channel Wi-Fi AC Energy Meter](https://wiki.seeedstudio.com/2_channel_wifi_ac_energy_meter/), replacing the stock ESPHome firmware with a Zigbee End Device that reports live electrical measurements to a custom Zigbee coordinator / RainMaker gateway.

---

## Hardware

| Item | Detail |
|---|---|
| SoC | Seeed XIAO ESP32-C6 |
| Metering IC | Shanghai Belling BL0939 (dual-channel AC energy AFE) |
| Sensing method | Current Transformer (CT clamps) — 2 independent channels |
| Voltage sensing | ZMPT107-1 voltage transformer (shared, single VP input) |
| Current burden | 2 × 0.3 Ω per channel (R6/R7 CH1, R23/R24 CH2) |
| AC input | 100–240 V, 50/60 Hz |
| Max current | ~35 A per channel (hardware-limited by CT and burden) |

### Pin assignment

| Signal | XIAO pin | ESP32-C6 GPIO | Direction |
|---|---|---|---|
| BL0939 UART TX (to IC RX) | D6 | GPIO16 | Out |
| BL0939 UART RX (from IC TX) | D7 | GPIO17 | In |
| Status LED | D8 | GPIO19 | Out (active-low) |
| Reset / EN button | EN pin | — | Hardware reset only |

> **Important — no join button:** The EN button on this board is wired to the ESP32-C6 ENABLE pin. Pressing it performs a hard reset; it is **not** a GPIO and cannot be used as a software join trigger. Zigbee joining is handled automatically on boot (see Pairing section below).

---

## BL0939 IC — full feature map

The BL0939 (Shanghai Belling, datasheet v1.2) is a calibration-free dual-channel AC energy metering AFE with a built-in clock. It integrates 3 Sigma-Delta ADCs (two current, one voltage) and a DSP that computes all measurements in hardware. Here is its complete feature set and how this firmware uses it.

### What the IC measures — register map

| Register | Addr | Type | Update rate | Used by firmware | Notes |
|---|---|---|---|---|---|
| IA_FAST_RMS | 0x00 | u24 | Per half-cycle (~10 ms) | Not currently | For overcurrent/leakage detection only |
| IA_WAVE | 0x01 | s24 | 7.8 kHz | Not currently | Instantaneous current waveform, ch1 |
| IB_WAVE | 0x02 | s24 | 7.8 kHz | Not currently | Instantaneous current waveform, ch2 |
| V_WAVE | 0x03 | s24 | 7.8 kHz | Not currently | Instantaneous voltage waveform |
| IA_RMS | 0x04 | u24 | 400 ms | ✅ current_1 | |
| IB_RMS | 0x05 | u24 | 400 ms | ✅ current_2 | |
| V_RMS | 0x06 | u24 | 400 ms | ✅ voltage | Shared single VP input |
| IB_FAST_RMS | 0x07 | u24 | Per half-cycle | Not currently | For overcurrent/leakage detection only |
| A_WATT | 0x08 | s24 | 400 ms | ✅ power_1 | Signed: negative = export |
| B_WATT | 0x09 | s24 | 400 ms | ✅ power_2 | |
| CFA_CNT | 0x0A | s24 | Continuous | ✅ energy_1 | Algebraic (import − export) |
| CFB_CNT | 0x0B | s24 | Continuous | ✅ energy_2 | |
| A_CORNER | 0x0C | u16 | On current ZX | ✅ phase_angle_1 | Not in 35-byte packet; separate read |
| B_CORNER | 0x0D | u16 | On current ZX | ✅ phase_angle_2 | Not in 35-byte packet; separate read |
| TPS1 | 0x0E | u10 | 100 ms | ✅ temp_internal_c | On-chip die temperature |
| TPS2 | 0x0F | u10 | 100 ms | Not currently | External VT pin sensor |

### The 35-byte packet — one read gets almost everything

Sending `{0x55, 0xAA}` returns a fixed 35-byte packet at 4800 baud in ~77 ms. It contains all registers except A_CORNER and B_CORNER (phase). The firmware reads this packet every **2 seconds** and decodes all available fields.

```
Byte  0     : Header 0x55
Bytes  1- 3 : IA_FAST_RMS  (decoded, not reported to Zigbee)
Bytes  4- 6 : IA_RMS        → current_1
Bytes  7- 9 : IB_RMS        → current_2
Bytes 10-12 : V_RMS         → voltage
Bytes 13-15 : IB_FAST_RMS  (decoded, not reported to Zigbee)
Bytes 16-18 : A_WATT        → power_1  (signed)
Bytes 19-21 : B_WATT        → power_2  (signed)
Bytes 22-24 : CFA_CNT       → energy_1
Bytes 25-27 : CFB_CNT       → energy_2
Bytes 28-29 : TPS1          → temp_internal_c
Byte  30    : 0x00 reserved
Bytes 31-32 : TPS2          (decoded, not currently reported)
Byte  33    : 0x00 reserved
Byte  34    : CHECKSUM
```

### Phase angle — separate read, slower cadence

A_CORNER (0x0C) and B_CORNER (0x0D) are **not** in the 35-byte packet. They require individual 2-byte register reads (`{0x55, addr}` → 4-byte reply). The firmware reads these every **30 seconds** — phase angle on a typical load changes slowly and does not need 2-second resolution.

Conversion formula from the datasheet (section 2.9):

```
phase_angle (rad) = 2π × CORNER_raw × (f_line / f_sampling)
                  = 2π × CORNER_raw × (50 / 1,000,000)
```

Phase angle in degrees is logged to the console but not yet reported to Zigbee (no standard ZCL attribute for it in the current cluster model).

### Energy total — no hardware register, summed in code

The BL0939 has **no total-energy register**. CFA_CNT and CFB_CNT are per-channel only. `energy_total = energy_1 + energy_2` is computed in `bl0939.c`. This has no impact on accuracy — the IC's internal integrator runs continuously and the counts accumulate correctly regardless of how often the firmware reads them.

### Temperature conversion

TPS1 is available in the 35-byte packet (bytes 28–29). Conversion formula from datasheet section 2.11:

```
T (°C) = (170 / 448) × (TPS1_raw / 2 − 32) − 45
```

A reading of 0 means the temperature measurement is unavailable (chip not yet warmed up). The firmware logs a warning if `temp_internal_c` drops below −40°C or exceeds 105°C (operating limits per datasheet).

### Polling cadence rationale

| Measurement | Poll interval | Reason |
|---|---|---|
| V, I, P, Energy, Temperature | 2 s | BL0939 RMS registers refresh every 400 ms; 2 s gives 5 hardware updates between reads — more than sufficient |
| Phase angle (A_CORNER, B_CORNER) | 30 s | Phase changes slowly on real loads; separate register reads add ~20 ms each |
| Zigbee attribute update | 5 s | Attribute update task wakes independently; gateway polls on 45 s interval |

### IC features not currently implemented

| Feature | IC registers | Notes |
|---|---|---|
| Fast RMS overcurrent alarm | IA/IB_FAST_RMS (0x00, 0x07) + IA/IB_FAST_RMS_CTRL (0x10, 0x1E) | Hardware alarm on I_leak/CF pins; software threshold comparison also possible |
| Apparent power (VA) | Derived: V × I | Trivial computation once V and I are available |
| Power factor | Derived: cos(phase_angle) | Once phase is read, one `cosf()` call |
| Bidirectional energy metering | CFA_CNT/CFB_CNT sign | Negative count = net export; split into import/export for solar use |
| External temperature sensor | TPS2 (0x0F) | Requires thermistor on VT pin |
| Energy persistence across power cycles | NVS | The BL0939 has **no non-volatile memory**. Every register — including CFA_CNT and CFB_CNT — resets to zero on any power loss or reset, with no awareness of past sessions. Within a continuous powered session, the counters accumulate correctly and can be polled at any cadence (every 4 hours is as valid as every 2 seconds — the IC integrates energy in hardware between reads). Across sessions, all history is lost. Fix: write cf1_cnt/cf2_cnt to NVS every 60 s and restore as an offset on boot. A 60 s write cadence means at most 60 s of energy lost on an unexpected cut — a fraction of a Wh at typical home loads. |
| Waveform sampling | IA/IB/V_WAVE (0x01–0x03) | 24-bit signed samples at 7.8 kHz; useful for harmonic analysis via SPI |

---

## Firmware architecture

```
app_main()
    ├── metering_start()            BL0939 polling task
    │       ├── bl0939_read()       Every 2s: UART1, 4800 baud 8N2 → full 35-byte packet
    │       │       └── V, I×2, P×2, E×2, Tdie, FastRMS×2
    │       ├── bl0939_read_phase() Every 30s: individual reads of A_CORNER, B_CORNER
    │       │       └── phase_angle×2
    │       └── mutex snapshot (metering_get_latest)
    │
    ├── attr_update_task()          ZCL attribute writer (every 5 s)
    │       ├── metering_get_latest()
    │       └── ezb_zcl_set_attr_value() × 8 (4 attrs × 2 endpoints)
    │
    └── esp_zigbee_stack_main_task()
            ├── esp_zigbee_init()
            ├── commissioning setup (channel, signal handler)
            ├── build_meter_endpoint() × 2  (EP10, EP11)
            └── esp_zigbee_launch_mainloop()
```


The metering task and the Zigbee stack run on independent FreeRTOS tasks. A mutex protects the shared reading snapshot. The Zigbee lock (`esp_zigbee_lock_acquire`) is held only for the brief attribute-write burst.

---

## BL0939 metering IC

### UART protocol

- **Port:** UART1 (GPIO16 TX, GPIO17 RX)
- **Baud / framing:** 4800 baud, 8 data bits, no parity, **2 stop bits**
- **Read cycle:** send `{0x55, 0xAA}`, receive fixed **35-byte** packet
- **Checksum:** sum of bytes [0..33] plus `0x55`, low byte XOR `0xFF` = byte [34]
- **Poll interval:** every **2 seconds** (configurable via `METERING_POLL_MS`)

### 35-byte packet layout

| Offset | Field | Type | Used |
|---|---|---|---|
| 0 | Frame header | `0x55` | ✓ validated |
| 1–3 | IA fast RMS | u24 | — |
| 4–6 | **IA_RMS** (ch1 current) | u24 | ✓ |
| 7–9 | **IB_RMS** (ch2 current) | u24 | ✓ |
| 10–12 | **V_RMS** (voltage) | u24 | ✓ |
| 13–15 | IB fast RMS | u24 | — |
| 16–18 | **A_WATT** (ch1 power) | s24 | ✓ |
| 19–21 | **B_WATT** (ch2 power) | s24 | ✓ |
| 22–24 | **CFA_CNT** (ch1 energy) | s24 | ✓ |
| 25–27 | **CFB_CNT** (ch2 energy) | s24 | ✓ |
| 28–33 | TPS1/2, reserved | — | — |
| 34 | Checksum | u8 | ✓ validated |

### Calibration constants (CT mode)

Derived from the Seeed V1.0 schematic — matched to board component values:

| Constant | Formula | Notes |
|---|---|---|
| `BL0939_IREF` | `324004 × 0.3 / 1.218` | 0.3 Ω burden (R6/R7/R23/R24) |
| `BL0939_UREF` | `79931 × 24.9 × 1000 / (1.218 × 5 × 22000)` | R13 = 24.9 Ω, 5 × 22 kΩ divider |
| `BL0939_PREF` | `4046 × 0.3 × 24.9 × 1000 / (1.218² × 5 × 22000)` | |
| `BL0939_EREF` | full formula in `bl0939.h` | |

Values should read close to correct without calibration. If a small offset remains, adjust only those four defines in `components/bl0939/bl0939.h`.

---

## Zigbee interface

### Device identity

| Parameter | Value |
|---|---|
| Manufacturer | `XIAO` |
| Model | `2CH-METER` |
| Network role | End Device (ZED), non-sleepy |
| Keep-alive | 4000 ms |
| ED aging timeout | 64 minutes |
| Primary channel | 13 (matches gateway) |
| Secondary channels | all (0x07FFF800) |

### Endpoints

Two identical endpoints — one per CT channel:

| Endpoint | Channel | Description |
|---|---|---|
| **EP10** | CT Channel 1 | Full meter (V/I/P/Energy) |
| **EP11** | CT Channel 2 | Full meter (V/I/P/Energy) |

Each endpoint appears as an independent device in RainMaker. Voltage is physically shared (one VP input on the BL0939) but duplicated on both endpoints for a self-contained per-channel view.

### Clusters per endpoint

| Cluster | ID | Role | Attributes |
|---|---|---|---|
| Basic | 0x0000 | Server | ZCL version, power source, manufacturer, model |
| Identify | 0x0003 | Server | Identify time |
| On/Off | 0x0006 | Server | On/Off state (base endpoint — ignored by gateway) |
| **Electrical Measurement** | **0x0B04** | **Server** | RMSVoltage, RMSCurrent, ActivePower + AC scaling attrs |
| **Metering** | **0x0702** | **Server** | CurrentSummationDelivered, UnitOfMeasure, Multiplier, Divisor |

### ZCL attribute scaling

Zigbee attributes are integers. Scaling is self-described via the divisor attributes:

| Measurement | ZCL attr | Type | Divisor | Example |
|---|---|---|---|---|
| Voltage | RMSVoltage (0x0505) | int16 | 10 | 2304 → 230.4 V |
| Current | RMSCurrent (0x0508) | uint16 | 1000 | 1523 → 1.523 A |
| Active power | ActivePower (0x050B) | int16 | 10 | 3507 → 350.7 W (signed: negative = export) |
| Energy | CurrentSummationDelivered (0x0000) | uint48 | 100 | 1234 → 12.34 kWh |

> The energy divisor (100) matches the custom gateway's `float kwh = raw / 100.0f` handler. The gateway reads 6-byte uint48 via `memcpy(&raw, val, 6)`.

### Attribute update cadence

The `attr_update_task` wakes every **5 seconds** (`ZB_ATTR_UPDATE_MS`), reads the latest BL0939 snapshot, scales values to integers, and writes all 8 attributes under the Zigbee lock. The gateway polls these attributes at its own interval (45 s default in the current gateway config).

---

## Pairing / commissioning

### How joining works

On every boot, the firmware checks whether it has stored network credentials (in the `zb_storage` NVS partition):

- **Factory-new / no credentials:** starts **network steering** automatically — scans the configured channels, finds the coordinator's open network, and joins. No button press required. The coordinator must have its network open (permit-join active) when the meter boots.

- **Credentials present:** rejoins the existing network silently. No user action needed.

### How to trigger a new pairing (re-join)

There is no dedicated join button on this board (the EN pin is hardware reset only, not a GPIO). To force a fresh join:

**Option 1 — erase flash (full reset):**
```
idf.py -p PORT erase-flash flash monitor
```
This clears all NVS partitions including `zb_storage`, forcing a factory-new state on next boot.

**Option 2 — erase only the Zigbee storage partition:**
```
idf.py -p PORT erase-flash
```
Or use esptool directly to erase only the `zb_storage` offset (0x110000, 16 KB):
```
esptool.py -p PORT erase_region 0x110000 0x4000
```
On next boot, the device is factory-new and steers automatically.

**Option 3 — implement a software trigger (future):**  
Add a long-press detection on any free GPIO (D0/GPIO0 or D2/GPIO2 are available on the XIAO) and call `ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING)` under the Zigbee lock. This is not implemented in the current firmware.

### LED behaviour — current state

> **The LED (GPIO19, D8, active-low) is NOT currently used for Zigbee status indication.** It is controlled only by the On/Off ZCL attribute on the base endpoint (the inherited on_off_light cluster), meaning it toggles when the gateway sends an On/Off command.

There is no blink-during-pairing or join-success indication implemented yet. Adding it would require:

- Blinking the LED during the steering window (while `EZB_BDB_SIGNAL_STEERING` is pending)
- Solid ON once `EZB_BDB_SIGNAL_STEERING` succeeds
- Fast blink on steering failure / retry

This is a planned improvement. For now, monitor the serial console for commissioning state.

---

## Partition table

```
# Name,     Type, SubType,  Offset,    Size
nvs,        data, nvs,      0x9000,    0x6000   (24 KB  — system NVS)
phy_init,   data, phy,      0xf000,    0x1000   (4 KB   — RF calibration)
factory,    app,  factory,  0x10000,   1M       (app binary)
zb_storage, data, nvs,      auto,      0x4000   (16 KB  — Zigbee network state)
zb_fct,     data, nvs,      auto,      0x1000   (4 KB   — Zigbee factory data, readonly)
```

`zb_storage` holds the network key, short address, extended PAN ID, and binding tables. It persists across reboots so the device rejoins silently without re-pairing.

---

## Build and flash

**Requirements:** ESP-IDF v5.2+, `esp-zigbee-lib >= 2.0.0`

```bash
# First time — set target and build
idf.py set-target esp32c6
idf.py build

# Flash (erase first on new board or when changing partition table)
idf.py -p PORT erase-flash flash monitor

# Subsequent flashes (credentials preserved)
idf.py -p PORT flash monitor
```

The component manager resolves `esp-zigbee-lib` automatically on first build into `managed_components/`.

---

## Project structure

```
Energy_Meter_Zigbee/
├── CMakeLists.txt
├── partitions.csv
├── sdkconfig.defaults          ESP32-C6, ZED role, custom partitions
├── components/
│   └── bl0939/
│       ├── bl0939.h            UART driver public API + calibration constants
│       └── bl0939.c            UART init, packet read, checksum, decode
└── main/
    ├── metering.h / .c         BL0939 polling task + thread-safe snapshot
    ├── zb_meter.h              Device config, endpoint IDs, scaling constants
    ├── zb_meter.c              Zigbee ED: commissioning, endpoints, attr updates
    └── idf_component.yml       Dependency: esp-zigbee-lib >= 2.0.0
```

---

## Calibration procedure

1. Power the board from AC mains with no load on either CT clamp.
2. Confirm `V=` in the serial log reads close to your mains voltage (~220–230 V for EU/MA). If it's off by a fixed ratio, adjust `BL0939_UREF` in `bl0939.h`.
3. Clamp a known resistive load (e.g. a 100 W incandescent bulb, verified with a reference meter) onto CT Channel 1.
4. Compare `P1=` in the log against the reference. Adjust `BL0939_PREF` proportionally.
5. `BL0939_IREF` follows from `I = P / V`; adjust if current is off after power is correct.
6. Energy accuracy improves automatically once voltage and current constants are right.

---

## Known limitations / planned improvements

- **No join button:** EN resets the chip. Future: detect long-press on D0/GPIO0.
- **No LED status:** LED only mirrors the On/Off ZCL attribute. Future: blink during steering, solid on join.
- **Energy counter resets on power cycle:** The BL0939 has no non-volatile memory whatsoever. All registers — including the energy accumulators CFA_CNT and CFB_CNT — are RAM-based and reset to zero on any power loss or chip reset. Within a continuous powered session this is not an issue: the counters accumulate correctly in hardware and can be read at any cadence (polling every 4 hours gives you the exact energy consumed over those 4 hours, no snapshot summing needed). Across sessions however all history is lost and the meter starts from zero. The fix is NVS persistence: write the latest counts to NVS every 60 seconds, restore them as an offset on boot. Not yet implemented.
- **Power factor / frequency not available:** the BL0939 does not expose these registers.
- **Gateway polling only:** the gateway reads attributes on a timer; the device does not push reports. Future: configure attribute reporting for lower latency.



# Zigbee Interface — 2-Channel Energy Meter

## Device Identity

| Parameter | Value |
|---|---|
| Manufacturer | `XIAO` |
| Model CH1 | `2CH-METER-CH1` |
| Model CH2 | `2CH-METER-CH2` |
| Network role | End Device (ZED), non-sleepy |
| HA Device ID | `0x0501` (Metering Device) |
| Profile | Home Automation (`0x0104`) |

---

## Endpoint Structure

Two independent endpoints, one per CT channel. Each endpoint is a fully
self-contained metering device — same cluster set, different model identifier.

| Endpoint | CT Channel | Model Identifier |
|---|---|---|
| **EP1** | Channel 1 (IA / CFA) | `2CH-METER-CH1` |
| **EP2** | Channel 2 (IB / CFB) | `2CH-METER-CH2` |

---

## Clusters per Endpoint

### Basic (0x0000) — Server

| Attribute | ID | Value |
|---|---|---|
| ZCL Version | 0x0000 | SDK default |
| Power Source | 0x0007 | Mains (0x01) |
| ManufacturerName | 0x0004 | `XIAO` |
| ModelIdentifier | 0x0005 | `2CH-METER-CH1` / `2CH-METER-CH2` |

---

### Electrical Measurement (0x0B04) — Server

| Attribute | ID | Type | Source | Scale | Update cadence |
|---|---|---|---|---|---|
| MeasurementType | 0x0000 | u32 | Static | — | Boot only |
| **RMSVoltage** | 0x0505 | u16 | BL0939 `V_RMS` | ÷10 → V | 10 s |
| **RMSCurrent** | 0x0508 | u16 | BL0939 `IA_RMS` / `IB_RMS` | ÷1000 → A | 10 s |
| **ActivePower** | 0x050B | s16 | BL0939 `A_WATT` / `B_WATT` | ÷10 → W | 10 s |
| **ApparentPower** | 0x050F | u16 | Derived: V × I | ÷10 → VA | 10 s |
| **PowerFactor** | 0x0510 | s8 | BL0939 `A_CORNER`/`B_CORNER` (hw) or P/S (fallback) | ÷100 | 60 s (hw) / 10 s (fallback) |
| ACVoltageMultiplier | 0x0600 | u16 | Static = 1 | — | Boot only |
| ACVoltageDivisor | 0x0601 | u16 | Static = 10 | — | Boot only |
| ACCurrentMultiplier | 0x0602 | u16 | Static = 1 | — | Boot only |
| ACCurrentDivisor | 0x0603 | u16 | Static = 1000 | — | Boot only |
| ACPowerMultiplier | 0x0604 | u16 | Static = 1 | — | Boot only |
| ACPowerDivisor | 0x0605 | u16 | Static = 10 | — | Boot only |

> **ActivePower** is signed — negative values indicate reverse power flow (export).
>
> **PowerFactor** uses hardware measurement (BL0939 phase-angle registers A_CORNER / B_CORNER)
> when available (`phase_valid = true`, updated every 60 s). Falls back to the derived
> ratio P/S during the first 60 s after boot or if the phase read fails.
>
> **ApparentPower** is always derived (S = V × I). The BL0939 does not measure it directly.

---

### Simple Metering (0x0702) — Server

| Attribute | ID | Type | Source | Scale | Update cadence |
|---|---|---|---|---|---|
| **CurrentSummationDelivered** | 0x0000 | u48 LE | BL0939 `CFA_CNT`/`CFB_CNT` (positive accumulation) | ÷100 → kWh | 60 s |
| **CurrentSummationReceived** | 0x0001 | u48 LE | BL0939 `CFA_CNT`/`CFB_CNT` (negative accumulation) | ÷100 → kWh | 60 s |
| Status | 0x0200 | u8 | Static = 0x00 | — | Boot only |
| UnitOfMeasure | 0x0300 | u8 | Static = 0x00 (kWh) | — | Boot only |
| Multiplier | 0x0301 | u24 | Static = 1 | — | Boot only |
| Divisor | 0x0302 | u24 | Static = 100 | — | Boot only |
| SummationFormatting | 0x0303 | u8 | Static = 0xE2 | — | Boot only |
| MeteringDeviceType | 0x0306 | u8 | Static = 0x00 (Electric) | — | Boot only |

> **Bidirectional energy:** The BL0939's `CFA_CNT`/`CFB_CNT` registers are signed algebraic
> counters — positive power increments the count, negative power (export/reverse flow)
> decrements it. The firmware splits this into two monotonic u48 buckets:
> `CurrentSummationDelivered` accumulates import pulses only, `CurrentSummationReceived`
> accumulates export pulses only. This matches the ZCL Metering spec's intent and mirrors
> how commercial bidirectional meters (e.g. BITUO SPM01) report on zigbee2mqtt.
>
> **Energy counter note:** The BL0939 has no non-volatile memory. `CFA_CNT`/`CFB_CNT`
> reset to zero on any power loss. Energy accumulation is therefore valid only within a
> continuous powered session. NVS persistence is planned but not yet implemented.
>
> **Divisor convention:** Raw value = round(kWh × 100). This matches the gateway's
> existing `/100.0f` handler. The Multiplier/Divisor attributes are set correctly per
> spec so any standard ZCL client can also decode the value without hardcoding.

---

### Temperature Measurement (0x0402) — Server

| Attribute | ID | Type | Source | Scale | Update cadence |
|---|---|---|---|---|---|
| **MeasuredValue** | 0x0000 | s16 | BL0939 `TPS1` (on-chip die) | ÷100 → °C | 10 s |
| MinMeasuredValue | 0x0001 | s16 | Static = −4000 (−40.00 °C) | — | Boot only |
| MaxMeasuredValue | 0x0002 | s16 | Static = 10500 (105.00 °C) | — | Boot only |

> **Same physical sensor on both endpoints.** The BL0939 has one internal temperature
> sensor (TPS1 register, bytes 28–29 of the 35-byte UART packet). Both EP1 and EP2
> report the same value. Each endpoint is self-contained by design, so both carry it.
>
> **Conversion formula** (BL0939 datasheet section 2.11):
> `T(°C) = (170/448) × (TPS1_raw/2 − 32) − 45`
>
> **Operating range:** −40 °C to +105 °C (datasheet section 1.7.2 limit range).
> A value of `0x8000` means "not yet available" (initial value at boot before first read).

---

## Attribute Summary — Live Values per Endpoint

| # | Cluster | Attribute | Updated every |
|---|---|---|---|
| 1 | 0x0B04 | RMSVoltage | 10 s |
| 2 | 0x0B04 | RMSCurrent | 10 s |
| 3 | 0x0B04 | ActivePower | 10 s |
| 4 | 0x0B04 | ApparentPower | 10 s |
| 5 | 0x0B04 | PowerFactor | 60 s (hw) / 10 s (fallback) |
| 6 | 0x0702 | CurrentSummationDelivered | 60 s |
| 7 | 0x0702 | CurrentSummationReceived | 60 s |
| 8 | 0x0402 | MeasuredValue (temperature) | 10 s |

8 live attributes × 2 endpoints = **16 live attributes** total on the device.
Static/scaling attributes (multipliers, divisors, device type, etc.) are set at
boot and never change.

---

## Gateway Detection Fingerprint

The gateway's `detect_device_type()` function should identify this device by the
presence of clusters **0x0B04 + 0x0702** (without 0x0006 On/Off) on each endpoint,
which is the standard fingerprint for a measurement-only energy meter — the same
combination the BITUO SPM01 presents on zigbee2mqtt.

```
EP1  server clusters: 0x0000 (Basic)
                      0x0B04 (Electrical Measurement)   ← key
                      0x0702 (Simple Metering)          ← key
                      0x0402 (Temperature Measurement)
     client clusters: none

EP2  (identical structure, different ModelIdentifier)
```

This cluster fingerprint distinguishes the meter from a smart plug
(`0x0B04 + 0x0006`) and from a pure temperature sensor (`0x0402` only).
