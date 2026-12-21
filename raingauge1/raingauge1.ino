/*
 * FireRainGauge — ESP32-C6 Zigbee 3.0 Rain Gauge (Sleepy End Device)
 * Hardware: DFRobot FireBeetle 2 ESP32-C6 (DFR1075)
 * Integration: Home Assistant ZHA (with zha_quirks/fireraingauge.py)
 *
 * Pinout:
 *   GPIO4  - Tipping bucket reed switch (no external pull resistor required)
 *   GPIO0  - Onboard 2:1 LiPo battery voltage divider ADC
 *   GPIO9  - Onboard BOOT button (hold >= 3s while awake to factory reset Zigbee)
 *
 * Required Arduino IDE 2.x Settings (esp32 board package >= 3.1.0):
 *   Board:            ESP32C6 Dev Module (or DFRobot FireBeetle 2 ESP32-C6)
 *   USB CDC On Boot:  Enabled
 *   Zigbee mode:      Zigbee ED (End Device)
 *   Partition Scheme: Zigbee 4MB with spiffs
 *   Erase All Flash:  Enabled (on first Zigbee flash only, then Disabled)
 */

#ifndef ZIGBEE_MODE_ED
#error "Zigbee end device mode is not selected in Tools->Zigbee mode (select 'Zigbee ED (End Device)')"
#endif

#include <Arduino.h>
#include "Zigbee.h"
#include <Preferences.h>
#include <esp_sleep.h>
#include <esp_task_wdt.h>
#include "driver/rtc_io.h"
#include <math.h>

// ============================================================================
// Configuration
// ============================================================================

// Hardware pins
#define REED_PIN 4
#define BATTERY_PIN 0
#ifndef BOOT_PIN
#define BOOT_PIN 9
#endif
#define RESET_BUTTON_PIN BOOT_PIN

// Set true if reed switch connects GPIO4 to GND (default).
// Set false only if the boot diagnostic reports the switch connects GPIO4 to 3.3V.
#define REED_WIRED_TO_GND true

// Rain gauge calibration & debounce
#define MM_PER_TIP 1.0f
#define DEBOUNCE_TIME_MS 200UL

// Timing (milliseconds / microseconds)
#define RAIN_REPORT_INTERVAL_MS      15000UL                          // Report every 15s during rain (if new tips)
#define RAIN_IDLE_TIMEOUT_MS         45000UL                          // Sleep 45s after last tip
#define FRESH_BOOT_STAY_AWAKE_MS     15000UL                          // Brief cold-boot window for bench tests / reset
#define HEARTBEAT_SLEEP_US           (4ULL * 3600ULL * 1000000ULL)    // 4h dry heartbeat (< ZHA 6h timeout)
#define LOW_BATTERY_SLEEP_US         (24ULL * 3600ULL * 1000000ULL)   // 24h sleep on low battery
#define ZIGBEE_JOIN_TIMEOUT_PAIRED_MS 15000UL                         // Max wait to rejoin saved network
#define ZIGBEE_JOIN_TIMEOUT_FRESH_MS  60000UL                         // Max wait to pair on cold boot
#define ZIGBEE_TX_FLUSH_DELAY_MS     500UL                            // Wait for 802.15.4 TX/ACK before sleep
#define FACTORY_RESET_HOLD_MS        3000UL                           // Hold BOOT >= 3s to reset Zigbee credentials
#define WDT_TIMEOUT_MS               45000U                           // Hardware task watchdog timeout

// Battery monitoring (FireBeetle 2 ESP32-C6 has onboard 1M/1M 2:1 divider on GPIO0)
#define BATTERY_DIVIDER_RATIO 2.0f
#define BATTERY_ADC_SAMPLES   16
#define LOW_BATTERY_CUTOFF_MV 3200U

// Persistence
#define NVS_NAMESPACE         "raingauge"
#define NVS_KEY_TIPS          "tips"
#define NVS_SAVE_TIP_INTERVAL 10U
#define RTC_MAGIC             0x5241494EUL  // "RAIN"

// Zigbee identity (must match zha_quirks/fireraingauge.py)
#define ZIGBEE_ENDPOINT_ID   1
#define ZB_MANUFACTURER_NAME "FireRainGauge"
#define ZB_MODEL_NAME        "ESP32C6-RainGauge"

