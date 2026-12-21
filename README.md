# FireRainGauge (ESP32-C6 Zigbee 3.0 Rain Gauge)

Ultra-low-power tipping-bucket rain gauge firmware for the **DFRobot FireBeetle 2 ESP32-C6 (DFR1075)**, reporting cumulative rainfall (`mm`) and LiPo battery telemetry over **Zigbee 3.0 (Sleepy End Device)** to **Home Assistant (ZHA)**.

## Hardware Pinout

| Pin | Function | Notes |
| --- | --- | --- |
| `GPIO4` | Tipping-bucket reed switch | Uses internal pull-up (`REED_WIRED_TO_GND = true`). Adaptive opposite-level `EXT1` wakeup supports both NO and NC switches without boot loops. |
| `GPIO0` | Battery voltage ADC | Connected to FireBeetle 2 ESP32-C6 onboard 2:1 voltage divider (`1 MΩ / 1 MΩ`). 16-sample averaged with a 1S LiPo discharge curve. |
| `GPIO9` | Onboard `BOOT` button | Hold `>= 3 s` while awake to factory reset Zigbee pairing credentials (`totalTips` is preserved in NVS). |

### NO vs. NC Reed Switch Power Note
- **Normally Open (NO) to GND:** `~0 µA` pull-up current in deep sleep (`~16 µA` total board sleep).
- **Normally Closed (NC) to GND:** `~73 µA` continuous current through the internal `~45 kΩ` pull-up (`~1.75 mAh/day`). Adding an external `1 MΩ` pull-up resistor drops this to `~3.3 µA`.
- Check the Serial Monitor (`115200` baud) on a fresh boot to see the automatic wiring diagnostic for your switch.

## Arduino IDE 2.x Settings

Requires **esp32** board package **>= 3.1.0** by Espressif Systems.

| Menu Option | Value |
| --- | --- |
| **Board** | `ESP32C6 Dev Module` (or `DFRobot FireBeetle 2 ESP32-C6`) |
| **USB CDC On Boot** | `Enabled` |
| **Zigbee mode** | `Zigbee ED (End Device)` |
| **Partition Scheme** | `Zigbee 4MB with spiffs` |
| **Erase All Flash Before Sketch Upload** | `Enabled` *(first Zigbee flash only, then set back to `Disabled`)* |

## Home Assistant ZHA Setup

1. Create `/config/custom_zha_quirks/` on your Home Assistant instance and copy [zha_quirks/fireraingauge.py](zha_quirks/fireraingauge.py) into it.
2. Add the following to `configuration.yaml` and restart Home Assistant:
   ```yaml
   zha:
     custom_quirks_path: /config/custom_zha_quirks/
   ```
3. In Home Assistant, go to **Settings → Devices & Services → ZHA → Add Device**.
4. Power on or reset the FireBeetle 2 ESP32-C6 (or hold `BOOT` for `>= 3 s` while awake to clear old pairing).
5. The device joins as `FireRainGauge ESP32C6-RainGauge` with:
   - **Cumulative Rain** (`mm`, `precipitation`, `total_increasing`)
   - **Battery** (`%`)
   - **Battery Voltage** (`V`)

### Recommended Helpers
Because `Cumulative Rain` uses `state_class: total_increasing`, you can derive rainfall stats directly via **Settings → Devices & Services → Helpers**:
- **Utility Meter** (reset cycle: *Hourly*, *Daily*, *Monthly*) for period rainfall totals.
- **Derivative** (time unit: *hours*, time window: *15–60 min*) for live rain rate (`mm/h`).

## Tuning & Troubleshooting

- **Battery calibration:** Measure the LiPo voltage with a multimeter and compare against the reported value. Adjust `BATTERY_DIVIDER_RATIO` in [raingauge1/raingauge1.ino](raingauge1/raingauge1.ino) if off by more than `50 mV`.
- **Switch wired to 3.3V:** If the cold-boot Serial diagnostic reports `CLOSED to 3.3V`, change `REED_WIRED_TO_GND` to `false` and re-flash.
- **Reporting cadence:** Wakes immediately on tip, reports every `15 s` during active rain (only if new tips arrived), sleeps `45 s` after the last tip, and sends a `4 h` dry-weather heartbeat to stay *Available* in ZHA (default unavailable timeout is `6 h`).
- **Reset cumulative rain:** Open Serial Monitor (`115200`), wake/reset the board, and send `reset` to zero `totalTips` in NVS and push `0.0 mm` to ZHA while keeping Zigbee pairing intact.
- **Low-battery cutoff:** If battery reads between `0.5 V` and `3.20 V`, the firmware skips the radio and sleeps `24 h` to protect the LiPo cell.