// ============================================================================
// Persistent State (RTC RAM + NVS)
// ============================================================================

struct RTCData {
  uint32_t magic;
  uint32_t totalTips;
  uint32_t lastSavedTips;
  uint8_t normalRestLevel;
  uint8_t sleepPinLevel;
  bool stuckBeforeSleep;
};

RTC_DATA_ATTR RTCData rtcData;
Preferences prefs;

// ============================================================================
// Globals
// ============================================================================

ZigbeeAnalog zbRainGauge = ZigbeeAnalog(ZIGBEE_ENDPOINT_ID);

volatile uint32_t pendingTips = 0;
volatile uint32_t lastTipIsrMs = 0;

bool rainActive = false;
bool isFreshBoot = false;
uint32_t lastReportedTips = 0;
uint32_t lastReportMs = 0;
uint32_t lastRainActivityMs = 0;

// ============================================================================
// Interrupt Service Routine
// ============================================================================

void IRAM_ATTR handleRainTip() {
  uint32_t now = millis();
  if ((uint32_t)(now - lastTipIsrMs) >= DEBOUNCE_TIME_MS) {
    lastTipIsrMs = now;
    pendingTips++;
  }
}

uint32_t drainPendingTips() {
  noInterrupts();
  uint32_t count = pendingTips;
  pendingTips = 0;
  interrupts();
  return count;
}

// ============================================================================
// Watchdog
// ============================================================================

void initWatchdog() {
  esp_task_wdt_config_t twdt_config = {
    .timeout_ms = WDT_TIMEOUT_MS,
    .idle_core_mask = 0,
    .trigger_panic = true,
  };
  if (esp_task_wdt_reconfigure(&twdt_config) != ESP_OK) {
    esp_task_wdt_init(&twdt_config);
  }
  esp_task_wdt_add(NULL);
}

// ============================================================================
// NVS Persistence
// ============================================================================

void loadTipsFromNVS() {
  if (prefs.begin(NVS_NAMESPACE, true)) {
    rtcData.totalTips = prefs.getUInt(NVS_KEY_TIPS, 0);
    prefs.end();
  } else {
    rtcData.totalTips = 0;
  }
  rtcData.lastSavedTips = rtcData.totalTips;
  Serial.printf("NVS loaded totalTips = %lu (%.1f mm)\n",
                (unsigned long)rtcData.totalTips,
                rtcData.totalTips * MM_PER_TIP);
}

void saveTipsToNVS(bool force = false) {
  uint32_t delta = rtcData.totalTips - rtcData.lastSavedTips;
  if (delta == 0) {
    return;
  }
  if (!force && delta < NVS_SAVE_TIP_INTERVAL) {
    return;
  }
  if (prefs.begin(NVS_NAMESPACE, false)) {
    prefs.putUInt(NVS_KEY_TIPS, rtcData.totalTips);
    prefs.end();
    rtcData.lastSavedTips = rtcData.totalTips;
    Serial.printf("NVS saved totalTips = %lu\n", (unsigned long)rtcData.totalTips);
  } else {
    Serial.println("WARN: Failed to open NVS for writing.");
  }
}

// ============================================================================
// Battery Monitoring (1S LiPo curve on GPIO0)
// ============================================================================

uint8_t lipoVoltageToPercent(uint16_t voltageMv) {
  struct Point {
    uint16_t mv;
    uint8_t pct;
  };
  static const Point curve[] = {
    {4200, 100},
    {4060, 90},
    {3980, 80},
    {3920, 70},
    {3870, 60},
    {3820, 50},
    {3790, 40},
    {3770, 30},
    {3700, 20},
    {3600, 10},
    {3550, 5},
    {3300, 0},
  };
  const size_t n = sizeof(curve) / sizeof(curve[0]);

  if (voltageMv >= curve[0].mv) return 100;
  if (voltageMv <= curve[n - 1].mv) return 0;

  for (size_t i = 0; i < n - 1; i++) {
    if (voltageMv <= curve[i].mv && voltageMv >= curve[i + 1].mv) {
      float t = (float)(voltageMv - curve[i + 1].mv) /
                (float)(curve[i].mv - curve[i + 1].mv);
      return (uint8_t)lroundf(curve[i + 1].pct + t * (curve[i].pct - curve[i + 1].pct));
    }
  }
  return 0;
}

void readBattery(uint16_t &voltageMv, uint8_t &percent, uint8_t &deciVolts) {
  analogReadResolution(12);
  analogSetPinAttenuation(BATTERY_PIN, ADC_11db);

  uint32_t sumMv = 0;
  for (int i = 0; i < BATTERY_ADC_SAMPLES; i++) {
    sumMv += analogReadMilliVolts(BATTERY_PIN);
    delay(2);
  }
  float avgPinMv = (float)sumMv / (float)BATTERY_ADC_SAMPLES;
  voltageMv = (uint16_t)lroundf(avgPinMv * BATTERY_DIVIDER_RATIO);
  percent = lipoVoltageToPercent(voltageMv);
  deciVolts = (uint8_t)constrain((int)lroundf(voltageMv / 100.0f), 0, 255);
}

// ============================================================================
// Reed Switch Diagnostic & Deep Sleep
// ============================================================================

void diagnoseReedSwitch() {
  pinMode(REED_PIN, INPUT_PULLUP);
  delay(5);
  int levelPullUp = digitalRead(REED_PIN);

  pinMode(REED_PIN, INPUT_PULLDOWN);
  delay(5);
  int levelPullDown = digitalRead(REED_PIN);

  // Restore configured pull mode
  pinMode(REED_PIN, REED_WIRED_TO_GND ? INPUT_PULLUP : INPUT_PULLDOWN);
  delay(5);
  int restLevel = digitalRead(REED_PIN);

  Serial.println("--- Reed Switch Wiring Diagnostic (GPIO4) ---");
  Serial.printf("  With INPUT_PULLUP:   %s\n", levelPullUp ? "HIGH" : "LOW");
  Serial.printf("  With INPUT_PULLDOWN: %s\n", levelPullDown ? "HIGH" : "LOW");
  if (levelPullUp == HIGH && levelPullDown == LOW) {
    Serial.println("  Diagnosis: Switch is OPEN at rest (likely Normally Open — ideal ~0 uA sleep).");
  } else if (levelPullUp == LOW && levelPullDown == LOW) {
    Serial.println("  Diagnosis: Switch is CLOSED to GND (likely Normally Closed to GND, or bucket at magnet).");
    Serial.println("             Note: NC to GND draws ~73 uA via internal pull-up; a 1M external pull-up cuts this to ~3 uA.");
  } else if (levelPullUp == HIGH && levelPullDown == HIGH) {
    Serial.println("  Diagnosis: Switch is CLOSED to 3.3V! Set REED_WIRED_TO_GND to false and re-flash.");
  } else {
    Serial.println("  Diagnosis: Unexpected floating/noisy reading — check wiring.");
  }
  Serial.printf("  Recorded normalRestLevel = %s\n", restLevel ? "HIGH" : "LOW");
  Serial.println("---------------------------------------------");

  rtcData.normalRestLevel = (uint8_t)restLevel;
}

uint8_t readSettledPinLevel(uint8_t pin) {
  int highCount = 0;
  for (int i = 0; i < 5; i++) {
    if (digitalRead(pin) == HIGH) {
      highCount++;
    }
    delay(5);
  }
  return (highCount >= 3) ? HIGH : LOW;
}

void enterDeepSleep(uint64_t sleepDurationUs) {
  saveTipsToNVS(true);

  detachInterrupt(digitalPinToInterrupt(REED_PIN));

  uint8_t settledLevel = readSettledPinLevel(REED_PIN);
  rtcData.sleepPinLevel = settledLevel;
  rtcData.stuckBeforeSleep = (settledLevel != rtcData.normalRestLevel);

  rtc_gpio_init((gpio_num_t)REED_PIN);
  rtc_gpio_set_direction((gpio_num_t)REED_PIN, RTC_GPIO_MODE_INPUT_ONLY);
  if (REED_WIRED_TO_GND) {
    rtc_gpio_pullup_en((gpio_num_t)REED_PIN);
    rtc_gpio_pulldown_dis((gpio_num_t)REED_PIN);
  } else {
    rtc_gpio_pulldown_en((gpio_num_t)REED_PIN);
    rtc_gpio_pullup_dis((gpio_num_t)REED_PIN);
  }
  rtc_gpio_hold_en((gpio_num_t)REED_PIN);

  esp_sleep_ext1_wakeup_mode_t wakeMode =
      (settledLevel == HIGH) ? ESP_EXT1_WAKEUP_ANY_LOW : ESP_EXT1_WAKEUP_ANY_HIGH;
  esp_sleep_enable_ext1_wakeup_io((1ULL << REED_PIN), wakeMode);
  esp_sleep_enable_timer_wakeup(sleepDurationUs);

  Serial.printf("Entering deep sleep for %llu s | pin=%s | wake=%s | stuck=%s\n",
                (unsigned long long)(sleepDurationUs / 1000000ULL),
                settledLevel ? "HIGH" : "LOW",
                (wakeMode == ESP_EXT1_WAKEUP_ANY_LOW) ? "ANY_LOW" : "ANY_HIGH",
                rtcData.stuckBeforeSleep ? "YES" : "NO");
  Serial.flush();
  esp_deep_sleep_start();
}

// ============================================================================
// Factory Reset Button (BOOT / GPIO9 >= 3s)
// ============================================================================

void checkFactoryResetButton() {
  static uint32_t pressStartMs = 0;

  if (digitalRead(RESET_BUTTON_PIN) == LOW) {
    if (pressStartMs == 0) {
      pressStartMs = millis();
    } else if ((uint32_t)(millis() - pressStartMs) >= FACTORY_RESET_HOLD_MS) {
      Serial.println("BOOT held >= 3s: factory resetting Zigbee network credentials...");
      saveTipsToNVS(true);
      Serial.flush();
      Zigbee.factoryReset();
      delay(500);
      ESP.restart();
    }
  } else {
    pressStartMs = 0;
  }
}

// ============================================================================
// Zigbee Reporting
// ============================================================================

void sendZigbeeReport() {
  uint16_t batMv = 0;
  uint8_t batPct = 0;
  uint8_t batDeciV = 0;
  readBattery(batMv, batPct, batDeciV);

  float totalRainMM = rtcData.totalTips * MM_PER_TIP;

  zbRainGauge.setAnalogInput(totalRainMM);
  zbRainGauge.reportAnalogInput();

  zbRainGauge.setBatteryVoltage(batDeciV);
  zbRainGauge.setBatteryPercentage(batPct);
  zbRainGauge.reportBatteryPercentage();

  lastReportedTips = rtcData.totalTips;
  lastReportMs = millis();

  Serial.printf("Zigbee report sent -> rain=%.1f mm (%lu tips) | battery=%u mV (%u%%, %u dV)\n",
                totalRainMM,
                (unsigned long)rtcData.totalTips,
                batMv,
                batPct,
                batDeciV);
}

void resetRainCounter() {
  drainPendingTips();
  rtcData.totalTips = 0;
  if (prefs.begin(NVS_NAMESPACE, false)) {
    prefs.putUInt(NVS_KEY_TIPS, 0);
    prefs.end();
  }
  rtcData.lastSavedTips = 0;
  lastRainActivityMs = millis();
  Serial.println("Rain counter reset to 0 (NVS updated, Zigbee pairing kept).");
  if (Zigbee.connected()) {
    sendZigbeeReport();
  }
}

void checkSerialCommands() {
  static char cmdBuf[24];
  static size_t cmdLen = 0;

  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (cmdLen > 0) {
        cmdBuf[cmdLen] = '\0';
        if (strcasecmp(cmdBuf, "reset") == 0) {
          resetRainCounter();
        } else {
          Serial.printf("Unknown command '%s'. Type 'reset' to zero cumulative rain.\n", cmdBuf);
        }
        cmdLen = 0;
      }
    } else if (c != ' ' && c != '\t' && cmdLen < sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    }
  }
}

// ============================================================================
// Setup & Main Loop
// ============================================================================

void setup() {
  Serial.begin(115200);

  // Release any pad hold latched before deep sleep before reconfiguring GPIO4
  rtc_gpio_hold_dis((gpio_num_t)REED_PIN);
  rtc_gpio_deinit((gpio_num_t)REED_PIN);
  pinMode(REED_PIN, REED_WIRED_TO_GND ? INPUT_PULLUP : INPUT_PULLDOWN);
  pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);

  initWatchdog();

  esp_sleep_wakeup_cause_t wakeupReason = esp_sleep_get_wakeup_cause();
  if (wakeupReason != ESP_SLEEP_WAKEUP_EXT1 && wakeupReason != ESP_SLEEP_WAKEUP_TIMER) {
    isFreshBoot = true;
    delay(1000);  // Allow USB CDC Serial Monitor to attach on cold boot
  }

  Serial.println("\n=== FireRainGauge Wake ===");

  if (wakeupReason == ESP_SLEEP_WAKEUP_EXT1) {
    if (rtcData.magic != RTC_MAGIC) {
      loadTipsFromNVS();
      rtcData.magic = RTC_MAGIC;
      rtcData.normalRestLevel = REED_WIRED_TO_GND ? HIGH : LOW;
      rtcData.stuckBeforeSleep = false;
    }
    if (rtcData.stuckBeforeSleep) {
      rtcData.stuckBeforeSleep = false;
      rainActive = false;
      Serial.println("Wake: EXT1 (switch unstuck — no phantom tip counted).");
    } else {
      rtcData.totalTips++;
      rainActive = true;
      lastRainActivityMs = millis();
      Serial.printf("Wake: EXT1 (Tip! totalTips=%lu, %.1f mm)\n",
                    (unsigned long)rtcData.totalTips,
                    rtcData.totalTips * MM_PER_TIP);
    }
    lastTipIsrMs = millis();  // Ignore immediate wake bounce
  } else if (wakeupReason == ESP_SLEEP_WAKEUP_TIMER) {
    if (rtcData.magic != RTC_MAGIC) {
      loadTipsFromNVS();
      rtcData.magic = RTC_MAGIC;
      rtcData.normalRestLevel = REED_WIRED_TO_GND ? HIGH : LOW;
      rtcData.stuckBeforeSleep = false;
    }
    rainActive = false;
    Serial.println("Wake: TIMER (periodic heartbeat).");
  } else {
    loadTipsFromNVS();
    rtcData.magic = RTC_MAGIC;
    rtcData.stuckBeforeSleep = false;
    diagnoseReedSwitch();
    rtcData.sleepPinLevel = rtcData.normalRestLevel;
    rainActive = false;
    lastRainActivityMs = millis();
    Serial.println("Wake: Fresh boot / reset. Type 'reset' in Serial Monitor to zero cumulative rain.");
  }

  // Attach tip ISR BEFORE starting Zigbee so tips during rejoin are never missed
  int irqMode = (rtcData.normalRestLevel == HIGH) ? FALLING : RISING;
  attachInterrupt(digitalPinToInterrupt(REED_PIN), handleRainTip, irqMode);

  // Sample battery before bringing up the radio
  uint16_t batMv = 0;
  uint8_t batPct = 0;
  uint8_t batDeciV = 0;
  readBattery(batMv, batPct, batDeciV);
  Serial.printf("Battery: %u mV (%u%%)\n", batMv, batPct);

  // Guard against deep-discharging a low LiPo, without blocking USB-only bench testing (~0V)
  if (batMv > 500 && batMv < LOW_BATTERY_CUTOFF_MV) {
    Serial.printf("WARN: Low battery (%u mV < %u mV). Skipping radio and sleeping 24h.\n",
                  batMv, LOW_BATTERY_CUTOFF_MV);
    enterDeepSleep(LOW_BATTERY_SLEEP_US);
  }

  // Configure Zigbee endpoint (Analog Input + Power Configuration)
  zbRainGauge.setManufacturerAndModel(ZB_MANUFACTURER_NAME, ZB_MODEL_NAME);
  zbRainGauge.addAnalogInput();
  zbRainGauge.setAnalogInputDescription("Cumulative Rain (mm)");
  zbRainGauge.setAnalogInputResolution(MM_PER_TIP);
  zbRainGauge.setPowerSource(ZB_POWER_SOURCE_BATTERY, batPct, batDeciV);
  Zigbee.addEndpoint(&zbRainGauge);

  // Start Zigbee End Device stack
  esp_zb_cfg_t zigbeeConfig = ZIGBEE_DEFAULT_ED_CONFIG();
  zigbeeConfig.nwk_cfg.zed_cfg.keep_alive = 10000;
  if (!Zigbee.begin(&zigbeeConfig, false)) {
    Serial.println("ERROR: Zigbee failed to start; sleeping until next wake.");
    enterDeepSleep(HEARTBEAT_SLEEP_US);
  }

  // Wait for coordinator connection with strict timeout
  uint32_t joinTimeoutMs = isFreshBoot ? ZIGBEE_JOIN_TIMEOUT_FRESH_MS : ZIGBEE_JOIN_TIMEOUT_PAIRED_MS;
  uint32_t joinStartMs = millis();
  Serial.print("Connecting to Zigbee network");
  while (!Zigbee.connected()) {
    esp_task_wdt_reset();
    checkFactoryResetButton();
    checkSerialCommands();
    if ((uint32_t)(millis() - joinStartMs) >= joinTimeoutMs) {
      Serial.println("\nWARN: Zigbee connect timeout; sleeping until next wake.");
      enterDeepSleep(HEARTBEAT_SLEEP_US);
    }
    Serial.print(".");
    delay(100);
  }
  Serial.printf("\nConnected in %lu ms!\n", (unsigned long)(millis() - joinStartMs));

  // Allow stack to settle, capture any tips queued during rejoin, and send initial report
  delay(300);
  uint32_t earlyTips = drainPendingTips();
  if (earlyTips > 0) {
    rtcData.totalTips += earlyTips;
    rainActive = true;
    lastRainActivityMs = millis();
    saveTipsToNVS(false);
    Serial.printf("Captured %lu tip(s) during rejoin (totalTips=%lu)\n",
                  (unsigned long)earlyTips, (unsigned long)rtcData.totalTips);
  }

  sendZigbeeReport();

  if (isFreshBoot) {
    lastRainActivityMs = millis();  // Full post-connect bench window for Serial commands
  }

  if (!rainActive && !isFreshBoot) {
    delay(ZIGBEE_TX_FLUSH_DELAY_MS);
    uint32_t lateTips = drainPendingTips();
    if (lateTips > 0) {
      rtcData.totalTips += lateTips;
      rainActive = true;
      lastRainActivityMs = millis();
      saveTipsToNVS(false);
      Serial.printf("Captured %lu tip(s) during TX flush — staying active.\n",
                    (unsigned long)lateTips);
    } else {
      enterDeepSleep(HEARTBEAT_SLEEP_US);
    }
  }
}

void loop() {
  esp_task_wdt_reset();
  checkFactoryResetButton();
  checkSerialCommands();

  uint32_t now = millis();
  uint32_t newTips = drainPendingTips();
  if (newTips > 0) {
    rtcData.totalTips += newTips;
    rainActive = true;
    lastRainActivityMs = now;
    saveTipsToNVS(false);
    Serial.printf("Tip! +%lu -> totalTips=%lu (%.1f mm)\n",
                  (unsigned long)newTips,
                  (unsigned long)rtcData.totalTips,
                  rtcData.totalTips * MM_PER_TIP);
  }

  if (rainActive &&
      (rtcData.totalTips != lastReportedTips) &&
      ((uint32_t)(now - lastReportMs) >= RAIN_REPORT_INTERVAL_MS)) {
    sendZigbeeReport();
  }

  uint32_t idleTimeoutMs = rainActive ? RAIN_IDLE_TIMEOUT_MS : FRESH_BOOT_STAY_AWAKE_MS;
  if ((uint32_t)(now - lastRainActivityMs) >= idleTimeoutMs) {
    if (rtcData.totalTips != lastReportedTips) {
      sendZigbeeReport();
    }
    delay(ZIGBEE_TX_FLUSH_DELAY_MS);
    enterDeepSleep(HEARTBEAT_SLEEP_US);
  }

  delay(50);
}
