/*
 * Codex Mini V0.9.7 - Waveshare ESP32-S3-Touch-LCD-1.54
 * Arduino ESP32 core 3.2.0 | LVGL 8.3.11 | Arduino_GFX | SensorLib
 * Windows hotspot -> Windows device_api.py -> local Codex server
 *
 * Copy LocalConfig.example.h to LocalConfig.h and set your own network values.
 * LocalConfig.h is ignored by Git because it contains private credentials.
 */

#include <Arduino.h>
#include <Preferences.h>
#include <Wire.h>
#include <SPI.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>  // ArduinoJson 7.x
#include <time.h>
#include <math.h>
#include <atomic>
#include "driver/i2s_std.h"
#include <lvgl.h>
#include <Arduino_GFX_Library.h>
#include "TouchDrvCSTXXX.hpp"

// ===== User configuration =====
#include "LocalConfig.h"

static constexpr uint32_t POLL_INTERVAL_MS = 300000;  // 5 minutes; manual refresh unchanged
static constexpr uint32_t WIFI_RETRY_MS    = 10000;
static constexpr uint32_t REFRESH_CHECK_MS = 2500;
static constexpr uint32_t HTTP_TIMEOUT_MS  = 3000;

// ===== Official Waveshare wiring (do not change) =====
#define SENSOR_SDA 42
#define SENSOR_SCL 41
#define SENSOR_IRQ 48
#define SENSOR_RST 47
#define GFX_BL 46
// Battery power hold
#define BAT_EN 2
#define PWR_KEY 5
#define PLUS_KEY 4
#define BOOT_KEY 0  // GPIO0, BOOT/- button; do not hold during reset
#define AUDIO_PA_EN 7
#define AUDIO_I2S_MCLK 8
#define AUDIO_I2S_BCLK 9
#define AUDIO_I2S_WS 10
#define AUDIO_I2S_DOUT 12
#define BAT_ADC 1   // Battery ADC (3:1 resistor divider on Waveshare board)

// +/KEY 按键状态
bool plusKeyWasDown = false;
bool plusLastRaw = false;
unsigned long plusLastChangeAt = 0;
static uint8_t plusPressedPage = 0;

const unsigned long PLUS_DEBOUNCE_MS = 30;
// Power 键状态变量
static std::atomic<bool> screenOn{true};

// V0.9.8: 10 PWM brightness levels, cycling 10% -> ... -> 100% -> 10%.
static Preferences backlightPrefs;
static constexpr uint8_t BRIGHTNESS_PERCENT[10] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static constexpr uint8_t BRIGHTNESS_LEVEL_COUNT = sizeof(BRIGHTNESS_PERCENT) / sizeof(BRIGHTNESS_PERCENT[0]);
static constexpr uint8_t DEFAULT_BRIGHTNESS_INDEX = 0; // 10%
static constexpr uint8_t BRIGHTNESS_SETTINGS_VERSION = 2;
static uint8_t brightnessIndex = DEFAULT_BRIGHTNESS_INDEX;
static bool backlightPwmReady = false;

static void applyBacklight() {
  const uint8_t percent = screenOn ? BRIGHTNESS_PERCENT[brightnessIndex] : 0;
  const uint32_t duty = ((uint32_t)percent * 255u + 50u) / 100u;
  if (backlightPwmReady) ledcWrite(GFX_BL, duty);
  else digitalWrite(GFX_BL, percent ? HIGH : LOW);
}

static void initBacklight() {
  pinMode(GFX_BL, OUTPUT);
  if (backlightPrefs.begin("codex-bl", false)) {
    // Old firmware saved indices for 4 non-linear levels. Do not misread
    // them as 10-level settings: on the first boot after upgrade start at 10%.
    if (backlightPrefs.getUChar("scheme", 0) != BRIGHTNESS_SETTINGS_VERSION) {
      brightnessIndex = DEFAULT_BRIGHTNESS_INDEX;
      backlightPrefs.putUChar("level", brightnessIndex);
      backlightPrefs.putUChar("scheme", BRIGHTNESS_SETTINGS_VERSION);
    } else {
      brightnessIndex = backlightPrefs.getUChar("level", DEFAULT_BRIGHTNESS_INDEX);
      if (brightnessIndex >= BRIGHTNESS_LEVEL_COUNT) {
        brightnessIndex = DEFAULT_BRIGHTNESS_INDEX;
        backlightPrefs.putUChar("level", brightnessIndex);
      }
    }
  }
  backlightPwmReady = ledcAttach(GFX_BL, 5000, 8);
  if (!backlightPwmReady) Serial.println("[BL] PWM attach failed, on/off fallback");
  applyBacklight();
  Serial.printf("[BL] Startup brightness %u%%\n", (unsigned)BRIGHTNESS_PERCENT[brightnessIndex]);
}

static void cycleBrightness() {
  brightnessIndex = (brightnessIndex + 1) % BRIGHTNESS_LEVEL_COUNT;
  applyBacklight();
  backlightPrefs.putUChar("level", brightnessIndex);
  Serial.printf("[BL] Brightness %u%%\n", (unsigned)BRIGHTNESS_PERCENT[brightnessIndex]);
}


// Power 按键防抖
bool powerKeyWasDown = false;
bool lastRawPowerKey = false;
unsigned long lastPowerKeyChangeAt = 0;

// 长按判断
unsigned long powerKeyDownAt = 0;
bool longPressTriggered = false;

const unsigned long POWER_DEBOUNCE_MS = 30;
const unsigned long POWER_LONG_PRESS_MS = 2000;

// BOOT cycles registered screens: Quota -> Clock -> future pages -> Quota.
static constexpr uint8_t MAX_PAGES = 8;
static constexpr uint32_t BOOT_DEBOUNCE_MS = 30;
static bool bootKeyWasDown = false;
static bool bootLastRaw = false;
static uint32_t bootLastChangeAt = 0;
static lv_indev_t *touchIndev = nullptr;
static bool touchTracking = false;
static bool touchSwipeConsumed = false;
static int16_t touchStartX = 0, touchStartY = 0;
static int16_t touchLastX = 0, touchLastY = 0;
static uint32_t touchLastIrqMs = 0;
static int8_t pendingSwipe = 0;
static constexpr int TOUCH_SWIPE_THRESHOLD = 40;
static bool waterModalVisible = false;


TouchDrvCSTXXX touch;
volatile bool isPressed = false;
bool isTouch = false;

Arduino_DataBus *bus = new Arduino_ESP32SPI(
  45 /* DC */, 21 /* CS */, 38 /* SCK */, 39 /* MOSI */, -1 /* MISO */
);
Arduino_GFX *gfx = new Arduino_ST7789(
  bus, 40 /* RST */, 0 /* rotation */, true, 240, 240
);

// ===== LVGL display =====
uint32_t screenWidth = 0;
uint32_t screenHeight = 0;
uint32_t bufSize = 0;
lv_disp_draw_buf_t draw_buf;
lv_color_t *disp_draw_buf = nullptr;
lv_disp_drv_t disp_drv;

static lv_obj_t *statusLabel = nullptr;
static lv_obj_t *label5h = nullptr;
static lv_obj_t *labelWeek = nullptr;
static lv_obj_t *bar5h = nullptr;
static lv_obj_t *barWeek = nullptr;
static lv_obj_t *reset5hLabel = nullptr;
static lv_obj_t *resetWeekLabel = nullptr;

// Screen registry and clean black clock screen.
static lv_obj_t *pages[MAX_PAGES] = {nullptr};
static uint8_t pageCount = 0;
static uint8_t currentPage = 0;
static bool pageTransitionRunning = false;
static bool clockNtpStarted = false;
static bool clockSyncedLogged = false;

// Battery widget is on the LVGL TOP layer, so it is visible on every page.
static lv_obj_t *batteryOutline = nullptr;
static lv_obj_t *batteryTerminal = nullptr;
static lv_obj_t *batteryBars[5] = {nullptr};
static uint32_t lastBatterySampleMs = 0;
static constexpr uint32_t BATTERY_SAMPLE_INTERVAL_MS = 30000;


static bool uiReady = false;
static bool hasQuota = false;
static bool lastWifiConnected = false;
static bool refreshRequested = false;
static bool refreshingOnServer = false;
static uint32_t lastPollMs = 0;
static uint32_t lastWifiAttemptMs = 0;
static uint32_t nextRefreshPollMs = 0;

// ===== V0.9 Focus timer, third BOOT page =====
static lv_obj_t *focusPage = nullptr;
static lv_obj_t *focusChoose = nullptr;
static lv_obj_t *focusRunning = nullptr;
static lv_obj_t *focusDone = nullptr;
static lv_obj_t *focusConfirm = nullptr;
static lv_obj_t *focusProgress = nullptr;
static lv_obj_t *focusPauseButton = nullptr;
static lv_obj_t *focusPauseText = nullptr;
static uint32_t focusDurationMs = 0;
static uint32_t focusRemainMs = 0;
static uint32_t focusResumedAtMs = 0;
static uint32_t focusLastUiSecond = UINT32_MAX;
static bool focusActive = false;
static bool focusPaused = false;
static bool focusFinished = false;

static constexpr uint32_t FOCUS_COLOR_BG = 0x1B140C;
static constexpr uint32_t FOCUS_COLOR_PANEL = 0x392918;
static constexpr uint32_t FOCUS_COLOR_ACCENT = 0xFFB74D;

// ES8311 + NS4150B. Audio uses a dedicated task so GUI/network remain responsive.
static i2s_chan_handle_t alarmTx = nullptr;
static bool alarmAudioReady = false;
static volatile bool alarmPlaying = false;
static volatile bool alarmRequest = false;
static volatile uint8_t alarmBeepCountToPlay = 3;
// Focus mute is persisted independently; serial 'b' still honors global mute.
static bool focusSoundEnabled = true;
static uint8_t focusBeepCount = 1;
static lv_obj_t *focusSoundIcon = nullptr;
static lv_obj_t *focusBeepButtons[3] = {nullptr};

#include "AudioSettings.h"
#include "ClockTimerSlot.h"

#if LV_USE_LOG != 0
void my_print(const char *buf) {
  Serial.print(buf);  // Never use untrusted text as printf format
  Serial.flush();
}
#endif

void my_disp_flush(lv_disp_drv_t *driver, const lv_area_t *area, lv_color_t *color_p) {
  uint32_t w = area->x2 - area->x1 + 1;
  uint32_t h = area->y2 - area->y1 + 1;
#if (LV_COLOR_16_SWAP != 0)
  gfx->draw16bitBeRGBBitmap(area->x1, area->y1,
                            (uint16_t *)&color_p->full, w, h);
#else
  gfx->draw16bitRGBBitmap(area->x1, area->y1,
                          (uint16_t *)&color_p->full, w, h);
#endif
  lv_disp_flush_ready(driver);
}

void my_touchpad_read(lv_indev_drv_t *indev_drv, lv_indev_data_t *data) {
  int16_t x[5], y[5];
  if (isPressed) touchLastIrqMs = millis();
  if (isPressed || (touchTracking && (uint32_t)(millis() - touchLastIrqMs) < 80)) {
    isPressed = false;
    uint8_t touched = touch.getPoint(x, y, touch.getSupportTouchPoint());
    if (touched && x[0] >= 0 && y[0] >= 0 && x[0] <= int16_t(screenWidth) &&
        y[0] <= int16_t(screenHeight)) {
      x[0] = min(x[0], int16_t(screenWidth - 1));
      y[0] = min(y[0], int16_t(screenHeight - 1));
      if (!touchTracking) {
        touchTracking = true;
        touchSwipeConsumed = false;
        touchStartX = x[0];
        touchStartY = y[0];
      }
      touchLastX = x[0];
      touchLastY = y[0];
      const int dx = touchLastX - touchStartX;
      const int dy = touchLastY - touchStartY;
      if (!waterModalVisible && !touchSwipeConsumed && abs(dx) >= TOUCH_SWIPE_THRESHOLD && abs(dx) > abs(dy)) {
        touchSwipeConsumed = true;
        pendingSwipe = dx < 0 ? 1 : -1;
        // Cancel the pressed LVGL target so a swipe cannot also click it.
        if (touchIndev) lv_indev_wait_release(touchIndev);
      }
      if (touchSwipeConsumed) {
        data->state = LV_INDEV_STATE_REL;
        return;
      }
      data->state = LV_INDEV_STATE_PR;
      data->point.x = x[0];
      data->point.y = y[0];
      return;
    }
  }
  touchTracking = false;
  data->state = LV_INDEV_STATE_REL;
}

// V0.9.5: embedded Chinese label, independent of LVGL Chinese font settings.
static const uint8_t bitmap_quota_updated[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,88,187,73,0,0,0,0,0,
  0,17,127,39,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,11,255,255,255,255,255,255,255,255,255,255,255,255,255,255,11,0,0,0,119,255,99,0,0,28,32,65,
  152,241,255,225,27,0,28,227,227,227,227,227,227,227,227,227,227,227,227,24,0,0,0,0,0,0,0,0,
  0,8,183,183,183,183,183,183,248,255,192,183,183,183,183,183,8,39,255,255,255,255,255,255,255,99,255,255,
  255,242,169,77,5,0,31,255,255,255,255,255,255,255,255,255,255,255,255,27,0,0,0,0,0,0,0,0,
  0,0,0,91,139,139,139,139,243,255,154,139,139,139,139,6,0,22,163,241,170,143,198,246,165,92,255,178,
  53,3,0,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,167,255,255,255,255,255,255,255,255,255,255,255,11,0,0,39,255,120,0,192,240,13,83,255,127,
  0,0,0,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,167,255,43,0,0,227,255,31,0,0,219,255,11,0,49,143,247,197,144,224,217,143,110,255,127,
  0,0,0,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,167,255,136,111,111,240,255,129,111,111,235,255,11,0,87,255,255,255,255,255,255,255,131,255,255,
  255,255,255,255,127,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,167,255,255,255,255,255,255,255,255,255,255,255,11,0,0,0,0,119,255,99,0,0,87,255,227,
  199,249,255,199,99,51,255,255,255,255,255,255,255,255,255,255,255,255,255,255,55,0,0,0,0,0,0,0,
  0,0,0,167,255,43,0,0,229,255,30,0,0,219,255,11,0,46,155,155,202,255,195,155,155,103,255,116,
  0,227,251,0,0,47,231,231,231,231,231,231,252,255,236,231,231,231,231,231,50,0,0,0,0,0,0,0,
  0,0,0,167,255,255,255,255,255,255,255,255,255,255,255,11,0,75,255,255,255,255,255,255,255,130,255,100,
  0,227,251,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,94,189,201,143,179,255,235,143,143,143,143,143,6,0,0,0,53,251,255,190,17,0,153,255,62,
  0,227,251,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,39,250,246,62,188,255,149,0,0,0,0,0,0,0,0,10,217,255,255,255,219,39,216,255,20,
  0,227,251,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,111,255,249,255,247,35,0,0,0,0,0,0,0,13,191,255,224,255,186,255,132,255,201,0,
  0,227,251,0,0,0,0,0,0,0,0,0,219,255,47,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,12,96,244,255,255,242,169,118,66,27,19,13,6,1,131,255,188,122,255,99,64,178,255,115,0,
  0,227,251,0,0,0,0,0,1,2,0,2,228,255,44,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,29,206,251,255,255,215,179,249,255,255,255,255,255,255,255,107,8,152,15,119,255,99,43,254,230,16,0,
  0,227,251,0,0,0,0,0,9,239,250,251,255,253,10,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,145,224,156,75,1,0,16,76,124,157,173,189,205,216,11,0,0,0,114,243,95,0,104,83,0,0,
  0,199,220,0,0,0,0,0,0,147,249,239,197,85,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_quota_updated = {
  .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 56, .h = 23 },
  .data_size = sizeof(bitmap_quota_updated), .data = bitmap_quota_updated
};

static lv_obj_t *quotaUpdatedTime = nullptr;
static uint32_t quotaLastRefreshClickMs = 0;

static void recordQuotaFetchTime() {
  if (!quotaUpdatedTime) return;
  const time_t now = time(nullptr);
  // Device time must have been synchronized before it can represent Beijing time.
  if (now < 1700000000) return;
  struct tm tmNow;
  localtime_r(&now, &tmNow);
  char text[12];
  strftime(text, sizeof(text), "%H:%M:%S", &tmNow);
  lv_label_set_text(quotaUpdatedTime, text);
}

// V0.9.6: Render authoritative reset timestamps supplied by Windows backend.
// Supported contract: five.reset_at / week.reset_at = ISO8601 with Z or +HH:MM,
// or Unix timestamp seconds / milliseconds. Never infer a reset from the quota window.
static bool parseResetAt(JsonVariantConst value, time_t &result) {
  if (value.isNull()) return false;
  if (value.is<long long>() || value.is<unsigned long long>() || value.is<long>() || value.is<int>()) {
    int64_t n = value.as<int64_t>();
    if (n > 100000000000LL) n /= 1000;
    if (n < 1700000000LL || n > 4102444800LL) return false;
    result = (time_t)n;
    return true;
  }
  if (!value.is<const char *>()) return false;
  const char *raw = value.as<const char *>();
  if (!raw || !raw[0]) return false;
  // Accept stringified Unix epoch, too.
  if (raw[0] >= '0' && raw[0] <= '9' && strlen(raw) >= 10 && strlen(raw) <= 13 && !strchr(raw, '-')) {
    int64_t n = atoll(raw);
    if (n > 100000000000LL) n /= 1000;
    if (n < 1700000000LL || n > 4102444800LL) return false;
    result = (time_t)n;
    return true;
  }
  int year=0,month=0,day=0,hour=0,minute=0,second=0;
  if (sscanf(raw, "%4d-%2d-%2dT%2d:%2d:%2d", &year,&month,&day,&hour,&minute,&second) < 5 &&
      sscanf(raw, "%4d-%2d-%2d %2d:%2d:%2d", &year,&month,&day,&hour,&minute,&second) < 5) return false;
  if (year < 2023 || year > 2100 || month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) return false;
  const char *tz = strchr(raw, 'T');
  if (!tz) tz = strchr(raw, ' ');
  if (!tz) return false;
  // ISO without timezone is ambiguous: refuse rather than guess.
  tz++;
  // move past HH:MM and optional :SS, fractional seconds
  if (strlen(tz) < 5) return false;
  tz += 5;
  if (*tz == ':') tz += 3;
  if (*tz == '.') { tz++; while (*tz >= '0' && *tz <= '9') tz++; }
  int offsetSec = 0;
  if (*tz == 'Z' || *tz == 'z') {
    if (tz[1] != '\0') return false;
  } else if (*tz == '+' || *tz == '-') {
    int oh=0,om=0;
    int sign=(*tz == '+') ? 1 : -1;
    tz++;
    if (sscanf(tz, "%2d:%2d", &oh,&om) < 1 || oh > 23 || om > 59) return false;
    offsetSec = sign * (oh*3600 + om*60);
  } else return false;
  struct tm utc = {};
  utc.tm_year = year - 1900;
  utc.tm_mon = month - 1;
  utc.tm_mday = day;
  utc.tm_hour = hour;
  utc.tm_min = minute;
  utc.tm_sec = second;
  // Convert UTC calendar date to Unix seconds without timegm(), which is not
  // declared by some ESP32 Arduino core/newlib toolchains. The surrounding
  // timezone offset adjustment remains unchanged.
  int y = utc.tm_year + 1900;
  const unsigned m = (unsigned)utc.tm_mon + 1;
  const unsigned d = (unsigned)utc.tm_mday;
  y -= (m <= 2);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned yday = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t daysSinceEpoch = (int64_t)era * 146097 + (int64_t)yday - 719468;
  const time_t instant = (time_t)(daysSinceEpoch * 86400 +
      (int64_t)utc.tm_hour * 3600 + utc.tm_min * 60 + utc.tm_sec);
  if (instant < 1700000000) return false;
  result = instant - offsetSec;
  return true;
}

static void updateResetLabel(lv_obj_t *label, JsonVariantConst value) {
  if (!label) return;
  time_t resetAt = 0;
  if (!parseResetAt(value, resetAt)) {
    lv_label_set_text(label, "Reset --");
    return;
  }
  struct tm local = {};
  localtime_r(&resetAt, &local); // configured to Asia/Shanghai elsewhere
  char buf[32];
  strftime(buf, sizeof(buf), "Reset %m.%d %H:%M", &local);
  lv_label_set_text(label, buf);
}

void showStatus(const char *message) {
  if (statusLabel) lv_label_set_text(statusLabel, message);
}

void refresh_event(lv_event_t *event) {
  (void)event;
  const uint32_t now = millis();
  // Prevent accidental double-taps from queuing repeated refresh requests.
  if (quotaLastRefreshClickMs != 0 &&
      (uint32_t)(now - quotaLastRefreshClickMs) < 1200) return;
  quotaLastRefreshClickMs = now;
  if (refreshingOnServer || refreshRequested) {
    showStatus("Server refreshing...");
    return;
  }
  refreshRequested = true;  // Network request happens in loop(), not LVGL callback
  showStatus("Refresh requested...");
}

void create_codex_ui() {
  lv_obj_t *screen = lv_scr_act();
  lv_obj_set_style_bg_color(screen, lv_color_hex(0x101827), 0);
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *title = lv_label_create(screen);
  lv_label_set_text(title, "Codex Mini");
  lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

  label5h = lv_label_create(screen);
  lv_label_set_text(label5h, "5h Remaining       --%");
  lv_obj_set_style_text_color(label5h, lv_color_hex(0x66E6BA), 0);
  lv_obj_align(label5h, LV_ALIGN_TOP_LEFT, 16, 42);

  bar5h = lv_bar_create(screen);
  lv_obj_set_size(bar5h, 208, 12);
  lv_obj_align(bar5h, LV_ALIGN_TOP_MID, 0, 68);
  lv_bar_set_range(bar5h, 0, 100);
  lv_bar_set_value(bar5h, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(bar5h, lv_color_hex(0x35445C), LV_PART_MAIN);
  lv_obj_set_style_bg_color(bar5h, lv_color_hex(0x45D4A4), LV_PART_INDICATOR);

  labelWeek = lv_label_create(screen);
  lv_label_set_text(labelWeek, "Week Remaining   --%");
  lv_obj_set_style_text_color(labelWeek, lv_color_hex(0x79B6FF), 0);
  lv_obj_align(labelWeek, LV_ALIGN_TOP_LEFT, 16, 115);

  barWeek = lv_bar_create(screen);
  lv_obj_set_size(barWeek, 208, 12);
  lv_obj_align(barWeek, LV_ALIGN_TOP_MID, 0, 141);
  lv_bar_set_range(barWeek, 0, 100);
  lv_bar_set_value(barWeek, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(barWeek, lv_color_hex(0x35445C), LV_PART_MAIN);
  lv_obj_set_style_bg_color(barWeek, lv_color_hex(0x5796EB), LV_PART_INDICATOR);

  // Reset labels sit under their respective bars. Time is shown in Beijing time.
  reset5hLabel = lv_label_create(screen);
  lv_label_set_text(reset5hLabel, "Reset --");
  lv_obj_set_style_text_color(reset5hLabel, lv_color_hex(0x92BFAF), 0);
  lv_obj_set_style_text_font(reset5hLabel, LV_FONT_DEFAULT, 0);
  lv_obj_align(reset5hLabel, LV_ALIGN_TOP_LEFT, 16, 84);

  resetWeekLabel = lv_label_create(screen);
  lv_label_set_text(resetWeekLabel, "Reset --");
  lv_obj_set_style_text_color(resetWeekLabel, lv_color_hex(0x93AECF), 0);
  lv_obj_set_style_text_font(resetWeekLabel, LV_FONT_DEFAULT, 0);
  lv_obj_align(resetWeekLabel, LV_ALIGN_TOP_LEFT, 16, 157);

  statusLabel = lv_label_create(screen);
  lv_label_set_text(statusLabel, "Connecting WiFi...");
  lv_obj_set_style_text_color(statusLabel, lv_color_hex(0xAFC0D8), 0);
  lv_obj_set_width(statusLabel, 224);
  lv_obj_set_style_text_align(statusLabel, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(statusLabel, LV_ALIGN_TOP_MID, 0, 174);

  // One compact row replaces the large Refresh button.
  // The 42x40 clickable area is deliberately larger than the icon for touch accuracy.
  lv_obj_t *refreshBtn = lv_btn_create(screen);
  lv_obj_set_size(refreshBtn, 42, 40);
  lv_obj_set_pos(refreshBtn, 13, 190);
  lv_obj_set_style_bg_opa(refreshBtn, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(refreshBtn, 0, LV_PART_MAIN);
  lv_obj_set_style_shadow_width(refreshBtn, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_color(refreshBtn, lv_color_hex(0x35445C), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(refreshBtn, LV_OPA_50, LV_STATE_PRESSED);
  lv_obj_set_style_radius(refreshBtn, LV_RADIUS_CIRCLE, 0);
  lv_obj_add_event_cb(refreshBtn, refresh_event, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *refreshIcon = lv_label_create(refreshBtn);
  lv_label_set_text(refreshIcon, LV_SYMBOL_REFRESH);
  lv_obj_set_style_text_color(refreshIcon, lv_color_hex(0xAFC0D8), 0);
  lv_obj_center(refreshIcon);

  // English text uses the existing LVGL font; no extra bitmap font needed.
  lv_obj_t *updatedText = lv_label_create(screen);
  lv_label_set_text(updatedText, "Updated");
  lv_obj_set_style_text_color(updatedText, lv_color_hex(0xAFC0D8), 0);
  lv_obj_set_pos(updatedText, 64, 202);
  lv_obj_clear_flag(updatedText, LV_OBJ_FLAG_CLICKABLE);

  quotaUpdatedTime = lv_label_create(screen);
  lv_label_set_text(quotaUpdatedTime, "--:--:--");
  lv_obj_set_style_text_color(quotaUpdatedTime, lv_color_hex(0xAFC0D8), 0);
  // Leave roughly two character widths between "Updated" and the clock.
  lv_obj_set_pos(quotaUpdatedTime, 140, 202);
  lv_obj_clear_flag(quotaUpdatedTime, LV_OBJ_FLAG_CLICKABLE);

  uiReady = true;
}

void updateQuota(int five, int week) {
  five = constrain(five, 0, 100);
  week = constrain(week, 0, 100);
  char text[48];

  snprintf(text, sizeof(text), "5h Remaining       %d%%", five);
  lv_label_set_text(label5h, text);
  snprintf(text, sizeof(text), "Week Remaining   %d%%", week);
  lv_label_set_text(labelWeek, text);
  lv_bar_set_value(bar5h, five, LV_ANIM_ON);
  lv_bar_set_value(barWeek, week, LV_ANIM_ON);
  hasQuota = true;
}

bool fetchQuota() {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, API_STATE)) {
    showStatus("HTTP init failed");
    return false;
  }
  http.addHeader("X-Codex-Mini-Token", DEVICE_TOKEN);
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("State request failed: HTTP %d\n", code);
    http.end();
    showStatus(hasQuota ? "Offline - cached quota" : "Sync failed");
    return false;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getStream());
  http.end();
  if (err) {
    Serial.printf("JSON error: %s\n", err.c_str());
    showStatus("JSON parse failed");
    return false;
  }

  if (!doc["five"]["remaining"].is<int>() &&
      !doc["five"]["remaining"].is<float>()) {
    showStatus("Missing 5h quota");
    return false;
  }
  if (!doc["week"]["remaining"].is<int>() &&
      !doc["week"]["remaining"].is<float>()) {
    showStatus("Missing week quota");
    return false;
  }

  int five = doc["five"]["remaining"].as<int>();
  int week = doc["week"]["remaining"].as<int>();
  updateQuota(five, week);
  // Only the server may provide authoritative reset times.
  updateResetLabel(reset5hLabel, doc["five"]["reset_at"]);
  updateResetLabel(resetWeekLabel, doc["week"]["reset_at"]);
  recordQuotaFetchTime();

  refreshingOnServer = doc["refreshing"] | false;
  const char *source = doc["source"] | "unknown";
  if (refreshingOnServer) {
    showStatus("Server refreshing...");
  } else if (strcmp(source, "real") == 0) {
    showStatus("Online - real data");
  } else {
    showStatus("Online - source unknown");
  }
  Serial.printf("Quota: 5h=%d%%, week=%d%%, source=%s\n", five, week, source);
  return true;
}

void requestRefresh() {
  if (WiFi.status() != WL_CONNECTED) {
    showStatus("WiFi offline");
    return;
  }

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, API_REFRESH)) {
    showStatus("HTTP init failed");
    return;
  }
  http.addHeader("X-Codex-Mini-Token", DEVICE_TOKEN);
  int code = http.POST("");
  http.end();

  if (code == HTTP_CODE_ACCEPTED) {
    showStatus("Refresh queued...");
    refreshingOnServer = true;
    nextRefreshPollMs = millis() + REFRESH_CHECK_MS;
  } else {
    Serial.printf("Refresh request failed: HTTP %d\n", code);
    showStatus("Refresh failed");
  }
}

void handleNetwork() {
  if (!uiReady) return;
  uint32_t now = millis();
  bool connected = WiFi.status() == WL_CONNECTED;

  if (!connected) {
    if (lastWifiConnected) {
      showStatus(hasQuota ? "WiFi off - cached data" : "WiFi disconnected");
      lastWifiConnected = false;
    }
    if ((uint32_t)(now - lastWifiAttemptMs) >= WIFI_RETRY_MS) {
      lastWifiAttemptMs = now;
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      Serial.println("Retrying WiFi...");
    }
    return;
  }

  if (!lastWifiConnected) {
    lastWifiConnected = true;
    lastPollMs = now - POLL_INTERVAL_MS;  // Fetch immediately after connecting
    Serial.print("WiFi connected, IP: ");
    Serial.println(WiFi.localIP());
    showStatus("WiFi connected");
  }

  if (refreshRequested) {
    refreshRequested = false;
    requestRefresh();
  }

  now = millis();
  bool timedPoll = (uint32_t)(now - lastPollMs) >= POLL_INTERVAL_MS;
  bool refreshPoll = refreshingOnServer &&
                     (int32_t)(now - nextRefreshPollMs) >= 0;
  if (timedPoll || refreshPoll) {
    lastPollMs = now;
    bool ok = fetchQuota();
    if (refreshingOnServer) {
      nextRefreshPollMs = millis() + REFRESH_CHECK_MS;
    }
    if (!ok) {
      // Avoid hammering the backend if it is unavailable
      refreshingOnServer = false;
    }
  }
}


// Add pages in display order. No BOOT handler changes are needed later.
static void reportUiMemory() {
  lv_mem_monitor_t memory = {};
  lv_mem_monitor(&memory);
  char text[128];
  const int length = snprintf(text, sizeof(text), "[UI] p=%u used=%lu free=%lu max=%lu big=%lu\n",
      unsigned(currentPage + 1), (unsigned long)(memory.total_size - memory.free_size),
      (unsigned long)memory.free_size, (unsigned long)memory.max_used,
      (unsigned long)memory.free_biggest_size);
  // Diagnostics must never wait for a USB monitor or stall the GUI.
  if (Serial && length > 0 && Serial.availableForWrite() >= length)
    Serial.write((const uint8_t *)text, size_t(length));
}

static void pageLoadEvent(lv_event_t *event) {
  if (lv_event_get_code(event) == LV_EVENT_SCREEN_LOAD_START) pageTransitionRunning = true;
  else {
    pageTransitionRunning = false;
    lv_obj_set_pos(lv_event_get_target(event), 0, 0);
    reportUiMemory();
  }
}

void registerPage(lv_obj_t *page) {
  if (page != nullptr && pageCount < MAX_PAGES) {
    pages[pageCount++] = page;
    lv_obj_add_event_cb(page, pageLoadEvent, LV_EVENT_SCREEN_LOAD_START, nullptr);
    lv_obj_add_event_cb(page, pageLoadEvent, LV_EVENT_SCREEN_LOADED, nullptr);
  }
}

static lv_obj_t *pageDots[MAX_PAGES] = {nullptr};
static void updatePageDots() {
  for (uint8_t i = 0; i < pageCount; ++i) {
    if (pageDots[i]) lv_obj_set_style_bg_color(pageDots[i],
        lv_color_hex(i == currentPage ? 0xFFFFFF : 0x58677A), 0);
  }
}

static void createPageDots() {
  lv_obj_t *top = lv_layer_top();
  const int startX = (240 - (pageCount * 7 + (pageCount - 1) * 6)) / 2;
  for (uint8_t i = 0; i < pageCount; ++i) {
    lv_obj_t *dot = lv_obj_create(top);
    lv_obj_set_pos(dot, startX + i * 13, 231);
    lv_obj_set_size(dot, 7, 7);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    pageDots[i] = dot;
  }
  updatePageDots();
}

static void jumpToPage(uint8_t target, bool forward) {
  if (target >= pageCount || target == currentPage || pageTransitionRunning) return;
  pageTransitionRunning = true;
  if (touchIndev) lv_indev_wait_release(touchIndev);
  currentPage = target;
  lv_scr_load_anim(pages[currentPage], forward ? LV_SCR_LOAD_ANIM_MOVE_LEFT :
                   LV_SCR_LOAD_ANIM_MOVE_RIGHT, 180, 0, false);
  updatePageDots();
  Serial.printf("Switched page %u/%u\n", currentPage + 1, pageCount);
}

static void changePage(int direction) {
  if (pageCount == 0 || direction == 0) return;
  jumpToPage((currentPage + pageCount + (direction > 0 ? 1 : -1)) % pageCount, direction > 0);
}

void nextPage() {
  changePage(1);
}

// V0.9.3: week labels as embedded LVGL alpha masks, no Chinese font dependency.
static const uint8_t clockWeekPixels0[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,0,0,35,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,75,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,0,0,35,255,217,167,167,167,167,167,167,167,167,167,167,209,255,75,0,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,0,0,35,255,143,0,0,0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,0,0,35,255,143,0,0,0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,0,0,35,255,143,0,0,0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,0,0,0,35,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,75,0,0,0,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,0,0,0,35,255,215,163,163,163,163,163,163,163,163,163,163,207,255,75,0,0,0,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,35,255,143,0,0,0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,0,0,35,255,143,0,0,0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,35,255,143,0,0,0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,35,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,75,0,0,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,0,0,35,255,217,167,167,167,167,167,167,167,167,167,167,209,255,75,0,0,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,0,0,35,255,143,0,0,
  0,0,0,0,0,0,0,0,119,255,75,0,0,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,0,8,63,35,0,0,0,0,0,0,0,0,0,0,14,31,9,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage0 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels0), .data = clockWeekPixels0
};
static const uint8_t clockWeekPixels1[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,11,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,27,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,9,207,207,207,207,207,207,207,207,207,207,207,207,207,207,207,207,207,207,207,207,22,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage1 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels1), .data = clockWeekPixels1
};
static const uint8_t clockWeekPixels2[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,231,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,235,0,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,0,0,184,203,203,203,203,203,203,203,203,203,203,203,203,203,203,188,0,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,161,215,215,215,215,215,215,215,215,215,215,215,215,215,215,215,215,215,215,168,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,191,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,199,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage2 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels2), .data = clockWeekPixels2
};
static const uint8_t clockWeekPixels3[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,0,75,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,83,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,52,175,175,175,175,175,
  175,175,175,175,175,175,175,175,175,175,175,57,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,0,0,0,0,146,163,163,163,
  163,163,163,163,163,163,163,163,163,99,0,0,0,0,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,227,255,255,255,255,255,255,255,255,255,255,255,255,155,0,0,0,0,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,99,171,171,171,171,171,171,
  171,171,171,171,171,171,171,171,171,171,171,171,94,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,147,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,139,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage3 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels3), .data = clockWeekPixels3
};
static const uint8_t clockWeekPixels4[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,11,147,147,147,147,147,147,
  147,147,147,147,147,147,147,147,147,147,147,147,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,19,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,19,255,151,0,0,0,72,
  255,83,0,0,147,251,0,0,0,0,179,255,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,19,255,151,0,0,0,79,255,75,0,0,147,251,0,0,0,0,179,255,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,19,255,151,0,0,0,91,
  255,65,0,0,147,251,0,0,0,0,179,255,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,19,255,151,0,0,0,107,255,47,0,0,147,251,0,0,0,0,179,255,0,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,19,255,151,0,0,0,142,
  255,23,0,0,147,251,0,0,0,0,179,255,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,19,255,151,0,0,0,188,230,0,0,0,147,251,0,0,0,0,179,255,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,0,19,255,151,0,0,0,234,
  181,0,0,0,147,251,0,0,0,0,179,255,0,0,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,0,19,255,151,0,0,83,255,126,0,0,0,145,253,1,0,0,0,179,255,0,0,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,19,255,151,0,3,215,240,
  19,0,0,0,125,255,128,103,104,118,179,255,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,19,255,151,7,164,255,120,0,0,0,0,34,213,253,255,255,247,188,255,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,19,255,156,209,255,172,6,
  0,0,0,0,0,0,0,0,0,0,179,255,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,19,255,151,85,103,2,0,0,0,0,0,0,0,0,0,0,0,179,255,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,19,255,151,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,179,255,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,19,255,213,151,151,151,151,151,151,151,151,151,151,151,151,151,151,225,255,0,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,19,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,0,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,19,255,151,0,0,0,0,0,0,0,0,0,0,0,0,0,0,179,255,0,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,15,203,121,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,109,155,0,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage4 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels4), .data = clockWeekPixels4
};
static const uint8_t clockWeekPixels5[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,0,95,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,63,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,61,163,163,163,163,163,
  173,255,228,163,163,163,163,163,163,163,163,40,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,0,0,0,0,0,0,0,51,255,152,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,0,0,0,0,0,0,0,
  87,255,112,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,123,255,71,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  159,255,31,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,0,0,23,151,151,151,151,227,255,153,151,151,151,151,158,156,14,0,0,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,0,0,0,39,255,255,255,255,
  255,255,255,255,255,255,255,255,255,12,0,0,0,0,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,26,255,165,0,0,0,0,0,195,250,0,0,0,0,0,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,0,0,0,0,69,
  255,123,0,0,0,0,0,216,228,0,0,0,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,113,255,80,0,0,0,0,0,238,207,0,0,0,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,157,
  255,37,0,0,0,0,5,255,181,0,0,0,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,0,204,245,2,0,0,0,0,31,255,155,0,0,0,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,0,0,5,249,
  200,0,0,0,0,0,58,255,128,0,0,0,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,0,48,255,152,0,0,0,0,0,84,255,102,0,0,0,0,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,124,159,159,159,159,191,255,
  205,159,159,159,159,159,198,255,191,159,159,159,129,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,199,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,207,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage5 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels5), .data = clockWeekPixels5
};
static const uint8_t clockWeekPixels6[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,28,76,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,101,135,135,135,135,135,135,135,135,135,135,
  135,135,135,135,135,48,0,0,0,0,0,0,0,0,0,0,0,215,251,34,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,91,0,0,0,0,0,0,0,0,0,0,
  0,101,255,155,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,91,106,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,0,7,233,249,24,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,136,255,130,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,191,223,0,53,79,79,79,209,231,79,79,
  79,79,1,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,35,160,52,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,191,223,0,171,255,255,255,255,255,255,255,255,255,3,75,255,91,0,0,0,131,175,175,175,175,175,175,
  175,175,175,175,175,175,175,175,175,175,175,175,142,0,0,0,0,0,0,0,0,191,223,0,0,0,0,0,187,219,0,0,
  0,0,0,75,255,91,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,207,0,0,0,
  0,0,0,0,0,192,223,0,0,0,0,0,187,219,0,0,0,0,0,75,255,91,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,196,217,55,255,255,255,255,255,255,255,255,
  255,255,143,75,255,91,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,202,210,20,95,95,95,95,95,95,95,95,95,95,53,75,255,91,0,0,0,0,0,0,0,0,18,13,
  0,0,0,0,0,0,66,3,0,0,0,0,0,0,0,0,0,0,0,0,0,209,203,0,0,0,0,0,0,0,0,0,
  0,0,0,75,255,91,0,0,0,0,0,0,0,0,161,247,85,0,0,0,0,120,255,117,0,0,0,0,0,0,0,0,
  0,0,0,0,0,231,183,0,11,83,83,83,83,83,83,83,83,35,0,75,255,91,0,0,0,0,0,0,0,41,252,238,
  15,0,0,0,0,17,232,246,37,0,0,0,0,0,0,0,0,0,0,0,5,253,153,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,0,0,0,170,255,120,0,0,0,0,0,0,89,255,193,1,0,0,0,0,0,0,
  0,0,0,0,31,255,124,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,0,48,254,232,11,
  0,0,0,0,0,0,0,184,255,105,0,0,0,0,0,0,0,0,0,0,84,255,86,0,35,255,95,0,0,0,0,31,
  255,107,0,75,255,91,0,0,0,0,0,0,180,255,110,0,0,0,0,0,0,0,0,34,246,242,29,0,0,0,0,0,
  0,0,0,0,149,255,23,0,35,255,95,0,0,0,0,31,255,107,0,75,255,91,0,0,0,0,0,79,255,226,7,0,
  0,0,0,0,0,0,0,0,121,255,174,0,0,0,0,0,0,0,0,0,214,211,0,0,35,255,255,255,255,255,255,255,
  255,107,0,75,255,91,0,0,0,0,18,231,255,80,0,0,0,0,0,0,0,0,0,0,6,219,255,77,0,0,0,0,
  0,0,0,62,255,141,0,0,35,255,148,83,83,83,83,83,83,35,0,75,255,91,0,0,0,1,174,255,173,0,0,0,
  0,0,0,0,0,0,0,0,0,76,255,222,7,0,0,0,0,0,0,184,251,33,0,0,35,255,95,0,0,0,0,0,
  0,0,0,96,255,81,0,0,0,123,255,235,25,0,0,0,0,0,0,0,0,0,0,0,0,0,188,255,120,0,0,0,
  0,0,29,254,160,0,0,0,0,0,0,0,0,0,0,0,211,245,243,254,247,33,0,0,0,146,254,75,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,54,248,124,0,0,0,0,0,0,79,39,0,0,0,0,0,0,0,0,0,0,0,
  81,143,137,110,43,0,0,0,0,0,45,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,22,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockWeekImage6 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 48, .h = 28},
  .data_size = sizeof(clockWeekPixels6), .data = clockWeekPixels6
};
static const lv_img_dsc_t *clockWeekImages[7] = {
  &clockWeekImage0, &clockWeekImage1, &clockWeekImage2,
  &clockWeekImage3, &clockWeekImage4, &clockWeekImage5, &clockWeekImage6
};
static const uint8_t clockDateGlyphPixels0[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,29,130,203,234,249,230,191,114,13,0,0,0,0,0,0,
  0,0,0,0,109,245,255,255,255,255,255,255,255,231,70,0,0,0,0,0,0,0,0,116,255,255,255,255,
  255,255,255,255,255,255,249,70,0,0,0,0,0,0,47,251,255,255,255,205,47,8,68,233,255,255,255,230,
  15,0,0,0,0,0,177,255,255,255,253,34,0,0,0,88,255,255,255,255,124,0,0,0,0,22,251,255,
  255,255,198,0,0,0,0,7,246,255,255,255,221,0,0,0,0,83,255,255,255,255,149,0,0,0,0,0,
  203,255,255,255,255,30,0,0,0,133,255,255,255,255,122,0,0,0,0,0,176,255,255,255,255,80,0,0,
  0,158,255,255,255,255,104,0,0,0,0,0,158,255,255,255,255,104,0,0,0,173,255,255,255,255,98,0,
  0,0,0,0,151,255,255,255,255,120,0,0,0,173,255,255,255,255,99,0,0,0,0,0,152,255,255,255,
  255,119,0,0,0,158,255,255,255,255,105,0,0,0,0,0,158,255,255,255,255,104,0,0,0,133,255,255,
  255,255,123,0,0,0,0,0,177,255,255,255,255,80,0,0,0,84,255,255,255,255,151,0,0,0,0,0,
  205,255,255,255,255,30,0,0,0,23,251,255,255,255,200,0,0,0,0,8,247,255,255,255,222,0,0,0,
  0,0,178,255,255,255,253,35,0,0,0,89,255,255,255,255,125,0,0,0,0,0,49,251,255,255,255,206,
  47,8,69,233,255,255,255,231,16,0,0,0,0,0,0,119,255,255,255,255,255,255,255,255,255,255,249,73,
  0,0,0,0,0,0,0,0,112,246,255,255,255,255,255,255,255,232,73,0,0,0,0,0,0,0,0,0,
  0,30,132,204,236,250,232,192,115,14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph0 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels0), .data = clockDateGlyphPixels0
};
static const uint8_t clockDateGlyphPixels1[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,25,81,137,193,245,255,255,255,255,116,0,0,0,0,0,0,0,
  0,0,0,244,255,255,255,255,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,244,255,255,255,255,
  255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,218,175,120,64,103,255,255,255,255,116,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,
  116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,
  255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,
  116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,92,255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,
  255,255,255,255,116,0,0,0,0,0,0,0,0,0,0,212,255,255,255,255,255,255,255,255,255,255,255,255,
  236,0,0,0,0,0,0,212,255,255,255,255,255,255,255,255,255,255,255,255,236,0,0,0,0,0,0,212,
  255,255,255,255,255,255,255,255,255,255,255,255,236,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph1 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels1), .data = clockDateGlyphPixels1
};
static const uint8_t clockDateGlyphPixels2[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,18,72,127,180,215,241,251,245,226,179,102,12,0,0,0,0,0,0,
  0,0,208,255,255,255,255,255,255,255,255,255,255,228,66,0,0,0,0,0,0,0,208,255,255,255,255,255,
  255,255,255,255,255,255,247,54,0,0,0,0,0,0,208,255,205,108,40,9,30,110,243,255,255,255,255,200,
  0,0,0,0,0,0,160,68,0,0,0,0,0,0,86,255,255,255,255,255,30,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,239,255,255,255,255,67,0,0,0,0,0,0,0,0,0,0,0,0,0,0,214,
  255,255,255,255,64,0,0,0,0,0,0,0,0,0,0,0,0,0,14,247,255,255,255,255,26,0,0,0,
  0,0,0,0,0,0,0,0,0,0,127,255,255,255,255,187,0,0,0,0,0,0,0,0,0,0,0,0,
  0,70,250,255,255,255,252,55,0,0,0,0,0,0,0,0,0,0,0,0,65,245,255,255,255,255,105,0,
  0,0,0,0,0,0,0,0,0,0,0,70,246,255,255,255,255,119,0,0,0,0,0,0,0,0,0,0,
  0,0,74,248,255,255,255,254,109,0,0,0,0,0,0,0,0,0,0,0,0,78,249,255,255,255,253,98,
  0,0,0,0,0,0,0,0,0,0,0,0,83,250,255,255,255,252,92,0,0,0,0,0,0,0,0,0,
  0,0,0,87,251,255,255,255,251,86,0,0,0,0,0,0,0,0,0,0,0,0,92,252,255,255,255,250,
  81,0,0,0,0,0,0,0,0,0,0,0,0,0,220,255,255,255,255,255,255,255,255,255,255,255,255,255,
  112,0,0,0,0,0,220,255,255,255,255,255,255,255,255,255,255,255,255,255,112,0,0,0,0,0,220,255,
  255,255,255,255,255,255,255,255,255,255,255,255,112,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph2 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels2), .data = clockDateGlyphPixels2
};
static const uint8_t clockDateGlyphPixels3[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,3,54,118,180,211,233,251,243,225,185,118,26,0,0,0,0,0,
  0,0,0,88,255,255,255,255,255,255,255,255,255,255,246,109,0,0,0,0,0,0,0,88,255,255,255,255,
  255,255,255,255,255,255,255,255,90,0,0,0,0,0,0,83,191,114,55,29,7,30,106,238,255,255,255,255,
  217,0,0,0,0,0,0,0,0,0,0,0,0,0,0,79,255,255,255,255,255,21,0,0,0,0,0,0,
  0,0,0,0,0,0,0,4,249,255,255,255,255,35,0,0,0,0,0,0,0,0,0,0,0,0,0,5,
  250,255,255,255,253,7,0,0,0,0,0,0,0,0,0,0,0,0,0,80,255,255,255,255,185,0,0,0,
  0,0,0,0,0,0,0,0,6,33,111,238,255,255,255,237,46,0,0,0,0,0,0,0,0,0,208,255,
  255,255,255,255,255,252,173,39,0,0,0,0,0,0,0,0,0,0,208,255,255,255,255,255,255,242,153,44,
  0,0,0,0,0,0,0,0,0,0,208,255,255,255,255,255,255,255,255,247,91,0,0,0,0,0,0,0,
  0,0,0,0,3,21,70,180,255,255,255,255,250,39,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  184,255,255,255,255,128,0,0,0,0,0,0,0,0,0,0,0,0,0,0,120,255,255,255,255,157,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,181,255,255,255,255,137,0,0,0,0,46,209,141,76,43,20,
  5,24,71,178,255,255,255,255,255,62,0,0,0,0,48,255,255,255,255,255,255,255,255,255,255,255,255,255,
  164,0,0,0,0,0,48,255,255,255,255,255,255,255,255,255,255,255,246,132,3,0,0,0,0,0,1,45,
  109,171,206,227,248,249,238,211,171,105,22,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph3 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels3), .data = clockDateGlyphPixels3
};
static const uint8_t clockDateGlyphPixels4[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,64,254,255,255,255,255,188,0,0,0,0,0,
  0,0,0,0,0,0,0,12,222,255,255,255,255,255,188,0,0,0,0,0,0,0,0,0,0,0,0,152,
  255,255,255,255,255,255,188,0,0,0,0,0,0,0,0,0,0,0,69,255,255,255,255,255,255,255,188,0,
  0,0,0,0,0,0,0,0,0,14,226,255,255,223,255,255,255,255,188,0,0,0,0,0,0,0,0,0,
  0,158,255,255,253,72,255,255,255,255,188,0,0,0,0,0,0,0,0,0,75,255,255,255,144,16,255,255,
  255,255,188,0,0,0,0,0,0,0,0,17,230,255,255,224,11,16,255,255,255,255,188,0,0,0,0,0,
  0,0,0,164,255,255,255,71,0,16,255,255,255,255,188,0,0,0,0,0,0,0,81,255,255,255,161,0,
  0,16,255,255,255,255,188,0,0,0,0,0,0,20,233,255,255,233,18,0,0,16,255,255,255,255,188,0,
  0,0,0,0,0,161,255,255,255,87,0,0,0,16,255,255,255,255,188,0,0,0,0,0,0,200,255,255,
  178,0,0,0,0,16,255,255,255,255,188,0,0,0,0,0,0,200,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,140,0,0,0,200,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,140,0,0,
  0,200,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,140,0,0,0,0,0,0,0,0,0,0,
  0,16,255,255,255,255,188,0,0,0,0,0,0,0,0,0,0,0,0,0,0,16,255,255,255,255,188,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,16,255,255,255,255,188,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,16,255,255,255,255,188,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph4 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels4), .data = clockDateGlyphPixels4
};
static const uint8_t clockDateGlyphPixels5[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,36,255,255,255,255,255,255,255,255,255,255,255,255,124,0,0,0,0,
  0,0,36,255,255,255,255,255,255,255,255,255,255,255,255,124,0,0,0,0,0,0,36,255,255,255,255,255,
  255,255,255,255,255,255,255,124,0,0,0,0,0,0,36,255,255,255,232,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,36,255,255,255,232,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,36,255,
  255,255,232,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,36,255,255,255,249,210,242,250,234,195,
  129,26,0,0,0,0,0,0,0,0,36,255,255,255,255,255,255,255,255,255,255,248,109,0,0,0,0,0,
  0,0,36,255,255,255,255,255,255,255,255,255,255,255,255,113,0,0,0,0,0,0,35,203,126,69,37,10,
  14,76,211,255,255,255,255,249,31,0,0,0,0,0,0,0,0,0,0,0,0,0,14,220,255,255,255,255,
  132,0,0,0,0,0,0,0,0,0,0,0,0,0,0,105,255,255,255,255,194,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,54,255,255,255,255,221,0,0,0,0,0,0,0,0,0,0,0,0,0,0,54,
  255,255,255,255,220,0,0,0,0,0,0,0,0,0,0,0,0,0,0,105,255,255,255,255,192,0,0,0,
  0,0,0,0,0,0,0,0,0,0,14,220,255,255,255,255,123,0,0,0,0,0,208,165,102,55,31,8,
  13,75,210,255,255,255,255,241,22,0,0,0,0,0,236,255,255,255,255,255,255,255,255,255,255,255,252,84,
  0,0,0,0,0,0,236,255,255,255,255,255,255,255,255,255,255,230,73,0,0,0,0,0,0,0,25,84,
  142,192,215,234,251,243,221,171,96,9,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph5 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels5), .data = clockDateGlyphPixels5
};
static const uint8_t clockDateGlyphPixels6[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,19,113,185,226,247,240,216,186,117,41,0,0,0,0,
  0,0,0,0,0,111,241,255,255,255,255,255,255,255,255,255,12,0,0,0,0,0,0,0,152,255,255,255,
  255,255,255,255,255,255,255,255,12,0,0,0,0,0,0,109,255,255,255,255,217,92,25,6,29,60,120,205,
  11,0,0,0,0,0,24,247,255,255,255,206,13,0,0,0,0,0,0,0,0,0,0,0,0,0,129,255,
  255,255,255,50,0,0,0,0,0,0,0,0,0,0,0,0,0,0,214,255,255,255,209,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,17,254,255,255,255,157,87,181,233,251,238,199,124,18,0,0,0,0,0,
  0,54,255,255,255,255,248,255,255,255,255,255,255,255,234,66,0,0,0,0,0,71,255,255,255,255,255,255,
  255,255,255,255,255,255,255,245,48,0,0,0,0,79,255,255,255,255,255,242,89,15,34,168,255,255,255,255,
  193,0,0,0,0,65,255,255,255,255,255,123,0,0,0,7,231,255,255,255,255,28,0,0,0,44,255,255,
  255,255,255,55,0,0,0,0,169,255,255,255,255,71,0,0,0,4,247,255,255,255,255,34,0,0,0,0,
  147,255,255,255,255,80,0,0,0,0,191,255,255,255,255,55,0,0,0,0,169,255,255,255,255,55,0,0,
  0,0,96,255,255,255,255,123,0,0,0,7,231,255,255,255,242,5,0,0,0,0,7,214,255,255,255,242,
  88,15,34,168,255,255,255,255,137,0,0,0,0,0,0,53,243,255,255,255,255,255,255,255,255,255,255,206,
  12,0,0,0,0,0,0,0,56,223,255,255,255,255,255,255,255,255,180,20,0,0,0,0,0,0,0,0,
  0,8,105,185,230,250,243,216,158,64,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph6 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels6), .data = clockDateGlyphPixels6
};
static const uint8_t clockDateGlyphPixels7[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,48,255,255,255,255,255,255,255,255,255,255,255,255,255,255,164,0,0,
  0,0,48,255,255,255,255,255,255,255,255,255,255,255,255,255,255,164,0,0,0,0,48,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,163,0,0,0,0,0,0,0,0,0,0,0,0,0,6,232,255,255,255,
  255,95,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,230,6,0,0,0,0,0,0,
  0,0,0,0,0,0,0,201,255,255,255,255,121,0,0,0,0,0,0,0,0,0,0,0,0,0,55,255,
  255,255,255,244,18,0,0,0,0,0,0,0,0,0,0,0,0,0,165,255,255,255,255,147,0,0,0,0,
  0,0,0,0,0,0,0,0,0,24,249,255,255,255,253,35,0,0,0,0,0,0,0,0,0,0,0,0,
  0,127,255,255,255,255,173,0,0,0,0,0,0,0,0,0,0,0,0,0,5,230,255,255,255,255,59,0,
  0,0,0,0,0,0,0,0,0,0,0,0,90,255,255,255,255,200,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,200,255,255,255,255,85,0,0,0,0,0,0,0,0,0,0,0,0,0,52,255,255,255,255,
  223,3,0,0,0,0,0,0,0,0,0,0,0,0,0,162,255,255,255,255,111,0,0,0,0,0,0,0,
  0,0,0,0,0,0,22,248,255,255,255,240,12,0,0,0,0,0,0,0,0,0,0,0,0,0,125,255,
  255,255,255,137,0,0,0,0,0,0,0,0,0,0,0,0,0,5,229,255,255,255,250,28,0,0,0,0,
  0,0,0,0,0,0,0,0,0,88,255,255,255,255,163,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,197,255,255,255,255,49,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph7 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels7), .data = clockDateGlyphPixels7
};
static const uint8_t clockDateGlyphPixels8[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,19,112,183,224,244,252,241,216,171,93,6,0,0,0,0,0,
  0,0,0,83,239,255,255,255,255,255,255,255,255,255,221,46,0,0,0,0,0,0,55,252,255,255,255,255,
  255,255,255,255,255,255,255,231,18,0,0,0,0,0,172,255,255,255,255,187,41,10,62,221,255,255,255,255,
  112,0,0,0,0,0,223,255,255,255,253,20,0,0,0,82,255,255,255,255,162,0,0,0,0,0,218,255,
  255,255,233,0,0,0,0,42,255,255,255,255,157,0,0,0,0,0,170,255,255,255,253,20,0,0,0,82,
  255,255,255,255,108,0,0,0,0,0,47,250,255,255,255,185,40,9,61,221,255,255,255,224,9,0,0,0,
  0,0,0,64,227,255,255,255,255,255,255,255,255,255,199,29,0,0,0,0,0,0,0,0,32,203,255,255,
  255,255,255,255,255,162,12,0,0,0,0,0,0,0,1,129,252,255,255,255,255,255,255,255,255,255,240,77,
  0,0,0,0,0,0,140,255,255,255,255,159,37,10,51,195,255,255,255,253,74,0,0,0,0,21,250,255,
  255,255,203,1,0,0,0,20,242,255,255,255,206,0,0,0,0,76,255,255,255,255,135,0,0,0,0,0,
  195,255,255,255,255,11,0,0,0,85,255,255,255,255,134,0,0,0,0,0,195,255,255,255,255,20,0,0,
  0,57,255,255,255,255,201,1,0,0,0,19,242,255,255,255,246,1,0,0,0,4,235,255,255,255,255,156,
  36,9,50,192,255,255,255,255,174,0,0,0,0,0,98,255,255,255,255,255,255,255,255,255,255,255,255,246,
  42,0,0,0,0,0,0,109,245,255,255,255,255,255,255,255,255,255,227,63,0,0,0,0,0,0,0,0,
  26,117,184,226,245,253,242,218,172,97,10,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph8 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels8), .data = clockDateGlyphPixels8
};
static const uint8_t clockDateGlyphPixels9[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,6,94,175,226,247,244,220,161,72,0,0,0,0,0,0,0,
  0,0,0,49,218,255,255,255,255,255,255,255,255,185,17,0,0,0,0,0,0,0,46,240,255,255,255,255,
  255,255,255,255,255,255,208,12,0,0,0,0,0,1,205,255,255,255,253,120,22,26,133,255,255,255,255,147,
  0,0,0,0,0,60,255,255,255,255,171,0,0,0,0,192,255,255,255,252,27,0,0,0,0,124,255,255,
  255,255,100,0,0,0,0,121,255,255,255,255,121,0,0,0,0,148,255,255,255,255,79,0,0,0,0,99,
  255,255,255,255,182,0,0,0,0,141,255,255,255,255,100,0,0,0,0,121,255,255,255,255,231,0,0,0,
  0,98,255,255,255,255,170,0,0,0,0,190,255,255,255,255,251,0,0,0,0,20,244,255,255,255,253,117,
  22,25,131,255,255,255,255,255,255,10,0,0,0,0,112,255,255,255,255,255,255,255,255,255,255,255,255,255,
  254,3,0,0,0,0,0,124,253,255,255,255,255,255,255,254,248,255,255,255,240,0,0,0,0,0,0,0,
  43,150,215,244,249,223,160,53,222,255,255,255,203,0,0,0,0,0,0,0,0,0,0,0,0,0,0,23,
  254,255,255,255,144,0,0,0,0,0,0,0,0,0,0,0,0,0,0,118,255,255,255,255,59,0,0,0,
  0,0,0,0,0,0,0,0,0,0,45,242,255,255,255,201,0,0,0,0,0,0,72,189,106,49,20,6,
  36,119,241,255,255,255,247,45,0,0,0,0,0,0,76,255,255,255,255,255,255,255,255,255,255,249,86,0,
  0,0,0,0,0,0,76,255,255,255,255,255,255,255,255,255,217,64,0,0,0,0,0,0,0,0,3,62,
  139,198,224,247,242,220,166,89,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph9 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 20, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels9), .data = clockDateGlyphPixels9
};
static const uint8_t clockDateGlyphPixels10[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,64,255,255,255,255,128,0,0,64,255,255,255,255,128,0,0,64,255,255,255,255,128,0,0,64,255,255,
  255,255,128,0,0,64,255,255,255,255,128,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t clockDateGlyph10 = {
  .header = {.cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 8, .h = 28},
  .data_size = sizeof(clockDateGlyphPixels10), .data = clockDateGlyphPixels10
};
static const lv_img_dsc_t *clockDateGlyphs[11] = {
  &clockDateGlyph0, &clockDateGlyph1, &clockDateGlyph2, &clockDateGlyph3, &clockDateGlyph4, &clockDateGlyph5, &clockDateGlyph6, &clockDateGlyph7, &clockDateGlyph8, &clockDateGlyph9, &clockDateGlyph10
};
static lv_obj_t *clockDateDigits[5] = {nullptr};
static lv_obj_t *clockWeekdayImage = nullptr;
static int clockLastYday = -1;
static int clockLastYear = -1;

// Rounded 7-segment white-on-black clock; pill-shaped strokes, no external font.
// 6 digits + 2 colons fit in 240 px; only the time is drawn.
static lv_obj_t *clockSegments[6][7] = {{nullptr}};
static bool clockLastValid = false;
static char clockLastText[9] = "";

static lv_obj_t *clockRect(lv_obj_t *parent, int x, int y, int w, int h) {
  lv_obj_t *r = lv_obj_create(parent);
  lv_obj_set_pos(r, x, y);
  lv_obj_set_size(r, w, h);
  lv_obj_set_style_bg_color(r, lv_color_white(), 0);
  lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(r, 0, 0);
  // Fully rounded capsule ends, replacing the squared-off V0.7 pixel look.
  lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_pad_all(r, 0, 0);
  lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
  return r;
}

static void createClockDigit(lv_obj_t *screen, int digit, int x, int y) {
  // Segment order: top, upper-right, lower-right, bottom,
  //                lower-left, upper-left, middle.
  const int w = 31, h = 90, t = 7;  // same glyph size and weight as V0.7
  const int half = h / 2;
  const int vx = x + w - t;
  const int topH = half - t - 1;
  const int bottomY = y + half + 1;
  const int bottomH = half - t - 1;
  clockSegments[digit][0] = clockRect(screen, x + t, y, w - 2 * t, t);
  clockSegments[digit][1] = clockRect(screen, vx, y + t, t, topH);
  clockSegments[digit][2] = clockRect(screen, vx, bottomY, t, bottomH);
  clockSegments[digit][3] = clockRect(screen, x + t, y + h - t, w - 2 * t, t);
  clockSegments[digit][4] = clockRect(screen, x, bottomY, t, bottomH);
  clockSegments[digit][5] = clockRect(screen, x, y + t, t, topH);
  clockSegments[digit][6] = clockRect(screen, x + t, y + half - t / 2, w - 2 * t, t);
}

static void drawClockTime(const char *hhmmss, bool valid) {
  // Standard 7-segment lookup bits: a,b,c,d,e,f,g.
  static const uint8_t masks[] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66,
    0x6D, 0x7D, 0x07, 0x7F, 0x6F
  };
  if (valid == clockLastValid && strcmp(clockLastText, hhmmss) == 0) return;
  clockLastValid = valid;
  strncpy(clockLastText, hhmmss, sizeof(clockLastText) - 1);
  clockLastText[sizeof(clockLastText) - 1] = '\0';

  const uint8_t positions[6] = {0, 1, 3, 4, 6, 7};
  for (uint8_t d = 0; d < 6; d++) {
    char ch = hhmmss[positions[d]];
    uint8_t bits = (ch >= '0' && ch <= '9') ? masks[ch - '0'] : 0x40;
    for (uint8_t seg = 0; seg < 7; seg++) {
      if (bits & (1u << seg))
        lv_obj_clear_flag(clockSegments[d][seg], LV_OBJ_FLAG_HIDDEN);
      else
        lv_obj_add_flag(clockSegments[d][seg], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void updateClock(lv_timer_t *timer) {
  (void)timer;
  time_t current = time(nullptr);
  if (current < 1700000000) {
    drawClockTime("--:--:--", false);
    for (int i = 0; i < 5; i++) if (clockDateDigits[i]) lv_obj_add_flag(clockDateDigits[i], LV_OBJ_FLAG_HIDDEN);
    if (clockWeekdayImage) lv_obj_add_flag(clockWeekdayImage, LV_OBJ_FLAG_HIDDEN);
    clockLastYday = -1;
    clockLastYear = -1;
    return;
  }
  struct tm localTime;
  localtime_r(&current, &localTime);
  char hhmmss[9];
  strftime(hhmmss, sizeof(hhmmss), "%H:%M:%S", &localTime);
  drawClockTime(hhmmss, true);

  // Beijing local date and weekday are updated when the day changes.
  if (localTime.tm_yday != clockLastYday || localTime.tm_year != clockLastYear) {
    clockLastYday = localTime.tm_yday;
    clockLastYear = localTime.tm_year;
    char mmdd[8];
    snprintf(mmdd, sizeof(mmdd), "%02d.%02d", localTime.tm_mon + 1, localTime.tm_mday);
    for (int i = 0; i < 5; i++) {
      int glyph = (mmdd[i] == '.') ? 10 : (mmdd[i] - '0');
      if (clockDateDigits[i] && glyph >= 0 && glyph <= 10) {
        lv_img_set_src(clockDateDigits[i], clockDateGlyphs[glyph]);
        lv_obj_clear_flag(clockDateDigits[i], LV_OBJ_FLAG_HIDDEN);
      }
    }
    if (clockWeekdayImage) {
      lv_img_set_src(clockWeekdayImage, clockWeekImages[localTime.tm_wday]);
      lv_obj_clear_flag(clockWeekdayImage, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void createClockPage() {
  lv_obj_t *screen = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(screen, 0, 0);
  lv_obj_set_style_pad_all(screen, 0, 0);
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

  // V0.8: preserve V0.7 dimensions, position and digit spacing; round all stroke ends.
  // Time area: 227px wide x 90px high, centered on 240x240.
  const int digitW = 31, colonW = 10, gap = 3, h = 90;
  const int totalW = 6 * digitW + 2 * colonW + 7 * gap;
  int x = (240 - totalW) / 2, y = (240 - h) / 2;
  int digit = 0;
  for (int element = 0; element < 8; element++) {
    if (element == 2 || element == 5) {
      clockRect(screen, x + 1, y + 27, 8, 8);
      clockRect(screen, x + 1, y + 56, 8, 8);
      x += colonW;
    } else {
      createClockDigit(screen, digit++, x, y);
      x += digitW;
    }
    if (element != 7) x += gap;
  }
  // Date row above the existing clock; existing clock digits keep their size and position.
  // Date digits and Chinese weekday use the same 28px-high alpha assets.
  // Glyph widths: 20 + 20 + 8 + 20 + 20 = 88px.
  const int dateXs[5] = {48, 68, 88, 96, 116};
  for (int i = 0; i < 5; i++) {
    clockDateDigits[i] = lv_img_create(screen);
    lv_img_set_src(clockDateDigits[i], clockDateGlyphs[i == 2 ? 10 : 0]);
    lv_obj_set_style_img_recolor(clockDateDigits[i], lv_color_hex(0xB8B8B8), 0);
    lv_obj_set_style_img_recolor_opa(clockDateDigits[i], LV_OPA_COVER, 0);
    lv_obj_set_pos(clockDateDigits[i], dateXs[i], 37);
    lv_obj_add_flag(clockDateDigits[i], LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(clockDateDigits[i], LV_OBJ_FLAG_CLICKABLE);
  }

  clockWeekdayImage = lv_img_create(screen);
  lv_img_set_src(clockWeekdayImage, clockWeekImages[1]);
  lv_obj_set_style_img_recolor(clockWeekdayImage, lv_color_hex(0xB8B8B8), 0);
  lv_obj_set_style_img_recolor_opa(clockWeekdayImage, LV_OPA_COVER, 0);
  lv_obj_set_pos(clockWeekdayImage, 144, 37);
  lv_obj_add_flag(clockWeekdayImage, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(clockWeekdayImage, LV_OBJ_FLAG_CLICKABLE);

  registerPage(screen);
  updateClock(nullptr);
  lv_timer_create(updateClock, 250, nullptr);
}

#include "WeatherFeature.h"


// Generated alpha-only LVGL assets: Chinese labels and large rounded digits.
// The embedded images avoid dependencies on an external Chinese font.
static const uint8_t bitmap_choose[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,19,47,26,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,8,50,0,0,0,0,73,24,0,212,215,10,0,0,
  0,0,0,0,103,255,143,0,40,199,199,199,199,199,199,199,189,64,0,0,0,0,0,0,0,96,224,146,0,0,0,0,
  0,0,0,0,0,0,124,103,8,0,0,0,0,95,218,121,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,73,231,175,0,0,0,0,0,48,223,206,0,0,0,0,0,0,79,67,0,0,0,0,0,16,206,248,82,0,0,41,
  255,238,3,251,255,11,0,0,0,0,0,0,103,255,143,0,51,255,255,255,255,255,255,255,255,75,0,0,0,0,0,0,
  0,147,255,151,0,0,0,0,0,0,0,0,0,50,252,255,227,89,0,0,0,71,255,245,19,0,0,0,0,0,185,207,
  207,207,207,204,0,0,0,0,0,79,255,195,0,0,0,0,0,55,255,235,0,0,0,0,0,99,252,255,129,0,0,0,
  0,0,133,255,251,68,0,136,255,236,179,254,255,183,179,179,106,0,0,0,103,255,143,0,0,8,227,245,32,0,124,255,
  193,0,0,0,0,191,255,255,255,255,255,255,255,255,255,255,255,203,0,0,0,0,42,183,255,112,0,0,0,0,204,216,
  58,0,0,0,0,0,227,255,255,255,255,251,0,0,0,0,0,79,255,195,0,0,0,0,0,55,255,235,0,0,0,18,
  160,255,255,181,7,0,0,0,0,0,0,155,255,167,36,245,255,255,255,255,255,255,255,255,151,0,72,219,234,255,240,219,
  79,0,96,255,202,92,249,236,38,0,0,0,0,185,247,247,249,255,255,247,247,247,247,247,247,197,0,0,0,0,0,0,
  71,19,239,239,239,239,248,240,239,239,239,239,7,0,227,255,3,0,235,251,99,255,255,255,255,255,255,255,255,127,0,0,
  0,55,255,235,0,15,128,241,255,255,145,4,0,0,0,0,0,0,0,9,113,2,165,255,155,0,0,251,255,11,0,0,
  0,0,83,255,255,255,255,255,91,0,0,154,255,255,247,58,0,0,0,0,0,0,0,0,93,255,198,0,0,0,0,0,
  0,0,0,0,0,8,0,0,0,19,255,255,255,255,255,255,255,255,255,255,7,0,227,255,3,0,235,251,99,255,255,255,
  255,255,255,255,255,127,0,0,0,55,255,235,18,229,255,255,225,79,0,0,0,0,0,0,0,0,0,0,0,0,12,154,
  22,0,0,251,255,11,0,0,0,0,0,0,103,255,143,0,0,1,92,227,255,255,254,163,33,0,0,38,243,243,243,243,
  250,255,251,243,243,243,243,243,243,243,243,3,0,178,174,31,0,0,0,0,0,0,247,255,39,0,0,0,0,0,227,255,
  3,0,235,251,3,7,7,7,7,85,255,197,7,3,0,0,0,55,255,235,0,73,247,137,11,0,0,0,0,0,0,0,
  0,0,0,0,0,0,122,195,195,195,195,255,255,198,195,195,195,58,0,0,103,255,143,3,127,222,255,255,195,137,251,255,
  252,187,76,39,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,3,51,255,255,240,85,0,0,0,0,0,247,255,
  39,0,0,0,0,0,227,255,200,199,251,251,0,30,89,0,0,79,255,195,0,0,1,7,7,62,255,236,7,7,25,7,
  7,7,7,7,7,7,1,0,0,55,255,255,255,155,159,255,255,255,255,255,255,255,255,255,255,75,0,0,103,255,167,108,
  183,255,228,102,70,83,70,202,255,252,51,0,0,0,0,67,255,231,0,0,0,0,0,0,0,0,0,0,1,110,247,255,
  160,0,0,0,0,0,247,255,39,0,0,0,0,0,227,255,255,255,255,251,12,240,252,51,0,79,255,195,0,0,35,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,35,0,0,49,227,237,255,155,0,0,0,237,255,35,171,255,91,0,
  0,0,2,56,171,255,255,255,92,91,5,0,211,255,55,0,56,103,0,0,0,0,0,129,255,175,0,0,0,0,0,0,
  11,0,0,0,0,0,48,219,34,0,0,0,0,0,247,255,39,0,0,0,0,0,227,255,3,0,235,251,0,140,255,206,
  2,79,255,195,0,0,35,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,35,0,0,0,0,87,255,155,0,0,
  46,255,242,1,171,255,91,0,0,0,117,255,255,255,248,186,43,196,199,199,246,255,212,199,199,56,0,0,0,0,0,197,
  255,255,255,255,255,255,255,255,255,161,9,0,0,0,0,6,0,0,99,255,255,255,255,255,255,255,255,107,0,0,227,255,
  3,0,235,251,0,18,240,255,92,79,255,195,0,0,0,0,0,55,255,235,0,0,185,255,117,0,0,0,0,0,0,0,
  0,0,0,87,255,155,0,0,170,255,162,0,171,255,91,61,141,29,63,225,202,255,143,0,0,251,255,255,255,255,255,255,
  255,71,0,0,0,0,16,223,227,227,227,227,227,227,247,255,255,146,0,0,0,0,0,23,184,20,95,243,243,243,255,255,
  245,243,243,102,0,0,227,255,3,0,235,251,0,0,135,255,214,80,255,195,0,0,0,0,0,55,255,235,0,0,66,255,
  242,25,0,0,0,0,0,0,0,0,0,87,255,155,11,148,255,251,51,0,169,255,98,95,255,116,1,0,103,255,143,0,
  0,0,0,0,211,255,55,0,0,0,0,0,0,0,0,0,0,0,0,0,0,69,247,255,161,1,0,0,0,0,0,163,
  255,147,0,0,0,0,247,255,39,0,0,0,0,0,227,255,3,0,235,251,0,0,25,207,45,79,255,195,0,0,0,0,
  0,55,255,235,0,0,0,195,255,206,15,0,0,0,0,0,0,0,0,87,255,155,173,255,255,105,0,0,146,255,255,255,
  255,65,0,0,103,255,143,0,172,203,203,203,247,255,215,203,203,203,70,0,0,0,0,16,178,117,41,0,65,246,255,171,
  3,0,0,0,0,0,64,255,246,29,0,0,0,0,247,255,39,0,0,0,0,0,227,255,255,255,255,251,0,0,0,2,
  0,79,255,195,0,0,0,0,0,55,255,235,0,0,0,39,240,255,201,36,0,0,0,0,0,0,0,102,255,230,114,203,
  69,0,0,0,40,192,222,220,155,1,0,0,103,255,143,0,215,255,255,255,255,255,255,255,255,255,87,0,0,0,0,141,
  255,255,255,222,245,255,179,5,0,0,0,0,0,12,222,255,129,0,0,0,0,0,247,255,39,0,0,0,0,0,227,255,
  212,211,211,208,0,0,0,0,0,79,255,195,0,0,0,0,0,62,255,241,101,160,219,155,79,250,255,245,125,25,0,0,
  0,0,95,247,255,255,255,192,95,31,15,3,8,18,31,55,83,46,0,0,111,255,140,0,0,0,0,0,211,255,55,0,
  0,0,0,0,0,0,0,1,61,150,234,255,255,255,195,74,1,0,0,0,0,155,255,229,11,146,239,239,239,239,255,255,
  242,239,239,239,119,0,227,255,3,0,0,0,0,0,8,5,0,97,255,193,0,0,0,0,0,155,255,255,255,255,255,179,
  0,64,236,255,255,252,62,0,0,59,255,255,145,60,186,255,255,255,255,255,255,255,255,255,255,58,5,239,255,255,114,0,
  0,0,0,0,211,255,55,0,0,0,0,0,0,0,0,0,0,0,4,72,179,254,255,255,75,0,0,0,0,106,253,94,
  0,155,255,255,255,255,255,255,255,255,255,255,127,0,110,123,1,0,0,0,0,0,114,255,255,255,255,163,0,0,0,0,
  0,197,255,255,213,144,77,14,0,0,30,155,249,167,0,0,0,0,160,134,0,0,0,58,146,192,210,225,223,219,213,204,
  190,7,0,158,218,161,13,0,0,0,0,0,192,231,50,0,0,0,0,0,0,0,0,0,0,0,0,0,0,38,165,177,
  0,0,0,0,0,0,66,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,27,251,
  248,230,173,23,0,0,0,0,0,76,114,30,0,0,0,0,0,0,0,0,27,21,0,0,0,0,6,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_choose = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 104, .h = 21 }, .data_size = sizeof(bitmap_choose), .data = bitmap_choose };
static const uint8_t bitmap_running[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,165,132,31,0,0,0,0,0,0,0,0,0,0,0,0,0,0,96,224,146,0,0,0,0,0,0,0,0,
  0,0,124,103,8,0,0,0,0,95,218,121,0,0,0,0,0,0,0,0,173,251,251,251,251,251,251,251,251,251,251,251,
  251,251,200,0,0,0,0,0,0,19,254,255,52,0,0,0,0,0,0,0,0,0,0,0,0,0,0,147,255,151,0,0,
  0,0,0,0,0,0,0,50,252,255,227,89,0,0,0,71,255,245,19,0,0,0,0,0,0,0,175,255,255,255,255,255,
  255,255,255,255,255,255,255,255,203,0,0,0,0,0,0,85,255,234,1,0,0,0,0,0,0,0,0,0,0,191,255,255,
  255,255,255,255,255,255,255,255,255,203,0,0,0,0,42,183,255,112,0,0,0,0,204,216,58,0,0,0,0,0,0,0,
  0,0,0,0,0,0,15,255,255,23,0,0,0,0,0,0,19,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  23,0,0,185,247,247,249,255,255,247,247,247,247,247,247,197,0,0,0,0,0,0,71,19,239,239,239,239,248,240,239,239,
  239,239,7,0,0,0,0,0,0,0,0,0,15,255,255,23,0,0,0,0,0,0,19,247,247,247,251,255,255,247,247,247,
  247,247,247,247,247,247,23,0,0,0,0,0,93,255,198,0,0,0,0,0,0,0,0,0,0,8,0,0,0,19,255,255,
  255,255,255,255,255,255,255,255,7,0,0,0,0,6,39,38,0,0,15,255,255,23,0,0,0,0,0,0,0,0,0,3,
  193,255,148,0,0,6,99,99,0,0,0,0,0,38,243,243,243,243,250,255,251,243,243,243,243,243,243,243,243,3,0,178,
  174,31,0,0,0,0,0,0,247,255,39,0,0,0,0,0,0,0,0,39,255,247,0,0,15,255,255,23,0,0,0,0,
  0,0,0,0,0,129,255,223,12,0,0,15,255,255,0,0,0,0,0,39,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,3,51,255,255,240,85,0,0,0,0,0,247,255,39,0,0,0,0,0,0,0,0,39,255,247,0,0,15,255,
  255,252,251,251,251,236,0,0,0,0,81,253,255,66,0,0,0,15,255,255,0,0,0,0,0,0,0,0,0,67,255,231,
  0,0,0,0,0,0,0,0,0,0,1,110,247,255,160,0,0,0,0,0,247,255,39,0,0,0,0,0,0,0,0,39,
  255,247,0,0,15,255,255,255,255,255,255,239,0,0,0,113,253,255,243,0,118,223,223,225,255,255,223,223,223,87,0,0,
  0,0,0,129,255,175,0,0,0,0,0,0,11,0,0,0,0,0,48,219,34,0,0,0,0,0,247,255,39,0,0,0,
  0,0,0,0,0,39,255,247,0,0,15,255,255,23,0,0,0,0,0,0,100,255,255,255,243,0,135,255,255,255,255,255,
  255,255,255,99,0,0,0,0,0,197,255,255,255,255,255,255,255,255,255,161,9,0,0,0,0,6,0,0,99,255,255,255,
  255,255,255,255,255,107,0,0,0,0,0,39,255,247,0,0,15,255,255,23,0,0,0,0,0,0,26,248,173,255,243,0,
  0,0,0,15,255,255,0,0,0,0,0,0,0,0,16,223,227,227,227,227,227,227,247,255,255,146,0,0,0,0,0,23,
  184,20,95,243,243,243,255,255,245,243,243,102,0,0,0,0,0,39,255,247,0,0,15,255,255,23,0,0,0,0,0,0,
  0,59,24,255,243,0,0,0,0,15,255,255,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,69,247,255,161,1,
  0,0,0,0,0,163,255,147,0,0,0,0,247,255,39,0,0,0,0,0,0,0,0,39,255,247,0,0,15,255,255,23,
  0,0,0,0,0,0,0,0,23,255,243,0,0,0,0,15,255,255,0,0,0,0,0,0,0,0,0,16,178,117,41,0,
  65,246,255,171,3,0,0,0,0,0,64,255,246,29,0,0,0,0,247,255,39,0,0,0,0,0,0,0,0,39,255,247,
  0,0,15,255,255,23,0,0,0,0,0,0,0,0,23,255,243,0,0,0,0,15,255,255,0,0,0,0,0,0,0,0,
  0,141,255,255,255,222,245,255,179,5,0,0,0,0,0,12,222,255,129,0,0,0,0,0,247,255,39,0,0,0,0,0,
  0,66,251,252,255,255,251,251,252,255,255,252,251,251,251,251,251,70,0,0,23,255,243,38,223,223,223,225,255,255,223,223,
  223,223,6,0,0,0,0,1,61,150,234,255,255,255,195,74,1,0,0,0,0,155,255,229,11,146,239,239,239,239,255,255,
  242,239,239,239,119,0,0,67,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,71,0,0,23,255,243,43,255,255,
  255,255,255,255,255,255,255,255,7,0,0,0,0,0,0,0,4,72,179,254,255,255,75,0,0,0,0,106,253,94,0,155,
  255,255,255,255,255,255,255,255,255,255,127,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  23,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,38,165,177,0,0,0,0,
  0,0,66,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_running = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 70, .h = 21 }, .data_size = sizeof(bitmap_running), .data = bitmap_running };
static const uint8_t bitmap_paused[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,146,
  197,82,0,0,0,0,6,35,69,122,179,79,0,0,0,0,49,188,89,0,0,0,72,225,160,0,0,0,0,0,0,0,
  0,119,255,255,255,255,255,255,255,255,255,255,255,255,51,0,0,43,255,255,255,255,255,255,255,219,112,254,255,255,255,250,
  171,0,0,0,0,159,255,204,167,167,167,184,255,251,168,167,167,167,44,0,0,0,119,255,255,255,255,255,255,255,255,255,
  255,255,255,51,0,0,22,134,246,255,150,143,138,131,113,119,255,155,80,49,8,0,0,0,0,21,248,253,142,255,255,255,
  255,255,255,255,255,255,255,67,0,0,0,3,7,7,7,7,7,7,7,7,7,7,236,255,51,0,0,0,131,255,140,75,
  255,139,0,0,120,255,83,0,0,0,0,0,0,0,126,255,179,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,106,135,44,0,0,0,0,0,0,0,235,255,51,0,0,19,252,255,255,255,255,255,255,235,134,255,255,255,255,255,255,
  67,0,28,242,255,78,0,103,255,255,255,255,255,255,255,255,27,0,0,0,0,0,199,255,83,0,0,0,0,0,0,0,
  235,255,51,0,0,0,160,162,151,182,255,208,151,140,155,255,177,185,255,212,155,41,3,183,255,255,43,0,103,255,168,95,
  95,95,95,235,255,27,0,0,0,0,0,199,255,83,0,0,0,0,0,0,0,235,255,51,0,0,14,102,118,135,181,255,
  184,114,91,192,255,19,75,255,143,0,0,119,255,255,255,43,0,103,255,255,255,255,255,255,255,255,27,0,0,0,0,0,
  199,255,255,255,255,255,255,255,255,255,255,255,51,0,0,25,255,255,254,242,255,255,254,183,251,224,0,75,255,143,0,0,
  55,255,245,255,43,0,40,99,99,99,99,99,99,99,99,10,0,0,0,0,0,199,255,255,255,255,255,255,255,255,255,255,
  255,51,0,0,2,54,28,4,75,255,151,6,129,255,124,0,75,255,143,0,0,0,142,173,255,43,125,151,151,151,151,151,
  151,151,151,151,151,61,0,0,0,0,199,255,86,3,3,3,3,3,3,3,199,215,43,0,0,0,0,0,0,0,0,0,
  0,4,125,14,0,49,167,94,0,0,0,0,171,255,43,211,255,255,255,255,255,255,255,255,255,255,103,0,0,0,0,199,
  255,83,0,0,0,0,0,0,0,0,0,0,0,0,0,0,67,255,255,255,255,255,255,255,255,255,255,255,83,0,0,0,
  0,171,255,43,211,235,0,0,0,0,0,0,0,103,255,103,0,0,0,0,199,255,83,0,0,0,0,0,0,0,0,0,
  158,140,28,0,0,67,255,216,135,135,135,135,135,135,135,220,255,83,0,0,0,0,171,255,43,132,167,255,255,255,255,255,
  255,255,218,159,64,0,0,0,0,199,255,84,0,0,0,0,0,0,0,0,0,220,255,73,0,0,67,255,202,91,91,91,
  91,91,91,91,207,255,83,0,0,0,0,171,255,43,0,13,175,175,185,255,249,175,175,107,0,0,0,0,0,0,176,255,
  144,12,0,0,0,0,0,0,10,98,255,255,25,0,0,67,255,255,255,255,255,255,255,255,255,255,255,83,0,0,0,0,
  171,255,43,0,0,0,0,31,255,235,0,0,0,0,0,0,0,0,0,116,255,255,255,255,255,255,255,255,255,255,255,255,
  175,0,0,0,67,255,171,0,0,0,0,0,0,0,179,255,83,0,0,0,0,171,255,43,0,0,1,0,43,255,235,0,
  0,0,0,0,0,0,0,0,4,136,225,250,255,255,255,255,255,255,254,233,160,23,0,0,0,67,255,255,255,255,255,255,
  255,255,255,255,255,83,0,0,0,0,171,255,43,0,0,96,255,255,255,203,0,0,0,0,0,0,0,0,0,0,0,0,
  0,9,11,11,11,11,11,4,0,0,0,0,0,0,67,255,216,135,135,135,135,135,135,135,220,255,83,0,0,0,0,142,
  211,36,0,0,16,193,187,152,38,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,2,7,5,0,0,0,0,0,0,0,2,3,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_paused = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 53, .h = 21 }, .data_size = sizeof(bitmap_paused), .data = bitmap_paused };
static const uint8_t bitmap_confirm[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,7,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,170,166,2,0,0,0,0,0,0,0,0,0,0,0,58,210,178,0,0,
  0,0,0,0,0,0,0,5,17,29,42,54,67,88,114,142,179,211,24,0,0,0,22,67,67,67,67,67,67,67,67,67,
  67,67,67,27,0,0,0,26,185,79,0,0,0,0,0,0,0,0,97,133,0,0,0,81,128,1,0,0,0,0,70,236,
  182,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,10,225,203,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,67,255,255,255,255,255,91,55,255,231,139,139,139,34,0,0,0,0,0,0,0,0,28,253,252,
  28,0,0,0,0,0,0,0,0,216,255,255,255,255,255,255,255,255,252,224,104,0,0,0,83,255,255,255,255,255,255,255,
  255,255,255,255,255,103,0,0,0,107,255,220,255,255,255,255,255,110,47,27,183,251,0,0,7,217,255,172,6,0,0,0,
  75,255,195,0,0,0,0,0,171,179,179,179,179,104,0,0,0,0,11,255,231,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,49,187,229,255,199,187,67,177,255,255,255,255,255,178,0,0,0,223,255,255,255,255,255,
  255,255,255,255,255,255,255,223,0,0,0,80,116,109,102,103,255,234,46,24,3,0,0,0,0,0,83,255,131,0,179,255,
  11,31,255,159,0,131,255,103,0,0,0,189,255,101,181,255,214,155,155,81,255,147,183,251,0,0,0,23,205,255,132,0,
  0,0,75,255,195,0,0,0,0,0,243,255,255,255,255,147,0,0,0,0,11,255,231,0,0,0,36,160,220,239,188,55,
  0,0,0,0,0,0,0,0,0,0,0,0,0,199,248,8,0,116,255,164,0,11,226,245,33,0,0,0,223,255,212,211,
  211,211,211,211,211,211,211,216,255,223,0,43,255,255,255,255,255,255,255,255,255,255,255,255,255,255,51,0,83,255,255,255,
  255,255,255,255,255,255,255,255,255,103,0,0,20,252,218,0,130,255,70,105,57,15,255,147,183,251,0,0,0,0,19,160,
  12,0,0,0,75,255,195,0,0,0,0,0,243,215,0,55,255,147,192,227,227,227,229,255,253,227,121,51,240,255,248,255,
  255,240,29,0,0,0,0,0,0,0,0,0,0,0,14,252,190,0,81,254,255,179,155,191,255,220,155,155,0,0,223,255,
  3,0,0,0,0,0,0,0,0,23,255,223,0,22,131,131,131,131,131,137,255,242,131,131,131,131,131,131,26,0,24,75,
  75,75,75,97,255,225,75,75,75,75,75,30,0,0,127,255,152,6,228,206,15,203,215,21,255,147,183,251,0,0,0,0,
  0,0,0,0,0,0,75,255,195,0,0,0,0,0,243,215,0,55,255,147,215,255,255,255,255,255,255,255,135,4,165,105,
  6,44,248,255,103,0,0,0,0,0,0,0,0,0,0,0,80,255,124,0,40,239,255,255,255,255,255,255,255,255,0,0,
  223,255,94,207,207,207,207,207,207,207,207,108,255,223,0,0,0,35,63,63,63,72,255,234,63,63,63,63,41,0,0,0,
  247,255,255,255,255,255,255,255,255,255,255,255,255,195,0,19,238,255,147,134,255,248,255,255,255,116,255,147,183,251,0,92,
  227,227,227,203,35,255,255,255,255,255,255,255,255,255,119,0,243,215,0,55,255,147,0,0,0,0,11,255,231,0,0,0,
  0,0,0,0,210,255,109,0,0,0,0,0,0,0,0,0,0,0,191,255,255,255,255,23,255,191,0,235,191,0,203,255,
  0,0,0,0,111,255,255,255,255,255,255,255,255,103,0,0,0,0,0,143,255,255,255,255,255,255,255,255,255,255,167,0,
  0,0,100,103,103,103,103,153,255,179,103,103,103,103,103,79,0,150,255,255,147,109,253,210,156,104,211,210,255,147,183,251,
  0,103,255,255,255,227,35,255,255,255,255,255,255,255,255,255,119,0,243,242,171,190,255,147,0,73,14,0,11,255,231,0,
  0,0,0,0,0,56,255,252,35,0,0,0,0,0,0,0,0,0,0,64,255,255,200,223,255,3,255,220,115,245,220,115,
  227,255,0,0,0,0,16,1,0,3,255,251,0,0,0,0,0,0,0,0,0,143,255,104,35,46,255,231,35,35,101,255,
  167,0,0,0,0,79,255,255,255,255,255,255,255,255,255,255,71,0,0,112,254,255,147,16,20,84,135,21,51,29,255,147,
  183,251,0,0,0,15,255,227,0,3,3,3,78,255,196,3,3,3,1,0,243,255,255,255,255,147,106,255,161,0,11,255,
  231,0,0,0,0,0,33,234,255,108,0,0,0,0,0,0,0,0,0,0,0,138,255,255,79,151,255,4,255,255,255,255,
  255,255,255,255,0,0,0,0,233,249,23,3,255,251,0,0,0,0,0,0,0,0,0,143,255,255,255,255,255,255,255,255,
  255,255,167,0,0,0,0,79,255,146,43,43,43,43,43,43,173,255,71,0,0,18,140,255,147,0,0,159,255,39,0,15,
  255,147,183,251,0,0,0,15,255,227,0,0,0,0,75,255,195,0,0,0,0,0,243,215,0,55,255,147,10,223,255,81,
  11,255,231,0,0,0,0,1,198,255,146,0,0,0,0,0,0,0,0,0,0,0,0,67,253,255,79,151,255,20,255,186,
  0,235,191,0,203,255,0,0,0,31,255,243,0,3,255,255,199,199,199,199,78,0,0,0,0,143,255,123,63,72,255,234,
  63,63,120,255,167,0,0,0,0,79,255,251,247,247,247,247,247,247,252,255,71,0,0,0,43,255,147,155,255,255,255,255,
  255,111,255,147,183,251,0,0,0,15,255,227,0,0,0,0,75,255,195,0,0,0,0,0,243,215,0,55,255,147,0,76,
  255,230,28,255,231,0,0,0,0,44,255,254,15,0,0,0,0,0,0,0,0,0,0,0,0,12,145,255,79,151,255,40,
  255,226,155,248,230,155,235,255,0,0,0,84,255,242,15,3,255,255,255,255,255,255,99,0,0,0,0,143,255,255,255,255,
  255,255,255,255,255,255,167,0,0,0,0,79,255,156,63,63,63,63,63,63,180,255,71,0,0,0,43,255,147,90,147,215,
  255,164,147,71,255,147,183,251,0,0,0,15,255,227,4,58,0,0,75,255,195,0,0,0,0,0,243,215,0,55,255,147,
  0,0,182,143,25,255,231,0,0,0,0,27,123,110,0,0,0,0,0,0,0,0,0,0,0,0,0,0,71,255,79,151,
  255,61,255,255,255,255,255,255,255,255,0,0,0,137,255,255,128,3,255,251,0,0,0,0,0,0,0,0,10,115,115,115,
  115,122,255,240,115,115,115,115,115,30,0,0,0,79,255,216,179,179,179,179,179,179,226,255,71,0,0,0,43,255,147,0,
  0,159,255,39,0,19,171,99,183,251,0,0,0,15,255,237,192,207,0,0,75,255,195,0,0,0,0,0,243,255,255,255,
  255,147,0,0,2,0,11,255,231,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,71,255,
  195,220,255,116,255,92,0,235,191,0,203,255,0,0,5,223,255,253,248,84,255,251,0,0,0,0,0,0,0,0,23,255,
  255,255,255,255,255,255,255,255,255,255,255,67,0,0,0,79,255,198,143,143,143,143,143,143,212,255,71,0,0,0,43,255,
  147,18,59,192,255,204,236,149,0,0,183,251,0,0,0,34,255,255,255,214,7,0,75,255,195,0,0,0,0,0,243,244,
  183,183,183,106,0,0,0,0,11,255,231,0,0,0,0,49,220,177,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  71,255,255,255,255,206,255,24,0,235,192,0,209,255,0,0,106,255,206,102,255,252,255,252,22,6,0,0,1,3,3,0,
  0,0,0,0,0,11,255,227,0,0,0,0,0,0,0,0,0,79,255,179,107,107,107,107,107,107,198,255,71,0,0,0,
  43,255,149,246,255,255,255,240,191,95,0,0,198,249,0,0,0,144,255,255,175,13,0,0,75,255,195,0,0,0,0,0,
  243,215,0,0,0,0,0,2,9,2,30,255,228,0,0,0,0,126,255,255,30,0,0,0,0,0,0,0,0,0,0,0,
  0,0,71,255,79,0,90,255,178,0,0,235,195,238,255,229,0,62,249,255,81,0,125,250,255,255,255,255,255,255,255,255,
  63,67,255,255,255,255,255,255,255,255,255,255,255,255,255,255,79,47,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  63,0,43,255,147,148,134,86,36,1,0,2,221,247,255,211,0,0,0,159,254,129,1,0,0,0,75,255,195,0,0,0,
  0,0,110,97,0,0,0,0,0,10,244,255,255,255,196,0,0,0,0,35,181,139,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,16,59,18,0,5,142,43,0,0,11,8,121,146,53,0,20,186,140,0,0,0,40,132,193,218,232,235,235,
  235,216,0,36,135,135,135,135,135,135,135,135,135,135,135,135,135,135,42,17,91,91,91,91,91,91,91,91,91,91,91,91,
  91,91,22,0,38,223,129,0,0,0,0,0,0,0,96,160,131,35,0,0,0,41,96,0,0,0,0,0,73,247,189,0,
  0,0,0,0,0,0,0,0,0,0,0,0,151,222,211,165,33,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,1,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_confirm = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 130, .h = 20 }, .data_size = sizeof(bitmap_confirm), .data = bitmap_confirm };
static const uint8_t bitmap_cancel[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,143,46,0,0,5,51,0,7,
  243,243,7,0,86,21,0,0,0,63,255,255,255,255,255,255,255,139,0,0,0,0,0,4,0,0,0,120,255,252,129,10,
  221,247,33,7,255,255,7,30,253,247,23,0,0,52,225,255,240,211,231,255,236,203,255,255,255,255,255,255,223,6,0,9,
  139,254,255,65,149,255,164,7,255,255,7,132,255,173,0,0,0,0,79,255,163,0,115,255,139,81,251,255,237,235,237,255,
  234,0,0,0,0,85,141,0,29,253,249,25,255,255,20,239,254,49,0,0,0,0,79,255,230,183,216,255,139,0,165,255,
  41,0,42,255,200,0,0,0,0,0,0,0,0,129,56,7,255,255,8,57,107,0,0,0,0,0,79,255,255,255,255,255,
  139,0,112,255,94,0,93,255,159,0,4,183,132,13,0,0,143,223,223,224,255,255,224,223,223,118,0,0,0,0,79,255,
  163,0,115,255,139,0,59,255,147,0,145,255,104,0,62,244,255,225,62,0,163,255,255,255,255,255,255,255,255,135,0,0,
  0,0,79,255,163,0,115,255,139,0,10,252,217,0,216,255,49,0,0,29,186,255,89,0,163,255,91,0,0,0,0,115,
  255,135,0,0,0,0,79,255,230,183,216,255,139,0,0,196,255,86,255,229,1,0,0,0,3,81,0,0,163,255,207,179,
  179,179,179,214,255,135,0,0,0,0,79,255,255,255,255,255,139,0,0,108,255,232,255,151,0,0,0,0,0,26,23,0,
  163,255,255,255,255,255,255,255,255,135,0,0,0,0,79,255,163,0,115,255,139,0,0,22,252,255,255,54,0,0,0,0,
  0,148,224,34,163,255,91,0,0,0,0,115,255,135,0,0,0,0,79,255,163,6,134,255,181,103,0,0,192,255,202,0,
  0,0,0,0,23,247,250,23,163,255,207,179,179,179,179,214,255,135,0,0,0,39,170,255,247,252,255,255,255,235,0,43,
  246,255,241,33,0,0,0,0,138,255,167,0,163,255,255,255,255,255,255,255,255,135,0,0,0,68,255,255,255,255,251,255,
  196,87,10,211,255,249,255,200,8,0,0,21,244,255,61,0,163,255,91,0,0,0,0,115,255,135,0,0,0,17,164,119,
  73,27,116,255,139,24,201,255,217,43,233,255,199,22,0,139,255,205,0,0,163,255,91,0,0,8,2,136,255,133,0,0,
  0,0,0,0,0,0,115,255,139,171,255,231,38,0,63,244,252,76,1,213,255,90,0,0,163,255,91,0,0,146,255,255,
  255,101,0,0,0,0,0,0,0,0,108,239,131,26,186,30,0,0,0,54,111,0,0,16,146,4,0,0,146,227,81,0,
  0,62,219,205,140,6,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_cancel = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 36, .h = 19 }, .data_size = sizeof(bitmap_cancel), .data = bitmap_cancel };
static const uint8_t bitmap_reset[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,3,14,26,38,50,61,77,100,124,154,190,193,4,0,0,0,20,91,91,91,91,91,91,91,91,
  91,91,91,91,91,28,0,0,0,0,0,184,255,255,255,255,255,255,255,255,255,254,229,75,0,0,0,55,255,255,255,255,
  255,255,255,255,255,255,255,255,255,79,0,0,0,0,0,84,154,143,132,121,200,255,153,56,34,9,0,0,0,0,0,55,
  255,187,0,95,255,123,0,147,255,71,0,191,255,79,0,0,0,18,151,151,151,151,151,151,215,255,197,151,151,151,151,151,
  151,21,0,55,255,255,255,255,255,255,255,255,255,255,255,255,255,79,0,0,0,31,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,35,0,21,99,99,99,99,99,206,255,161,99,99,99,99,99,31,0,0,0,0,0,34,83,83,83,83,
  188,255,159,83,83,83,83,43,0,0,0,108,119,119,119,119,119,216,255,167,119,119,119,119,119,82,0,0,0,0,0,103,
  255,255,255,255,255,255,255,255,255,255,255,131,0,0,0,231,255,255,255,255,255,255,255,255,255,255,255,255,255,175,0,0,
  0,0,0,103,255,171,55,55,177,255,143,55,55,168,255,131,0,0,0,0,9,59,59,59,59,241,255,66,59,59,59,59,
  5,0,0,0,0,0,0,103,255,255,255,255,255,255,255,255,255,255,255,131,0,0,0,0,39,255,255,255,255,255,255,255,
  255,255,255,255,23,0,0,0,0,0,0,103,255,147,0,0,155,255,111,0,0,143,255,131,0,0,0,0,39,255,217,91,
  91,91,91,91,91,91,240,255,23,0,0,0,0,0,0,103,255,255,255,255,255,255,255,255,255,255,255,131,0,0,0,0,
  39,255,236,171,171,171,171,171,171,171,248,255,23,0,0,0,0,0,0,35,87,87,87,87,190,255,161,87,87,87,87,45,
  0,0,0,0,39,255,230,147,147,147,147,147,147,147,245,255,23,0,0,0,0,0,0,247,255,255,255,255,255,255,255,255,
  255,255,255,255,39,0,0,0,39,255,221,107,107,107,107,107,107,107,242,255,23,0,0,0,0,0,0,135,139,139,139,139,
  210,255,190,139,139,139,139,139,21,0,0,0,39,255,255,255,255,255,255,255,255,255,255,255,23,0,0,0,0,0,0,0,
  0,0,0,0,155,255,111,0,0,0,0,0,0,0,0,0,39,255,198,11,11,11,11,11,11,11,233,255,23,0,0,0,
  0,55,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,67,35,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,47,0,0,34,159,159,159,159,159,159,159,159,159,159,159,159,159,159,159,42,15,111,111,111,111,111,111,111,111,111,
  111,111,111,111,111,111,20,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_reset = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 36, .h = 19 }, .data_size = sizeof(bitmap_reset), .data = bitmap_reset };
static const uint8_t bitmap_done[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  164,155,33,0,0,0,0,0,0,0,0,6,99,85,0,0,0,8,127,10,0,0,0,0,0,16,211,211,52,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,93,175,118,0,0,0,0,0,93,106,6,0,0,0,0,0,168,207,
  90,0,0,0,0,0,0,0,0,0,0,0,34,219,219,20,0,0,0,0,0,0,0,0,0,0,0,23,252,252,179,203,
  203,203,203,203,149,60,87,28,255,219,0,0,0,165,255,205,24,0,0,0,0,19,255,255,63,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,143,255,163,0,0,0,0,0,196,255,176,0,0,0,0,0,207,255,111,0,0,0,
  0,0,0,0,0,0,0,0,39,255,255,23,0,0,0,0,0,0,0,0,0,0,0,107,255,188,195,255,255,255,255,255,
  187,175,255,51,255,219,0,0,0,47,231,255,214,22,0,0,0,19,255,255,63,0,0,0,0,0,207,255,255,255,255,255,
  99,0,0,0,0,0,143,255,163,0,0,0,0,38,254,255,84,0,9,15,15,15,210,255,120,15,15,15,3,0,187,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,191,0,0,0,0,0,195,255,100,0,163,255,103,26,57,0,175,255,51,
  255,219,0,0,0,0,36,233,238,40,0,0,0,19,255,255,63,0,0,0,0,0,207,255,243,239,249,255,99,33,35,35,
  35,35,159,255,176,35,16,0,0,149,255,218,2,0,155,255,255,255,255,255,255,255,255,255,51,0,185,251,251,251,251,251,
  252,255,255,252,251,251,251,251,251,188,0,0,0,0,44,254,255,21,15,245,232,13,228,232,13,175,255,51,255,219,0,0,
  0,0,0,50,59,0,0,0,0,19,255,255,63,0,0,0,0,0,207,255,51,0,159,255,99,239,255,255,255,255,255,255,
  255,255,119,0,33,249,255,72,80,87,156,255,255,255,255,255,255,255,255,255,51,0,0,0,0,0,0,0,39,255,255,23,
  0,0,0,0,0,0,0,0,0,0,166,255,255,7,128,255,175,112,210,255,128,175,255,51,255,219,0,0,0,0,0,0,
  0,0,0,0,0,19,255,255,63,0,0,0,0,0,207,255,51,0,159,255,99,239,255,255,255,255,255,255,255,255,119,10,
  196,255,150,18,232,255,117,0,0,0,207,255,111,0,0,0,0,0,0,126,231,231,231,231,235,255,255,234,231,231,231,231,
  159,0,0,0,0,57,254,255,255,28,252,255,255,255,255,255,234,183,255,51,255,219,0,83,255,255,255,255,127,103,255,255,
  255,255,255,255,255,255,255,255,103,0,207,255,51,0,159,255,99,0,0,0,0,0,143,255,163,0,0,143,255,255,248,255,
  255,223,16,11,11,11,210,255,118,11,11,9,0,0,0,139,255,255,255,255,255,255,255,255,255,255,255,255,175,0,0,0,
  0,159,255,255,255,7,196,207,149,97,46,150,231,218,255,51,255,219,0,83,255,255,255,255,127,103,255,255,255,255,255,255,
  255,255,255,255,103,0,207,255,255,255,255,255,99,17,134,69,0,0,143,255,163,0,0,60,255,249,247,255,251,59,31,255,
  255,255,255,255,255,255,255,195,0,0,0,139,255,139,0,0,39,255,255,23,0,0,131,255,175,0,0,0,0,66,251,251,
  255,7,9,0,168,203,35,23,9,175,255,51,255,219,0,13,39,39,188,255,127,27,67,67,67,82,255,255,114,67,67,67,
  27,0,207,255,233,227,245,255,99,123,255,230,19,0,143,255,163,0,0,2,40,50,243,255,97,0,31,255,255,255,255,255,
  255,255,255,195,0,0,0,139,255,139,0,0,39,255,255,23,0,0,131,255,175,0,0,0,0,1,108,239,255,7,0,0,
  211,255,43,0,0,175,255,51,255,219,0,0,0,0,175,255,127,0,0,0,0,19,255,255,63,0,0,0,0,0,207,255,
  51,0,159,255,99,5,209,255,172,0,143,255,163,0,0,0,46,233,255,171,80,115,43,0,0,0,0,0,0,0,0,0,
  0,0,0,139,255,139,0,0,39,255,255,23,0,0,131,255,175,0,0,0,0,0,0,239,255,23,255,255,255,255,255,255,
  171,175,255,51,255,219,0,0,0,0,175,255,127,0,0,0,0,19,255,255,63,0,0,0,0,0,207,255,51,0,159,255,
  99,0,51,253,255,87,143,255,163,0,0,74,241,255,255,255,255,255,91,164,239,239,239,239,239,239,239,108,0,0,0,139,
  255,255,255,255,255,255,255,255,255,255,255,255,175,0,0,0,0,0,0,239,255,20,195,195,245,255,206,195,131,175,255,51,
  255,219,0,0,0,0,175,255,127,0,2,0,0,19,255,255,63,0,0,0,0,0,207,255,51,0,159,255,99,0,0,151,
  198,53,143,255,163,0,0,51,255,255,255,221,166,112,29,175,255,255,255,255,255,255,255,115,0,0,0,129,235,235,235,243,
  255,255,255,255,244,235,235,235,162,0,0,0,0,0,0,239,255,7,0,0,211,255,43,0,0,175,255,51,255,219,0,0,
  0,0,175,255,129,122,125,0,0,19,255,255,63,0,0,0,0,0,207,255,240,235,248,255,99,0,0,8,0,0,143,255,
  163,0,0,0,154,87,23,0,0,0,0,175,255,107,0,0,0,195,255,115,0,0,0,0,0,0,50,223,255,255,255,255,
  227,57,0,0,0,0,0,0,0,0,0,239,255,7,0,0,211,255,80,88,118,19,27,19,255,219,0,0,0,0,176,255,
  243,255,210,0,0,19,255,255,63,0,0,0,0,0,207,255,255,255,255,255,99,0,0,0,0,0,143,255,163,0,0,0,
  0,0,0,4,49,104,64,175,255,107,0,0,0,195,255,115,0,0,0,0,0,98,247,255,224,255,255,206,255,250,111,0,
  0,0,0,0,0,0,0,239,255,43,99,144,241,255,255,255,236,0,0,15,255,219,0,0,0,0,222,255,255,249,107,0,
  0,19,255,255,63,0,0,0,0,0,207,255,51,0,0,0,0,0,0,0,0,0,144,255,163,0,0,30,93,143,196,246,
  255,255,130,175,255,107,0,0,0,195,255,115,0,0,0,60,183,255,255,169,49,255,255,30,162,255,255,197,76,1,0,0,
  0,0,0,239,255,123,255,255,255,255,236,183,127,0,0,24,255,216,0,0,0,108,255,255,227,55,0,0,0,19,255,255,
  63,0,0,0,0,0,207,255,51,0,0,0,0,0,3,46,33,28,185,255,155,0,0,114,255,255,255,255,255,228,107,175,
  255,246,239,239,239,252,255,115,0,39,193,255,255,253,128,1,39,255,255,23,0,127,253,255,255,211,47,0,0,0,0,239,
  255,73,184,135,86,35,0,0,0,131,247,251,255,180,0,0,0,58,255,194,22,0,0,0,0,19,255,255,63,0,0,0,
  0,0,81,99,20,0,0,0,0,0,0,216,255,255,255,255,116,0,0,75,240,188,134,80,26,0,0,175,255,255,255,255,
  255,255,255,115,0,8,201,255,184,45,0,0,39,255,255,23,0,0,46,188,255,186,4,0,0,0,0,239,255,7,0,0,
  0,0,0,0,0,38,215,205,159,31,0,0,0,0,118,6,0,0,0,0,0,18,235,235,58,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,128,251,245,216,143,4,0,0,4,1,0,0,0,0,0,0,153,223,94,0,0,0,156,203,92,
  0,0,25,69,0,0,0,0,38,247,247,23,0,0,0,0,76,24,0,0,0,0,0,7,7,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_done = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 92, .h = 21 }, .data_size = sizeof(bitmap_done), .data = bitmap_done };
static const uint8_t bitmap_complete[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,9,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,95,213,196,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,166,223,116,67,222,84,0,0,0,0,0,0,0,0,0,0,0,0,85,255,255,54,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,184,255,135,161,255,255,155,6,0,0,0,0,191,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,175,0,0,0,0,0,0,0,0,0,0,178,255,138,0,104,246,205,12,0,0,0,0,
  191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,175,0,0,15,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,71,0,0,0,191,255,115,19,19,19,19,19,19,19,19,19,19,152,255,175,0,0,15,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,71,0,0,0,191,255,103,0,0,0,0,0,0,0,0,0,0,143,255,175,0,0,15,255,
  255,77,31,31,31,31,146,255,196,31,31,31,31,31,8,0,0,0,191,255,103,195,255,255,255,255,255,255,255,255,155,143,
  255,175,0,0,15,255,255,51,0,0,0,0,101,255,223,0,19,211,157,29,0,0,0,0,0,0,0,192,251,251,251,251,
  251,251,251,251,153,0,0,0,0,0,15,255,255,246,243,243,243,167,70,255,253,8,118,255,238,8,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,20,255,255,255,255,255,255,170,39,255,255,46,222,255,146,0,
  0,0,0,19,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,15,0,33,255,255,39,0,115,255,164,5,248,
  255,158,255,255,46,0,0,0,0,19,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,15,0,47,255,255,17,
  0,120,255,157,0,200,255,253,255,182,0,0,0,0,0,0,11,11,11,11,174,255,142,11,11,244,255,69,11,11,11,11,
  0,0,61,255,250,0,0,132,255,145,0,146,255,255,252,43,0,0,0,0,0,0,0,0,0,0,199,255,106,0,0,243,
  255,59,0,0,0,0,0,0,81,255,228,0,0,172,255,128,0,98,255,255,153,0,90,66,0,0,0,0,0,0,0,17,
  244,255,74,0,0,243,255,59,0,0,65,15,0,0,130,255,204,171,244,255,255,90,31,223,255,255,90,0,124,255,83,0,
  0,0,0,0,0,133,255,237,9,0,0,243,255,59,0,0,155,241,66,0,189,255,152,100,255,246,174,44,222,255,255,255,
  199,0,154,255,76,0,0,0,0,24,159,255,255,135,0,0,0,238,255,83,0,2,198,255,62,35,253,255,88,0,0,0,
  49,231,255,255,162,255,255,120,220,255,31,0,0,30,201,252,255,255,181,8,0,0,0,208,255,255,255,255,255,245,14,90,
  255,243,16,0,0,0,178,255,255,136,0,175,255,255,255,203,0,0,0,0,160,246,184,84,0,0,0,0,0,70,215,246,
  251,251,231,102,0,0,95,142,0,0,0,0,12,201,101,0,0,12,164,242,218,55,0,0,0,0,10,5,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,
};
static const lv_img_dsc_t img_complete = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 38, .h = 22 }, .data_size = sizeof(bitmap_complete), .data = bitmap_complete };
static const uint8_t bitmap_num0[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,4,4,4,3,3,1,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,5,0,0,0,0,0,0,0,0,0,6,
  4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,0,0,38,89,109,
  128,141,124,105,82,25,0,0,5,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,
  0,0,48,95,164,221,243,255,255,255,239,214,149,84,36,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,5,59,193,255,255,255,254,251,249,252,255,255,255,255,167,39,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,87,238,255,255,255,255,255,255,255,255,255,255,255,255,255,216,52,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,0,100,236,255,255,255,254,255,255,255,255,255,255,
  255,254,255,255,255,225,52,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,48,225,255,254,254,255,
  255,255,255,253,253,254,255,255,255,255,253,255,255,195,14,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,
  14,178,255,251,255,255,255,255,253,251,255,255,255,250,254,255,255,255,254,250,255,136,0,1,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,102,255,251,255,255,255,255,254,255,255,255,249,255,255,255,255,255,255,255,255,251,254,53,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,6,220,253,255,255,255,255,255,255,253,235,185,163,193,241,255,255,255,255,
  255,255,255,253,168,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,84,255,255,255,255,255,255,255,255,190,43,9,
  8,10,64,222,255,255,255,255,255,255,255,249,33,0,0,0,0,0,0,0,0,0,0,0,0,0,0,199,255,255,255,255,
  255,255,253,208,36,0,0,0,0,0,60,239,253,255,255,255,255,255,255,140,0,0,0,0,0,0,0,0,0,0,0,0,
  0,40,254,254,255,255,255,255,255,255,83,0,1,4,4,4,0,0,133,255,255,255,255,255,255,253,232,6,0,0,0,0,
  0,0,0,0,0,0,0,1,108,255,255,255,255,255,255,254,208,0,5,1,0,0,0,2,4,26,240,255,255,255,255,255,
  255,255,48,0,0,0,0,0,0,0,0,0,0,0,0,178,254,255,255,255,255,255,255,111,2,0,0,0,0,0,0,1,
  0,176,255,255,255,255,255,255,253,120,0,0,0,0,0,0,0,0,0,0,0,5,239,255,255,255,255,255,255,255,38,0,
  0,0,0,0,0,0,0,0,98,255,255,255,255,255,255,255,189,0,0,0,0,0,0,0,0,0,0,0,58,255,255,255,
  255,255,255,255,221,2,0,0,0,0,0,0,0,0,0,28,255,255,255,255,255,255,255,246,12,0,0,0,0,0,0,0,
  0,0,0,108,255,255,255,255,255,255,255,176,0,0,0,0,0,0,0,0,0,0,1,235,255,255,255,255,255,255,255,49,
  0,0,0,0,0,0,0,0,0,0,144,255,255,255,255,255,255,255,130,1,0,0,0,0,0,0,0,0,0,0,194,255,
  255,255,255,255,255,254,90,0,0,0,0,0,0,0,0,0,0,178,255,255,255,255,255,255,255,90,0,0,0,0,0,0,
  0,0,0,0,1,153,255,255,255,255,255,255,255,123,0,0,0,0,0,0,0,0,0,0,214,255,255,255,255,255,255,255,
  59,0,0,0,0,0,0,0,0,0,0,0,123,255,255,255,255,255,255,255,159,0,0,0,0,0,0,0,0,0,3,248,
  255,255,255,255,255,255,255,35,0,0,0,0,0,0,0,0,0,0,0,100,255,255,255,255,255,255,255,196,0,0,0,0,
  0,0,0,0,0,27,255,255,255,255,255,255,255,255,13,0,0,0,0,0,0,0,0,0,0,0,78,255,255,255,255,255,
  255,255,229,0,0,0,0,0,0,0,0,0,45,255,255,255,255,255,255,255,246,1,0,0,0,0,0,0,0,0,0,0,
  0,56,255,255,255,255,255,255,255,247,0,0,0,0,0,0,0,0,0,54,255,255,255,255,255,255,255,232,0,0,0,0,
  0,0,0,0,0,0,0,0,42,255,255,255,255,255,255,255,253,2,0,0,0,0,0,0,0,0,65,255,255,255,255,255,
  255,255,226,0,0,0,0,0,0,0,0,0,0,0,0,36,255,255,255,255,255,255,255,255,11,0,0,0,0,0,0,0,
  0,75,255,255,255,255,255,255,255,220,0,0,0,0,0,0,0,0,0,0,0,0,29,255,255,255,255,255,255,255,255,21,
  0,0,0,0,0,0,0,0,86,255,255,255,255,255,255,255,213,0,0,0,0,0,0,0,0,0,0,0,0,22,255,255,
  255,255,255,255,255,255,32,0,0,0,0,0,0,0,0,98,255,255,255,255,255,255,255,207,0,0,0,0,0,0,0,0,
  0,0,0,0,15,255,255,255,255,255,255,255,255,44,0,0,0,0,0,0,0,0,100,255,255,255,255,255,255,255,206,0,
  0,0,0,0,0,0,0,0,0,0,0,14,255,255,255,255,255,255,255,255,46,0,0,0,0,0,0,0,0,91,255,255,
  255,255,255,255,255,210,0,0,0,0,0,0,0,0,0,0,0,0,19,255,255,255,255,255,255,255,255,37,0,0,0,0,
  0,0,0,0,80,255,255,255,255,255,255,255,217,0,0,0,0,0,0,0,0,0,0,0,0,26,255,255,255,255,255,255,
  255,255,27,0,0,0,0,0,0,0,0,69,255,255,255,255,255,255,255,223,0,0,0,0,0,0,0,0,0,0,0,0,
  33,255,255,255,255,255,255,255,255,17,0,0,0,0,0,0,0,0,58,255,255,255,255,255,255,255,228,0,0,0,0,0,
  0,0,0,0,0,0,0,38,255,255,255,255,255,255,255,255,6,0,0,0,0,0,0,0,0,50,254,255,255,255,255,255,
  255,239,0,0,0,0,0,0,0,0,0,0,0,0,48,255,255,255,255,255,255,255,251,1,0,0,0,0,0,0,0,0,
  36,255,255,255,255,255,255,255,251,5,0,0,0,0,0,0,0,0,0,0,0,66,255,255,255,255,255,255,255,240,0,0,
  0,0,0,0,0,0,0,15,253,255,255,255,255,255,255,255,23,0,0,0,0,0,0,0,0,0,0,0,88,255,255,255,
  255,255,255,255,216,0,0,0,0,0,0,0,0,0,0,233,255,255,255,255,255,255,255,45,0,0,0,0,0,0,0,0,
  0,0,0,109,255,255,255,255,255,255,255,179,0,0,0,0,0,0,0,0,0,0,197,255,255,255,255,255,255,255,69,0,
  0,0,0,0,0,0,0,0,0,0,132,255,255,255,255,255,255,255,143,0,0,0,0,0,0,0,0,0,0,160,255,255,
  255,255,255,255,255,105,0,0,0,0,0,0,0,0,0,0,1,167,255,255,255,255,255,255,254,107,0,0,0,0,0,0,
  0,0,0,0,129,254,255,255,255,255,255,255,146,1,0,0,0,0,0,0,0,0,0,0,212,255,255,255,255,255,255,255,
  75,0,0,0,0,0,0,0,0,0,0,86,255,255,255,255,255,255,255,193,0,0,0,0,0,0,0,0,0,0,5,246,
  255,255,255,255,255,255,255,35,0,0,0,0,0,0,0,0,0,0,32,253,255,255,255,255,255,255,236,5,0,0,0,0,
  0,0,0,0,0,47,255,255,255,255,255,255,255,230,1,0,0,0,0,0,0,0,0,0,0,0,216,255,255,255,255,255,
  255,255,60,0,0,0,0,0,0,0,0,0,121,255,255,255,255,255,255,255,163,0,0,0,0,0,0,0,0,0,0,0,
  0,151,253,255,255,255,255,255,255,136,0,0,0,0,0,0,0,1,0,199,255,255,255,255,255,255,253,95,0,0,0,0,
  0,0,0,0,0,0,0,1,80,255,255,255,255,255,255,255,224,10,4,2,0,0,0,3,1,46,247,255,255,255,255,255,
  255,255,29,0,0,0,0,0,0,0,0,0,0,0,0,22,242,254,255,255,255,255,255,255,109,0,0,5,4,5,0,0,
  163,255,255,255,255,255,255,254,212,0,0,0,0,0,0,0,0,0,0,0,0,0,0,162,255,255,255,255,255,255,253,229,
  53,0,0,0,0,7,81,250,254,255,255,255,255,255,255,106,1,0,0,0,0,0,0,0,0,0,0,0,0,1,51,254,
  255,255,255,255,255,255,255,215,70,11,10,13,95,240,254,255,255,255,255,255,255,238,15,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,1,193,253,255,255,255,255,255,255,255,241,212,189,219,244,255,255,255,255,255,255,255,254,142,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,70,255,251,255,255,255,255,254,255,255,255,255,255,255,255,255,255,255,255,
  255,252,239,33,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,150,255,250,254,255,255,255,254,251,252,255,
  252,251,254,255,255,255,254,251,255,111,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,24,209,255,255,
  254,255,255,255,255,254,254,254,255,255,255,255,253,255,255,177,1,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,1,0,73,230,255,255,255,254,255,255,255,255,255,255,255,254,255,255,255,215,35,2,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,63,227,255,255,255,255,255,255,255,255,255,255,255,255,255,201,35,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,48,180,255,255,255,254,251,249,252,255,255,255,
  253,154,31,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,42,89,160,219,
  243,255,255,255,238,211,145,79,31,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,2,4,0,0,35,87,109,129,141,124,104,80,22,0,0,5,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,4,6,0,0,0,0,0,0,0,0,0,6,4,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,4,4,4,3,3,1,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num0 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num0), .data = bitmap_num0 };
static const uint8_t bitmap_num1[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,5,5,5,5,5,5,4,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,4,4,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,4,3,0,0,49,
  113,121,121,121,121,121,107,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,2,
  1,0,0,0,21,68,173,255,255,255,255,255,255,251,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,1,3,25,140,249,255,253,253,253,253,253,253,225,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,56,130,213,244,255,255,255,254,254,254,254,254,226,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,32,81,122,163,200,235,255,255,252,253,255,255,255,255,
  255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,118,205,245,255,255,255,250,
  251,255,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  182,255,254,249,250,252,255,255,255,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,176,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,174,254,255,255,255,255,255,255,255,255,255,255,255,255,255,255,227,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,171,249,249,249,249,249,249,249,253,255,255,
  255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,188,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,161,235,235,235,235,235,235,235,250,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,27,39,39,39,39,39,39,39,198,255,255,255,255,255,255,255,227,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,184,255,255,255,255,255,255,
  255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,3,3,3,3,3,
  188,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  1,1,1,1,1,1,1,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,
  255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,
  227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,
  255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,
  255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,
  255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,
  255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,
  255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,227,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,4,4,4,4,4,4,4,4,4,188,255,255,255,255,255,255,
  255,227,4,4,4,4,4,4,4,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  184,255,255,255,255,255,255,255,226,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,21,125,125,
  125,125,125,125,125,125,125,221,255,255,255,255,255,255,255,241,125,125,125,125,125,125,125,125,11,0,0,0,0,0,0,0,
  0,0,0,0,47,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,25,
  0,0,0,0,0,0,0,0,0,0,0,43,254,254,254,254,254,254,254,254,254,255,255,255,255,255,255,255,255,255,254,254,
  254,254,254,254,254,254,23,0,0,0,0,0,0,0,0,0,0,0,43,254,254,254,254,254,254,254,254,254,255,255,255,255,
  255,255,255,255,255,254,254,254,254,254,254,254,254,23,0,0,0,0,0,0,0,0,0,0,0,43,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,23,0,0,0,0,0,0,0,0,0,0,0,
  43,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,23,0,0,0,0,
  0,0,0,0,0,0,0,43,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,
  254,254,23,0,0,0,0,0,0,0,0,0,0,0,43,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,
  253,253,253,253,253,253,253,253,253,23,0,0,0,0,0,0,0,0,0,0,0,47,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,25,0,0,0,0,0,0,0,0,0,0,0,20,121,121,121,
  121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,11,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,1,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
  5,5,5,5,5,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num1 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num1), .data = bitmap_num1 };
static const uint8_t bitmap_num2[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,4,4,4,4,4,3,2,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,5,4,0,0,0,0,0,0,0,0,0,0,5,4,
  1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,0,0,42,74,91,108,125,
  126,113,99,69,25,0,0,2,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,12,
  46,90,164,206,229,250,255,255,255,240,199,142,85,35,0,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,16,108,201,255,255,255,255,253,251,251,253,254,255,255,255,171,52,6,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,2,0,26,181,247,254,255,255,255,255,255,255,255,255,255,255,255,255,252,238,102,0,2,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,5,0,74,198,254,255,255,253,254,254,254,255,255,255,255,255,254,
  253,253,255,255,229,120,0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,75,203,255,255,251,253,255,255,255,
  255,254,255,255,255,255,255,255,255,253,251,255,233,76,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,46,206,255,
  249,253,255,255,255,254,253,252,254,253,252,253,255,255,255,255,255,255,251,255,203,21,0,0,0,0,0,0,0,0,0,0,
  0,0,0,25,192,255,252,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,253,255,125,0,0,0,
  0,0,0,0,0,0,0,0,0,0,161,252,255,255,255,255,255,255,253,255,255,255,245,255,255,255,253,254,255,255,255,255,
  255,255,255,233,11,0,0,0,0,0,0,0,0,0,0,0,0,87,255,251,254,255,255,253,251,255,224,122,75,51,57,91,
  139,255,255,254,255,255,255,255,255,254,255,94,1,0,0,0,0,0,0,0,0,0,0,0,5,130,255,253,254,253,255,255,
  157,78,14,0,0,0,0,25,110,226,255,255,255,255,255,255,255,254,191,0,0,0,0,0,0,0,0,0,0,0,0,0,
  8,172,255,255,255,251,163,22,0,0,5,7,7,2,0,0,108,255,255,255,255,255,255,255,254,244,8,0,0,0,0,0,
  0,0,0,0,0,0,1,1,22,208,255,254,168,5,0,4,2,0,0,0,1,2,4,0,206,255,255,255,255,255,255,255,
  255,52,0,0,0,0,0,0,0,0,0,0,0,0,0,0,44,233,197,16,0,0,0,0,0,0,0,0,0,0,0,90,
  255,255,255,255,255,255,255,255,108,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,73,44,0,0,0,0,0,0,
  0,0,0,0,0,1,10,250,255,255,255,255,255,255,255,137,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,
  0,3,0,0,0,0,0,0,0,0,0,0,0,0,227,255,255,255,255,255,255,255,153,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,1,2,4,0,0,0,0,0,0,0,0,0,0,0,0,2,192,255,255,255,255,255,255,255,172,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,167,255,255,255,
  255,255,255,255,180,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,167,255,255,255,255,255,255,255,164,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,2,191,255,255,255,255,255,255,255,143,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,220,255,255,255,255,255,255,254,125,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,12,244,255,255,255,255,255,255,255,
  89,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,66,255,
  255,255,255,255,255,255,254,36,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,139,255,255,255,255,255,255,255,232,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,213,255,255,255,255,255,255,253,178,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,54,251,255,255,255,255,255,255,255,96,1,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,162,255,255,255,255,255,255,
  254,244,25,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,24,
  243,254,255,255,255,255,255,255,182,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,127,255,255,255,255,255,255,255,255,88,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,3,27,236,255,255,255,255,255,255,253,226,11,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,149,255,255,255,255,255,255,254,255,119,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,47,245,252,255,255,255,255,
  255,254,236,23,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,7,
  171,255,255,255,255,255,255,255,255,140,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,89,255,255,255,255,255,255,255,255,236,25,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,3,28,226,255,255,255,255,255,255,254,255,114,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,164,255,253,255,255,255,255,255,254,213,17,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,94,255,252,255,255,255,255,
  255,253,255,93,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,44,
  231,253,255,255,255,255,255,254,255,181,0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,10,194,255,255,255,255,255,255,255,255,238,36,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,4,0,147,253,255,255,255,255,255,255,252,255,104,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,5,0,96,243,255,254,255,255,255,255,252,255,175,12,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,60,218,255,253,255,255,255,255,
  253,255,217,50,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,30,196,
  255,253,255,255,255,255,254,255,243,94,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,6,170,255,254,255,255,255,255,255,255,254,145,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,4,0,139,250,255,255,255,255,255,255,254,255,192,16,0,2,2,2,2,2,2,2,2,
  2,2,2,1,0,0,0,0,0,0,0,0,0,0,1,5,0,109,240,255,254,255,255,255,255,255,255,234,58,0,3,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,0,80,228,255,252,255,255,255,255,255,
  255,227,75,0,0,0,5,11,17,17,17,17,17,17,17,17,17,14,0,0,0,0,0,0,0,0,0,0,0,51,219,255,
  252,255,255,255,255,255,255,255,196,43,66,83,98,108,118,127,127,127,127,127,127,127,127,127,101,0,0,0,0,0,0,0,
  0,0,0,26,208,255,254,255,255,255,255,255,255,255,255,226,245,255,255,255,255,255,255,255,255,255,255,255,255,255,255,207,
  0,0,0,0,0,0,0,0,0,17,190,255,255,255,255,255,255,255,255,255,255,255,253,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,207,0,0,0,0,0,0,0,0,0,94,255,255,254,255,255,255,255,255,255,255,255,255,255,254,252,
  252,252,253,253,253,253,253,253,253,253,253,253,253,201,0,0,0,0,0,0,0,0,0,129,255,254,255,255,255,255,255,255,
  255,255,255,255,254,254,255,255,255,255,255,255,255,255,255,255,255,255,255,255,203,0,0,0,0,0,0,0,0,0,116,254,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,203,0,0,0,0,
  0,0,0,0,0,119,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,203,0,0,0,0,0,0,0,0,0,117,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,
  250,250,250,250,250,250,250,250,250,199,0,0,0,0,0,0,0,0,0,132,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,226,0,0,0,0,0,0,0,0,0,62,133,133,133,133,133,
  133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,133,106,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,2,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
  5,5,5,5,5,4,0,0,0,0,0,
};
static const lv_img_dsc_t img_num2 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num2), .data = bitmap_num2 };
static const uint8_t bitmap_num3[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,4,4,4,4,4,3,2,1,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,6,5,0,0,0,0,0,0,0,0,0,0,0,6,
  4,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,6,0,0,0,37,82,102,120,138,
  139,128,117,91,54,16,0,0,3,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,0,17,
  60,102,163,214,235,255,255,255,255,252,224,182,139,80,35,0,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,3,30,123,218,255,255,255,255,253,249,249,251,253,255,255,255,253,163,59,9,0,1,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,1,73,209,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,241,104,2,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,146,233,255,255,255,254,254,255,255,255,255,255,255,255,255,
  255,254,255,255,255,239,134,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,11,155,244,255,255,253,254,255,255,255,
  255,255,254,255,255,255,255,255,255,255,253,253,255,239,98,0,0,0,0,0,0,0,0,0,0,0,0,0,4,156,255,255,
  250,254,255,255,255,254,252,250,250,253,250,250,252,255,255,255,255,255,255,251,255,222,23,1,0,0,0,0,0,0,0,0,
  0,0,0,6,203,255,251,255,255,255,255,253,255,255,255,255,255,255,255,255,253,255,255,255,255,255,255,252,255,126,0,0,
  0,0,0,0,0,0,0,0,0,0,0,38,236,255,255,255,255,255,255,255,246,238,230,209,233,240,249,255,255,255,255,255,
  255,255,255,253,237,13,0,0,0,0,0,0,0,0,0,0,0,0,0,103,255,254,255,254,253,255,207,114,39,14,11,18,
  53,146,255,254,255,255,255,255,255,255,255,255,75,0,0,0,0,0,0,0,0,0,0,0,0,0,10,173,255,251,255,252,
  122,38,12,0,0,0,0,0,21,86,254,255,255,255,255,255,255,255,255,147,0,0,0,0,0,0,0,0,0,0,0,0,
  1,0,44,227,255,229,98,14,0,0,2,5,5,4,0,0,0,164,255,255,255,255,255,255,255,254,201,0,0,0,0,0,
  0,0,0,0,0,0,0,0,3,0,107,214,104,0,0,6,3,1,0,0,0,1,4,2,44,254,255,255,255,255,255,255,
  255,231,0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,81,0,5,2,0,0,0,0,0,0,0,0,1,0,
  235,255,255,255,255,255,255,255,248,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,1,0,0,0,0,0,
  0,0,0,0,0,0,0,198,255,255,255,255,255,255,255,255,12,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,1,172,255,255,255,255,255,255,255,247,2,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,2,179,255,255,255,255,255,255,255,217,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,0,221,255,255,255,
  255,255,255,254,191,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  1,0,32,254,255,255,255,255,255,255,255,148,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,1,137,255,255,255,255,255,255,255,254,69,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,1,1,2,2,0,63,243,255,255,255,255,255,255,253,212,3,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,2,7,5,3,0,0,0,0,100,218,255,255,255,255,255,255,251,255,106,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,20,50,99,156,222,255,253,255,
  255,255,253,249,255,180,18,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,19,102,110,121,149,
  180,230,255,255,250,255,255,255,252,255,255,207,50,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,56,255,255,255,255,255,255,249,252,255,255,255,255,255,254,221,71,0,2,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,51,253,253,253,254,254,254,255,255,255,255,255,254,249,185,48,0,1,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,51,254,254,254,255,255,255,255,255,255,255,255,240,87,16,4,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,51,255,255,255,255,255,255,255,255,
  255,255,255,249,138,25,0,0,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,50,251,
  251,251,252,253,254,255,255,255,255,255,255,242,183,113,26,0,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,54,255,255,255,255,255,255,253,253,254,255,255,254,255,255,255,147,27,0,1,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,48,239,240,242,245,250,255,255,255,255,255,255,255,254,251,252,255,150,14,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,15,82,93,103,126,162,201,255,255,255,254,255,255,
  255,255,255,255,253,158,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,4,7,9,14,23,
  32,56,122,231,255,251,255,255,255,255,254,255,247,93,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,15,72,174,255,254,255,255,255,255,253,255,215,12,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,2,2,3,3,5,6,5,0,0,45,204,255,255,255,255,255,255,252,255,79,1,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,6,0,71,250,255,255,255,255,
  255,255,252,179,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  1,0,205,255,255,255,255,255,255,255,243,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,135,255,255,255,255,255,255,255,255,46,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,91,255,255,255,255,255,255,255,255,84,0,0,0,0,0,0,
  0,0,0,0,0,0,3,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,70,255,255,255,255,255,255,255,255,
  106,0,0,0,0,0,0,0,0,0,0,0,1,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,67,255,
  255,255,255,255,255,255,255,118,0,0,0,0,0,0,0,0,0,0,0,0,8,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,88,255,255,255,255,255,255,255,255,113,0,0,0,0,0,0,0,0,0,0,0,0,109,19,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,1,133,255,255,255,255,255,255,255,255,89,0,0,0,0,0,0,0,0,0,0,
  2,52,237,184,10,0,5,1,0,0,0,0,0,0,0,0,1,4,2,213,255,255,255,255,255,255,255,254,67,0,0,0,
  0,0,0,0,0,0,3,0,184,255,255,163,37,0,0,6,4,2,1,1,2,3,5,3,0,112,253,255,255,255,255,255,
  255,255,255,29,0,0,0,0,0,0,0,0,1,0,89,255,251,254,255,169,68,1,0,0,0,0,2,0,0,0,0,60,
  229,255,255,255,255,255,255,255,253,221,3,0,0,0,0,0,0,0,0,0,17,217,252,255,254,251,255,215,100,42,17,6,
  0,0,1,11,26,79,200,255,254,255,255,255,255,255,255,255,145,0,0,0,0,0,0,0,0,0,3,126,255,255,255,255,
  255,253,255,255,219,130,89,58,42,72,108,163,255,255,254,255,255,255,255,255,255,255,254,67,0,0,0,0,0,0,0,0,
  0,44,240,255,255,255,255,255,255,255,255,255,247,243,240,238,242,245,251,255,255,255,255,255,255,255,255,255,253,193,3,0,
  0,0,0,0,0,0,0,0,31,241,255,252,255,255,255,255,254,253,255,255,255,255,255,255,255,255,253,254,255,255,255,255,
  255,254,251,255,63,0,0,0,0,0,0,0,0,0,0,5,92,239,255,250,253,255,255,255,255,254,252,251,250,250,251,251,
  253,255,255,255,255,255,255,252,252,255,144,0,2,0,0,0,0,0,0,0,0,0,0,0,122,231,255,255,252,254,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,253,252,255,255,180,15,2,0,0,0,0,0,0,0,0,0,0,0,4,0,
  116,225,254,255,255,255,254,255,255,255,255,255,255,255,255,255,255,254,255,255,255,247,198,27,0,1,0,0,0,0,0,0,
  0,0,0,0,0,0,0,1,45,191,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,254,149,15,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,25,106,188,255,255,255,255,255,253,250,249,251,253,255,255,255,
  255,175,78,17,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,0,0,8,46,83,140,194,217,236,255,
  255,255,255,252,228,185,142,87,40,0,0,2,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,
  0,0,17,65,85,102,119,136,142,129,117,95,57,18,0,0,1,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,2,5,6,0,0,0,0,0,0,0,0,0,0,0,0,6,4,1,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,3,4,4,4,4,4,3,2,1,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num3 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num3), .data = bitmap_num3 };
static const uint8_t bitmap_num4[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,5,5,5,5,5,5,5,5,5,5,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,88,121,121,121,121,121,121,121,121,121,115,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,14,233,255,255,255,255,255,255,255,255,255,255,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,107,255,253,253,253,253,253,253,253,253,253,241,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,9,221,255,254,254,254,254,254,254,254,254,254,
  242,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,98,255,254,255,255,
  255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  2,9,209,253,255,255,255,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,84,255,255,255,255,255,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,206,255,255,255,255,255,255,255,255,255,255,255,255,243,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,79,254,254,255,255,255,253,255,255,255,255,
  255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,0,195,255,255,255,
  255,255,255,254,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,66,255,254,255,255,255,254,229,230,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,2,185,253,255,255,255,255,255,136,206,255,255,255,255,255,255,243,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,58,252,255,255,255,255,255,254,40,221,255,255,255,255,255,255,243,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,179,255,255,255,255,255,253,197,1,234,
  255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,51,251,253,255,
  255,255,255,255,97,0,243,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,1,0,165,254,255,255,255,255,254,241,21,1,251,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,40,250,255,255,255,255,255,255,163,0,4,255,255,255,255,255,255,255,243,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,159,255,255,255,255,255,255,255,63,0,12,255,255,255,255,255,
  255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,37,242,254,255,255,255,255,252,219,7,
  1,19,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,146,255,255,
  255,255,255,254,255,120,0,0,25,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,27,242,253,255,255,255,255,255,237,27,1,0,28,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,136,255,255,255,255,255,255,255,137,0,0,0,30,255,255,255,255,255,255,255,243,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,23,236,255,255,255,255,255,253,242,28,0,0,0,31,255,255,
  255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,127,255,254,255,255,255,255,255,145,
  0,1,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,18,229,252,
  255,255,255,255,254,241,36,3,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,113,255,255,255,255,255,255,255,154,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,1,11,227,255,255,255,255,255,254,247,36,0,0,0,0,0,31,255,255,255,255,255,255,
  255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,106,255,254,255,255,255,255,255,157,0,1,0,0,0,0,
  31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,2,10,215,254,255,255,255,255,253,248,
  45,0,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,
  254,255,255,255,255,255,170,0,1,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,
  0,0,0,0,5,211,254,255,255,255,255,255,251,49,1,0,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,
  0,0,0,0,0,0,0,0,0,0,1,85,254,255,255,255,255,255,255,177,7,6,6,6,6,6,6,6,36,255,255,255,
  255,255,255,255,243,6,6,6,6,6,1,0,0,0,0,0,0,1,203,255,255,255,255,255,255,238,24,0,0,0,0,0,
  0,0,0,5,255,255,255,255,255,255,255,242,0,0,0,0,0,0,0,0,0,0,0,0,76,255,254,255,255,255,255,255,
  240,104,109,107,107,107,107,107,107,107,125,255,255,255,255,255,255,255,248,107,107,107,107,107,16,0,0,0,0,0,0,174,
  253,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,43,
  0,0,0,0,0,0,195,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,39,0,0,0,0,0,0,196,255,255,255,255,255,255,255,255,254,254,254,254,254,254,254,254,254,254,
  255,255,255,255,255,255,255,255,254,254,254,254,254,39,0,0,0,0,0,0,194,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,39,0,0,0,0,0,0,194,253,253,253,253,
  253,253,253,253,253,253,253,253,253,253,253,253,253,254,255,255,255,255,255,255,255,255,253,253,253,253,253,39,0,0,0,0,
  0,0,197,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,39,0,0,0,0,0,0,196,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,39,0,0,0,0,0,0,149,195,195,195,195,195,195,195,195,195,195,195,195,195,195,195,
  195,195,203,255,255,255,255,255,255,255,253,195,195,195,195,195,30,0,0,0,0,0,0,49,63,63,63,63,63,63,63,63,
  63,63,63,63,63,63,63,63,63,87,255,255,255,255,255,255,255,246,63,63,63,63,63,10,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,18,255,255,255,255,255,255,255,242,0,0,0,0,0,0,0,
  0,0,0,0,0,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,33,255,255,255,255,255,255,255,243,
  2,2,2,2,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,31,255,
  255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,31,255,255,255,255,255,
  255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,31,255,255,255,255,255,255,255,243,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,31,254,254,254,254,254,254,254,242,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,31,253,253,
  253,253,253,253,253,241,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,34,255,255,255,255,255,255,255,255,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,15,121,121,121,121,121,121,121,115,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,5,5,5,5,5,
  5,5,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num4 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num4), .data = bitmap_num4 };
static const uint8_t bitmap_num5[] = {
  0,0,0,0,0,0,0,0,4,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,3,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,111,133,133,133,133,133,133,133,133,133,
  133,133,133,133,133,133,133,133,133,133,133,133,133,73,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,242,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,155,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,226,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,250,136,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,241,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,139,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,252,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,139,0,0,0,0,0,0,0,0,0,0,0,0,0,0,7,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,139,0,0,0,0,0,0,0,0,0,0,0,0,0,0,19,
  255,255,255,255,255,255,255,254,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,138,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,30,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,142,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,41,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,142,0,0,0,0,0,0,0,0,0,0,0,0,0,0,53,255,255,255,255,255,255,255,214,130,130,130,
  130,130,130,130,130,130,130,130,130,130,130,130,71,0,0,0,0,0,0,0,0,0,0,0,0,0,0,64,255,255,255,255,
  255,255,255,166,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,10,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,75,255,255,255,255,255,255,255,140,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,86,255,255,255,255,255,255,255,125,2,2,2,2,2,2,2,2,2,2,2,2,2,2,
  2,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,97,255,255,255,255,255,255,255,106,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,109,255,255,255,255,255,255,255,89,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,120,255,
  255,255,255,255,255,255,72,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,131,255,255,255,255,255,255,255,54,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,142,255,255,255,255,255,255,255,37,0,1,1,0,0,1,1,1,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,154,255,255,255,255,255,255,255,19,1,1,2,1,
  1,2,2,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,165,255,255,255,255,255,
  255,254,5,0,0,0,0,0,0,0,0,0,1,6,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,176,255,255,255,255,255,255,236,1,67,122,143,158,162,153,139,104,61,8,0,0,4,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,237,125,195,254,255,255,255,255,255,235,188,130,63,9,0,2,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,198,255,255,255,255,255,255,255,255,255,253,249,249,249,248,250,255,
  255,255,220,105,17,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,210,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,253,150,7,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,221,255,255,
  255,255,255,255,255,254,254,255,255,255,255,255,255,255,254,254,255,255,245,164,0,3,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,228,253,255,255,255,255,254,251,249,248,248,248,249,252,255,255,255,255,255,254,252,255,253,104,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,255,255,252,255,255,252,255,255,255,255,255,255,255,255,252,254,255,255,255,255,255,
  252,255,225,31,1,0,0,0,0,0,0,0,0,0,0,0,0,0,204,250,255,255,255,255,255,238,225,219,216,219,228,245,
  255,255,255,255,255,255,255,255,254,255,139,0,0,0,0,0,0,0,0,0,0,0,0,0,0,25,173,255,255,255,255,216,
  115,50,18,5,21,63,146,251,255,255,255,255,255,255,255,255,255,234,12,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,23,115,252,250,122,33,11,0,0,0,0,1,18,86,233,254,255,255,255,255,255,255,255,255,96,0,0,0,0,0,0,
  0,0,0,0,0,0,0,1,0,13,93,90,17,0,0,0,2,4,2,0,0,0,79,248,253,255,255,255,255,255,255,255,
  170,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,0,0,0,6,3,1,1,0,1,2,4,0,0,165,255,
  255,255,255,255,255,255,254,224,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,5,5,2,0,0,0,0,0,
  0,0,0,1,5,47,246,255,255,255,255,255,255,255,255,25,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,181,255,255,255,255,255,255,255,255,73,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,115,255,255,255,255,255,255,255,255,94,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,69,255,255,255,255,
  255,255,255,255,109,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,44,255,255,255,255,255,255,255,255,129,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,35,255,255,255,255,255,255,255,255,137,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,40,255,255,255,255,255,255,255,255,121,0,0,0,0,0,0,
  0,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,58,255,255,255,255,255,255,255,255,
  101,0,0,0,0,0,0,0,0,0,0,0,2,0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,93,255,
  255,255,255,255,255,255,253,84,0,0,0,0,0,0,0,0,0,0,0,0,5,0,3,1,0,0,0,0,0,0,0,0,
  0,0,0,1,0,156,255,255,255,255,255,255,255,255,55,0,0,0,0,0,0,0,0,0,0,0,1,103,30,0,0,1,
  0,0,0,0,0,0,0,0,0,1,0,16,223,255,255,255,255,255,255,255,249,20,0,0,0,0,0,0,0,0,0,0,
  0,60,255,176,13,0,0,0,0,0,0,0,0,0,0,0,0,0,116,255,255,255,255,255,255,255,255,203,0,0,0,0,
  0,0,0,0,0,0,2,3,201,255,251,178,27,0,3,4,2,2,1,1,1,2,4,0,14,230,255,255,255,255,255,255,
  255,253,141,0,0,0,0,0,0,0,0,0,1,0,106,255,253,255,255,190,84,0,0,0,0,2,4,1,0,0,48,174,
  255,254,255,255,255,255,255,254,255,62,0,0,0,0,0,0,0,0,0,0,24,221,255,255,253,255,255,209,132,76,31,12,
  0,0,0,29,81,179,255,253,255,255,255,255,255,255,253,214,11,0,0,0,0,0,0,0,0,0,7,134,255,254,255,255,
  253,249,255,255,220,150,120,91,81,99,146,228,255,251,255,255,255,255,255,255,254,255,105,0,0,0,0,0,0,0,0,0,
  0,34,247,255,255,255,255,255,255,254,252,255,255,255,255,255,255,255,255,253,255,255,255,255,255,255,255,255,230,14,0,0,
  0,0,0,0,0,0,0,0,32,229,255,252,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,251,255,86,0,0,0,0,0,0,0,0,0,0,0,8,67,223,255,249,252,255,255,255,255,254,253,253,252,252,252,253,
  254,255,255,255,255,255,253,250,255,148,6,0,0,0,0,0,0,0,0,0,0,0,0,0,88,207,255,255,250,252,254,255,
  255,255,255,255,255,255,255,255,255,255,255,254,251,255,255,183,31,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,
  80,193,244,255,255,255,253,254,254,254,255,255,255,255,255,254,254,253,255,255,255,191,43,0,2,0,0,0,0,0,0,0,
  0,0,0,0,0,0,3,0,16,150,243,251,255,255,255,255,255,255,255,255,255,255,255,255,255,255,246,184,23,0,1,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,11,68,157,237,255,255,255,255,254,252,251,252,254,255,255,255,
  213,92,15,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,30,59,111,175,204,224,245,
  255,255,255,244,214,158,99,50,6,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,4,0,
  0,0,1,50,72,88,104,120,130,117,103,80,37,0,0,0,5,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,1,4,6,1,0,0,0,0,0,0,0,0,0,0,3,6,2,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,3,4,4,5,4,4,3,2,1,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num5 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num5), .data = bitmap_num5 };
static const uint8_t bitmap_num6[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,3,3,4,4,4,4,3,3,1,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,6,0,0,0,0,0,0,0,0,
  0,0,6,5,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,3,0,0,26,
  80,104,122,140,133,115,96,74,21,0,0,2,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,2,0,0,47,90,150,211,238,255,255,255,250,229,204,145,85,46,0,0,2,1,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,12,63,190,255,255,255,255,252,249,250,253,255,255,255,255,187,70,15,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,7,120,245,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  249,135,12,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,168,242,255,255,255,254,255,255,255,255,
  255,255,255,255,254,255,255,255,244,188,14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,137,253,255,253,
  254,255,255,255,255,255,255,255,255,255,255,255,255,254,253,255,255,166,35,0,0,0,0,0,0,0,0,0,0,0,0,0,
  1,0,101,248,255,251,255,255,255,255,254,252,250,250,250,250,251,253,255,255,255,255,252,251,255,69,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,37,239,255,253,255,255,255,255,254,255,255,255,255,255,255,255,255,253,254,255,255,254,255,207,
  43,0,0,0,0,0,0,0,0,0,0,0,0,0,1,160,254,254,255,255,255,255,255,255,255,249,241,237,234,239,244,253,
  255,255,255,255,255,245,67,0,0,0,0,0,0,0,0,0,0,0,0,0,1,50,250,255,255,255,255,255,255,253,255,238,
  142,62,28,15,44,95,189,255,255,254,254,255,122,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,183,255,255,255,
  255,255,255,253,255,191,59,20,0,0,0,0,7,33,97,233,255,255,177,15,0,0,0,0,0,0,0,0,0,0,0,0,
  0,1,44,254,253,255,255,255,255,255,255,205,54,0,0,0,3,5,1,0,0,0,82,219,223,47,0,2,0,0,0,0,
  0,0,0,0,0,0,0,0,0,130,255,255,255,255,255,255,254,242,76,0,5,4,2,0,0,1,3,5,0,0,92,99,
  0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,2,210,254,255,255,255,255,255,255,154,0,4,0,0,0,0,0,
  0,0,0,1,5,0,0,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,42,255,255,255,255,255,255,255,249,36,
  1,0,0,0,0,0,0,0,0,0,0,0,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,127,255,255,
  255,255,255,255,254,173,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,193,254,255,255,255,255,255,255,90,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,1,236,255,255,255,255,255,255,247,25,1,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,24,255,255,255,255,255,255,255,210,0,0,0,0,1,2,
  2,3,3,2,2,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,71,254,255,255,255,255,255,255,
  157,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,116,
  255,255,255,255,255,255,255,115,0,0,1,2,0,0,0,0,0,0,0,0,0,2,1,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,161,255,255,255,255,255,255,255,71,1,6,0,0,43,124,164,195,191,173,148,91,29,0,0,5,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,187,255,255,255,255,255,255,255,40,2,0,39,138,191,236,255,255,255,255,
  249,217,183,120,30,0,5,0,0,0,0,0,0,0,0,0,0,0,0,0,200,255,255,255,255,255,255,255,17,0,67,168,
  255,255,255,254,249,250,253,255,255,255,251,158,55,0,2,0,0,0,0,0,0,0,0,0,0,0,0,213,255,255,255,255,
  255,255,252,0,66,221,255,251,250,252,254,255,255,254,253,251,249,253,255,198,42,0,0,0,0,0,0,0,0,0,0,0,
  0,0,227,255,255,255,255,255,255,238,40,229,255,254,255,255,255,255,255,255,255,255,255,255,255,254,255,208,13,0,0,0,
  0,0,0,0,0,0,0,0,0,241,255,255,255,255,255,255,236,207,255,255,255,254,252,251,251,252,253,255,255,255,255,255,
  255,255,255,138,0,0,0,0,0,0,0,0,0,0,0,2,253,255,255,255,255,255,255,250,255,255,254,250,254,255,255,255,
  255,255,250,253,255,255,255,255,254,255,239,47,2,0,0,0,0,0,0,0,0,0,9,255,255,255,255,255,255,255,255,253,
  253,252,255,255,192,165,160,188,219,255,255,254,255,255,255,255,254,255,148,0,0,0,0,0,0,0,0,0,0,9,255,255,
  255,255,255,255,255,254,254,255,255,213,143,59,22,15,53,94,181,255,255,255,255,255,255,255,252,231,14,0,0,0,0,0,
  0,0,0,0,0,251,255,255,255,255,255,255,255,255,255,222,63,0,0,0,1,0,0,7,184,255,255,255,255,255,255,255,
  255,77,0,0,0,0,0,0,0,0,0,0,239,255,255,255,255,255,255,255,254,229,49,1,0,0,0,0,0,0,0,26,
  237,255,255,255,255,255,255,255,141,0,0,0,0,0,0,0,0,0,0,226,255,255,255,255,255,255,255,255,82,0,0,1,
  1,0,0,1,1,0,0,141,254,255,255,255,255,255,255,193,0,0,0,0,0,0,0,0,0,0,213,255,255,255,255,255,
  255,255,162,2,0,1,0,0,0,0,0,0,0,1,43,255,255,255,255,255,255,255,239,5,0,0,0,0,0,0,0,0,
  0,202,255,255,255,255,255,255,255,48,0,1,0,0,0,0,0,0,0,0,1,3,239,255,255,255,255,255,255,255,21,0,
  0,0,0,0,0,0,0,0,185,255,255,255,255,255,255,255,29,1,0,0,0,0,0,0,0,0,0,0,1,200,255,255,
  255,255,255,255,254,41,0,0,0,0,0,0,0,0,0,151,255,255,255,255,255,255,255,65,0,0,0,0,0,0,0,0,
  0,0,0,0,170,255,255,255,255,255,255,255,56,0,0,0,0,0,0,0,0,0,107,255,255,255,255,255,255,255,95,0,
  0,0,0,0,0,0,0,0,0,0,0,157,255,255,255,255,255,255,255,71,0,0,0,0,0,0,0,0,0,64,254,255,
  255,255,255,255,255,134,1,0,0,0,0,0,0,0,0,0,0,0,158,255,255,255,255,255,255,255,76,0,0,0,0,0,
  0,0,0,0,22,255,255,255,255,255,255,255,184,0,0,0,0,0,0,0,0,0,0,0,0,178,255,255,255,255,255,255,
  255,63,0,0,0,0,0,0,0,0,0,0,238,255,255,255,255,255,255,232,3,0,0,0,0,0,0,0,0,0,0,0,
  208,255,255,255,255,255,255,255,42,0,0,0,0,0,0,0,0,0,1,187,255,255,255,255,255,255,255,41,0,0,0,0,
  0,0,0,0,0,0,0,234,255,255,255,255,255,255,255,24,0,0,0,0,0,0,0,0,0,0,110,255,255,255,255,255,
  255,255,123,0,0,0,0,0,0,0,0,0,0,9,254,255,255,255,255,255,255,248,5,0,0,0,0,0,0,0,0,0,
  0,30,254,255,255,255,255,255,255,213,0,2,0,0,0,0,0,0,0,3,69,255,255,255,255,255,255,255,199,0,0,0,
  0,0,0,0,0,0,0,0,0,207,252,255,255,255,255,255,253,72,0,3,0,0,0,0,0,4,0,167,255,255,255,255,
  255,255,253,143,0,0,0,0,0,0,0,0,0,0,0,0,121,255,255,255,255,255,255,255,194,14,0,4,3,3,3,4,
  0,44,238,255,255,255,255,255,255,255,79,0,0,0,0,0,0,0,0,0,0,0,1,41,245,255,255,255,255,255,254,255,
  120,15,0,0,0,0,0,24,170,255,255,255,255,255,255,254,240,21,0,0,0,0,0,0,0,0,0,0,0,0,0,155,
  255,255,255,255,255,255,253,254,124,16,7,6,7,22,155,255,254,255,255,255,255,255,255,153,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,33,247,253,255,255,255,255,255,255,247,215,150,130,154,223,250,255,255,255,255,255,255,253,255,47,0,
  0,0,0,0,0,0,0,0,0,0,0,0,1,0,142,255,251,255,255,255,255,254,255,255,245,238,246,255,255,254,255,255,
  255,255,252,255,162,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,30,196,255,250,254,255,255,255,252,252,255,
  255,255,251,253,255,255,255,255,252,255,228,39,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,65,224,255,
  254,253,255,255,255,254,252,252,252,255,255,255,255,254,252,255,241,109,0,1,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,2,0,98,235,255,255,255,254,255,255,255,255,255,255,255,254,254,255,255,243,137,0,3,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,84,230,255,255,255,255,255,255,255,255,255,255,255,255,255,251,127,1,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,5,46,173,255,255,255,255,252,249,250,253,255,
  255,255,196,70,13,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,0,0,39,87,149,
  213,242,255,255,255,251,224,166,107,50,0,0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,2,4,0,0,25,82,107,125,142,132,115,91,40,0,0,2,4,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,4,6,0,0,0,0,0,0,0,0,0,4,5,1,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,3,3,4,4,4,4,3,2,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num6 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num6), .data = bitmap_num6 };
static const uint8_t bitmap_num7[] = {
  0,0,0,0,0,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
  5,5,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,7,121,121,121,121,121,121,121,121,121,121,121,121,121,
  121,121,121,121,121,121,121,121,121,121,121,121,121,121,121,117,0,0,0,0,0,0,0,0,0,17,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,0,0,0,0,0,0,0,0,0,
  15,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,253,245,0,0,
  0,0,0,0,0,0,0,15,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,
  254,254,254,254,246,0,0,0,0,0,0,0,0,0,15,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,246,0,0,0,0,0,0,0,0,0,15,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,248,0,0,0,0,0,0,0,0,0,15,254,254,254,
  254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,255,255,255,255,255,255,255,255,255,248,0,0,0,0,0,0,
  0,0,0,15,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,254,255,255,255,255,255,255,255,255,254,
  205,0,0,0,0,0,0,0,0,0,16,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
  255,255,255,255,255,252,255,68,0,0,0,0,0,0,0,0,0,10,168,168,168,168,168,168,168,168,168,168,168,168,168,168,
  168,168,168,168,167,213,255,255,255,255,255,254,255,160,0,0,0,0,0,0,0,0,0,0,2,38,38,38,38,38,38,38,
  38,38,38,38,38,38,38,38,38,38,39,41,202,255,255,255,255,255,255,233,40,1,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,66,255,255,255,255,255,255,255,127,0,1,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,198,255,255,255,255,255,253,
  214,13,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,86,
  255,255,255,255,255,254,255,89,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,2,9,203,255,255,255,255,255,255,211,7,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,84,255,254,255,255,255,254,255,98,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,200,254,255,255,255,255,255,220,8,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,63,253,255,255,255,255,255,
  255,102,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  175,255,255,255,255,255,253,225,15,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,1,38,247,253,255,255,255,255,255,140,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,141,255,255,255,255,255,255,252,46,2,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,7,230,255,255,255,255,255,255,203,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,74,255,255,255,255,255,
  255,255,106,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,171,255,255,255,255,255,255,241,22,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,18,238,254,255,255,255,255,254,190,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,92,255,255,255,255,255,255,255,111,2,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,175,255,255,255,255,255,255,255,42,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,9,240,255,255,255,
  255,255,255,224,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,1,57,255,255,255,255,255,255,255,162,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,133,253,255,255,255,255,255,255,94,1,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,202,255,255,255,255,255,255,255,41,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,20,251,255,255,255,255,255,255,244,4,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,68,255,255,
  255,255,255,255,255,204,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,1,122,253,255,255,255,255,255,255,155,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,175,255,255,255,255,255,255,255,110,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,226,255,255,255,255,255,255,255,65,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,26,253,255,255,255,255,255,255,
  255,30,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,67,
  255,255,255,255,255,255,255,251,7,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,106,254,255,255,255,255,255,255,231,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,141,255,255,255,255,255,255,255,199,1,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,179,255,255,255,255,255,255,255,169,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,217,255,255,255,255,
  255,255,255,140,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,6,246,255,255,255,255,255,255,255,118,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,24,255,255,255,255,255,255,255,255,101,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,50,255,255,255,255,255,255,255,255,83,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,74,255,255,255,255,255,255,255,255,65,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,97,255,255,
  255,255,255,255,255,255,46,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,120,255,255,255,255,255,255,255,255,29,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,144,255,255,255,255,255,255,255,255,12,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,166,255,255,255,255,255,255,255,254,1,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,182,255,255,255,255,255,255,
  255,244,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  195,255,255,255,255,255,255,255,232,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,209,255,255,255,255,255,255,255,222,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,222,254,254,254,254,254,254,254,210,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,234,253,253,253,253,253,253,253,198,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,255,255,255,255,
  255,255,255,255,207,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,1,121,121,121,121,121,121,121,121,87,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,5,5,5,5,5,5,5,5,4,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num7 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num7), .data = bitmap_num7 };
static const uint8_t bitmap_num8[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,4,4,4,4,4,3,2,1,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,6,1,0,0,0,0,0,0,0,0,0,0,
  6,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,0,5,49,92,117,
  130,142,133,120,100,58,13,0,0,5,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,
  0,16,65,127,176,224,252,255,255,255,255,234,186,136,73,21,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,27,122,229,255,255,255,253,251,249,250,253,255,255,255,242,133,32,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,30,192,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,201,32,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,26,210,254,255,255,254,255,255,255,255,255,255,255,
  255,255,254,255,255,255,210,24,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,7,174,255,255,253,254,255,
  255,254,251,249,248,249,251,254,255,255,254,253,255,255,167,2,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  104,255,251,253,255,255,255,254,252,255,255,255,255,255,253,253,255,255,255,254,251,255,83,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,15,224,252,254,255,255,255,255,255,255,229,211,202,214,230,255,255,255,255,255,255,254,253,204,6,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,97,255,255,255,255,255,255,255,254,219,100,47,17,55,103,212,253,255,255,
  255,255,255,254,255,60,0,0,0,0,0,0,0,0,0,0,0,0,0,0,185,255,255,255,255,255,255,254,202,32,4,0,
  0,1,4,29,187,255,255,255,255,255,255,255,145,0,0,0,0,0,0,0,0,0,0,0,0,0,10,244,255,255,255,255,
  255,255,254,63,0,0,0,0,0,0,0,39,241,255,255,255,255,255,254,213,0,0,0,0,0,0,0,0,0,0,0,0,
  0,52,255,255,255,255,255,255,255,185,0,2,2,1,1,1,2,2,0,147,254,255,255,255,255,255,248,15,0,0,0,0,
  0,0,0,0,0,0,0,0,89,254,255,255,255,255,255,255,112,2,1,0,0,0,0,0,1,4,45,255,255,255,255,255,
  255,255,40,0,0,0,0,0,0,0,0,0,0,0,0,107,255,255,255,255,255,255,255,79,1,0,0,0,0,0,0,0,
  0,7,252,255,255,255,255,255,254,60,0,0,0,0,0,0,0,0,0,0,0,0,124,255,255,255,255,255,255,255,47,0,
  0,0,0,0,0,0,0,0,0,226,255,255,255,255,255,255,75,0,0,0,0,0,0,0,0,0,0,0,0,110,255,255,
  255,255,255,255,255,52,0,0,0,0,0,0,0,0,0,0,205,255,255,255,255,255,254,60,0,0,0,0,0,0,0,0,
  0,0,0,0,83,254,255,255,255,255,255,255,81,4,0,0,0,0,0,0,0,0,1,215,255,255,255,255,255,255,27,0,
  0,0,0,0,0,0,0,0,0,0,0,57,255,255,255,255,255,255,255,153,0,2,0,0,0,0,0,0,0,1,241,255,
  255,255,255,255,251,4,0,0,0,0,0,0,0,0,0,0,0,0,27,253,255,255,255,255,255,255,229,33,0,2,0,0,
  0,0,0,1,27,254,255,255,255,255,254,215,0,0,0,0,0,0,0,0,0,0,0,0,0,0,212,255,255,255,255,255,
  255,255,161,5,0,0,0,0,0,0,0,93,255,255,255,255,255,255,134,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,122,254,255,255,255,255,255,255,252,92,0,2,1,0,0,0,0,173,255,255,255,255,255,254,39,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,32,255,252,255,255,255,255,255,255,230,128,0,0,6,4,4,32,245,255,255,255,255,253,201,
  1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,165,255,253,255,255,255,255,253,255,238,146,48,0,0,0,150,
  255,255,255,255,251,255,76,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,42,231,255,253,255,255,255,255,250,
  255,255,177,95,36,66,244,253,255,255,252,255,169,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,120,
  251,255,255,255,255,255,255,253,251,255,255,162,202,255,255,255,255,255,227,36,2,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,1,5,172,253,255,255,255,255,255,255,255,254,254,255,255,255,255,255,255,245,84,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,21,174,255,255,255,255,255,255,255,255,255,255,255,255,255,255,246,93,
  7,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,6,0,21,226,255,255,255,255,255,255,255,255,
  253,254,255,255,255,230,24,0,6,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,17,102,234,255,
  255,253,250,252,254,255,255,255,255,255,255,255,241,157,56,0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  2,0,33,128,255,255,255,254,255,255,255,254,253,255,255,255,255,255,255,255,255,185,58,0,1,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,13,166,255,253,254,255,255,252,228,245,255,255,255,255,255,255,255,255,254,251,255,220,29,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,138,253,255,255,255,255,255,178,27,128,237,255,254,254,255,255,255,
  255,255,255,255,255,181,3,1,0,0,0,0,0,0,0,0,0,0,0,0,0,93,243,255,254,255,255,253,213,31,0,15,
  47,137,247,255,250,253,255,255,255,255,254,255,252,131,0,0,0,0,0,0,0,0,0,0,0,0,2,25,219,255,253,255,
  255,255,255,84,0,2,0,0,23,87,193,255,255,253,255,255,255,255,254,255,238,30,2,0,0,0,0,0,0,0,0,0,
  0,0,115,255,252,255,255,255,254,197,0,4,1,4,6,0,0,63,168,252,255,255,255,255,255,255,253,255,120,0,0,0,
  0,0,0,0,0,0,0,0,6,215,251,255,255,255,255,255,81,2,0,0,0,0,3,6,0,9,157,252,255,255,255,255,
  255,255,252,215,7,0,0,0,0,0,0,0,0,0,0,69,255,255,255,255,255,255,245,14,0,0,0,0,0,0,0,1,
  1,4,182,255,255,255,255,255,255,255,255,64,0,0,0,0,0,0,0,0,0,0,162,255,255,255,255,255,255,180,0,0,
  0,0,0,0,0,0,0,0,0,37,240,255,255,255,255,255,255,255,143,0,0,0,0,0,0,0,0,0,0,225,254,255,
  255,255,255,255,131,0,0,0,0,0,0,0,0,0,0,1,0,160,255,255,255,255,255,255,254,197,0,0,0,0,0,0,
  0,0,0,12,250,255,255,255,255,255,255,102,0,0,0,0,0,0,0,0,0,0,0,2,76,255,255,255,255,255,255,255,
  234,0,0,0,0,0,0,0,0,0,35,255,255,255,255,255,255,255,82,0,0,0,0,0,0,0,0,0,0,0,1,28,
  255,255,255,255,255,255,255,253,3,0,0,0,0,0,0,0,0,49,255,255,255,255,255,255,255,77,0,0,0,0,0,0,
  0,0,0,0,0,0,12,255,255,255,255,255,255,255,255,12,0,0,0,0,0,0,0,0,50,255,255,255,255,255,255,255,
  101,0,0,0,0,0,0,0,0,0,0,0,0,28,255,255,255,255,255,255,255,255,14,0,0,0,0,0,0,0,0,29,
  254,255,255,255,255,255,255,155,0,1,0,0,0,0,0,0,0,0,0,2,67,255,255,255,255,255,255,255,245,2,0,0,
  0,0,0,0,0,0,7,255,255,255,255,255,255,255,228,19,4,2,0,0,0,0,0,0,0,2,0,111,255,255,255,255,
  255,255,255,227,0,0,0,0,0,0,0,0,0,0,221,254,255,255,255,255,255,255,134,0,0,4,2,2,1,1,2,4,
  0,8,196,255,255,255,255,255,255,253,182,0,0,0,0,0,0,0,0,0,1,148,255,255,255,255,255,255,253,249,61,4,
  0,0,0,0,0,0,0,4,99,255,255,255,255,255,255,255,255,108,0,0,0,0,0,0,0,0,0,0,72,255,255,255,
  255,255,255,255,254,226,85,8,4,1,0,0,3,8,82,235,254,255,255,255,255,255,255,253,37,0,0,0,0,0,0,0,
  0,0,0,7,215,252,255,255,255,255,255,255,255,243,168,100,60,27,50,88,164,243,255,255,255,255,255,255,255,253,179,1,
  0,0,0,0,0,0,0,0,0,0,0,87,255,250,255,255,255,255,255,255,255,251,229,216,205,212,225,249,255,255,255,255,
  255,255,254,251,255,53,0,0,0,0,0,0,0,0,0,0,0,1,6,171,255,251,253,255,255,255,254,251,255,255,255,255,
  255,255,255,251,254,255,255,255,253,252,255,143,0,1,0,0,0,0,0,0,0,0,0,0,0,0,40,203,255,255,252,254,
  255,255,255,253,251,249,248,249,250,253,255,255,255,254,252,255,255,185,17,2,0,0,0,0,0,0,0,0,0,0,0,0,
  1,0,57,217,254,255,255,254,254,255,255,255,255,255,255,255,255,255,254,254,255,255,250,204,35,0,1,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,35,190,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,168,21,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,25,107,206,255,255,255,254,252,250,249,250,253,255,255,
  255,255,192,91,21,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,9,55,107,158,204,242,
  255,255,255,255,255,238,196,150,99,48,1,0,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,
  5,0,0,0,33,73,108,122,135,143,132,120,104,66,26,0,0,0,5,1,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,2,5,4,0,0,0,0,0,0,0,0,0,0,0,5,5,2,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,4,4,4,4,4,3,2,1,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num8 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num8), .data = bitmap_num8 };
static const uint8_t bitmap_num9[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,4,4,4,4,3,2,1,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,6,1,0,0,0,0,0,0,0,0,0,6,3,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,0,2,55,100,119,135,
  138,120,102,71,13,0,0,5,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,0,
  9,67,124,183,234,255,255,255,255,236,200,135,78,28,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,24,107,233,255,255,255,253,250,249,252,255,255,255,255,149,34,1,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,19,185,255,255,255,255,255,255,255,255,255,255,255,255,255,255,213,62,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,20,190,253,255,255,254,255,255,255,255,255,255,255,255,
  254,255,255,255,229,62,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,169,255,255,252,254,255,255,
  255,254,252,252,253,255,255,255,255,253,255,255,206,41,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,100,
  255,254,253,255,255,255,255,251,253,255,255,255,250,253,255,255,255,254,250,255,174,13,2,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,26,229,252,254,255,255,255,255,254,255,255,244,240,251,255,255,254,255,255,255,255,250,255,105,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,133,255,255,255,255,255,255,255,255,245,205,146,136,168,232,251,255,255,255,255,
  255,255,252,227,14,0,0,0,0,0,0,0,0,0,0,0,0,0,7,230,255,255,255,255,255,255,254,248,104,12,7,6,
  8,31,169,255,254,255,255,255,255,255,255,118,0,0,0,0,0,0,0,0,0,0,0,0,0,87,255,255,255,255,255,255,
  255,255,103,10,0,0,0,0,0,28,169,255,255,255,255,255,255,255,230,14,0,0,0,0,0,0,0,0,0,0,0,0,
  168,255,255,255,255,255,255,254,194,7,0,4,3,3,4,3,0,41,228,253,255,255,255,255,254,255,74,2,0,0,0,0,
  0,0,0,0,0,0,0,224,254,255,255,255,255,255,255,82,0,3,0,0,0,0,1,5,0,125,255,255,255,255,255,255,
  252,165,0,0,0,0,0,0,0,0,0,0,0,27,255,255,255,255,255,255,255,242,11,2,0,0,0,0,0,0,0,4,
  20,244,255,255,255,255,255,255,233,8,0,0,0,0,0,0,0,0,0,0,81,255,255,255,255,255,255,255,185,0,0,0,
  0,0,0,0,0,0,0,0,176,255,255,255,255,255,255,255,67,0,0,0,0,0,0,0,0,0,0,109,255,255,255,255,
  255,255,255,140,0,0,0,0,0,0,0,0,0,0,0,95,254,255,255,255,255,255,255,137,0,0,0,0,0,0,0,0,
  0,0,125,255,255,255,255,255,255,255,109,0,0,0,0,0,0,0,0,0,0,0,29,255,255,255,255,255,255,255,185,1,
  0,0,0,0,0,0,0,0,0,144,255,255,255,255,255,255,255,92,0,0,0,0,0,0,0,0,0,0,0,2,234,255,
  255,255,255,255,255,226,0,0,0,0,0,0,0,0,0,0,157,255,255,255,255,255,255,255,85,0,0,0,0,0,0,0,
  0,0,0,0,1,189,255,255,255,255,255,255,253,14,0,0,0,0,0,0,0,0,0,152,255,255,255,255,255,255,255,88,
  0,0,0,0,0,0,0,0,0,0,0,0,152,255,255,255,255,255,255,255,55,0,0,0,0,0,0,0,0,0,137,255,
  255,255,255,255,255,255,102,0,0,0,0,0,0,0,0,0,0,0,0,124,255,255,255,255,255,255,255,98,0,0,0,0,
  0,0,0,0,0,122,255,255,255,255,255,255,255,131,1,0,0,0,0,0,0,0,0,0,0,3,84,255,255,255,255,255,
  255,255,123,0,0,0,0,0,0,0,0,0,105,254,255,255,255,255,255,255,176,0,0,0,0,0,0,0,0,0,0,3,
  0,135,255,255,255,255,255,255,255,137,0,0,0,0,0,0,0,0,0,67,255,255,255,255,255,255,255,229,4,3,0,0,
  0,0,0,0,0,3,0,35,224,255,255,255,255,255,255,255,149,0,0,0,0,0,0,0,0,0,20,253,255,255,255,255,
  255,255,255,71,0,0,1,1,0,0,1,1,0,10,157,255,255,255,255,255,255,255,255,162,0,0,0,0,0,0,0,0,
  0,0,223,255,255,255,255,255,255,255,195,6,0,0,0,0,0,0,0,3,108,254,254,255,255,255,255,255,255,255,175,0,
  0,0,0,0,0,0,0,0,0,160,253,255,255,255,255,255,255,253,164,6,0,0,0,0,0,0,122,242,255,255,255,255,
  255,255,255,255,255,188,0,0,0,0,0,0,0,0,0,0,63,255,254,255,255,255,255,255,255,250,171,89,50,19,40,86,
  174,235,255,254,253,255,255,255,255,255,255,255,199,0,0,0,0,0,0,0,0,0,0,6,223,254,255,255,255,255,255,253,
  255,255,215,186,163,179,212,255,255,251,253,255,255,255,255,255,255,255,255,193,0,0,0,0,0,0,0,0,0,0,0,112,
  255,254,255,255,255,255,255,253,251,255,255,255,255,255,250,251,254,255,248,255,255,255,255,255,255,255,177,0,0,0,0,0,
  0,0,0,0,0,1,6,204,255,255,255,255,255,255,255,254,253,251,251,251,252,255,255,255,250,178,255,255,255,255,255,255,
  255,165,0,0,0,0,0,0,0,0,0,0,0,0,57,244,254,254,255,255,255,255,255,255,255,255,255,255,255,254,255,164,
  75,255,255,255,255,255,255,255,152,0,0,0,0,0,0,0,0,0,0,0,0,0,78,245,255,250,250,252,254,254,255,254,
  253,252,249,255,255,164,25,81,255,255,255,255,255,255,255,137,0,0,0,0,0,0,0,0,0,0,0,0,0,0,90,189,
  255,255,255,255,251,248,251,255,255,255,241,129,37,0,107,255,255,255,255,255,255,255,125,0,0,0,0,0,0,0,0,0,
  0,0,0,1,1,0,60,148,195,229,255,255,255,255,252,223,175,110,4,0,4,126,255,255,255,255,255,255,255,109,0,0,
  0,0,0,0,0,0,0,0,0,0,0,1,5,0,0,51,113,161,180,198,185,153,102,14,0,1,4,0,159,255,255,255,
  255,255,255,255,76,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,0,0,0,0,0,0,0,0,1,2,
  0,0,0,203,255,255,255,255,255,255,255,30,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,1,243,255,255,255,255,255,255,239,2,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,1,2,2,2,3,2,2,2,0,0,0,0,36,255,255,255,255,255,255,255,198,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,102,255,255,255,255,255,255,254,155,
  1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,181,255,
  255,255,255,255,255,255,104,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,15,241,255,255,255,255,255,255,253,40,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,0,
  0,0,0,0,0,0,0,0,0,0,1,113,255,255,255,255,255,255,255,208,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,3,0,0,5,1,0,0,0,0,0,0,0,1,4,5,224,255,255,255,255,255,255,253,126,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,4,0,141,56,0,2,5,3,2,1,1,3,5,1,0,139,255,255,255,255,255,255,254,
  255,40,1,0,0,0,0,0,0,0,0,0,0,0,0,3,0,95,255,187,68,0,0,0,0,2,0,0,0,0,93,248,
  253,255,255,255,255,255,255,209,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0,42,231,252,255,214,85,34,11,0,
  0,0,7,31,94,237,254,255,255,255,255,255,254,255,94,1,0,0,0,0,0,0,0,0,0,0,0,0,0,9,189,255,
  255,253,255,255,191,107,64,40,56,95,179,255,254,254,255,255,255,255,255,255,207,3,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,132,253,255,255,255,255,255,254,245,241,238,240,244,252,255,255,255,255,255,255,255,253,255,74,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,85,234,255,254,255,255,254,253,255,255,255,255,255,255,255,253,255,255,255,255,255,251,
  255,176,4,1,0,0,0,0,0,0,0,0,0,0,0,0,0,137,255,249,253,255,255,255,255,253,251,250,250,250,251,253,
  255,255,255,255,254,250,255,206,47,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,68,198,255,255,252,254,255,255,
  255,255,255,255,255,255,255,255,255,255,253,255,255,227,77,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  51,215,250,255,255,254,254,255,255,255,255,255,255,255,255,254,255,255,255,233,105,0,3,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,31,169,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,221,71,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,21,95,204,255,255,255,255,253,250,250,253,255,255,255,253,158,
  39,2,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,0,4,54,95,158,211,233,254,255,
  255,255,235,200,135,78,33,0,0,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,5,0,
  0,0,33,80,100,118,137,138,120,101,71,12,0,0,5,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,2,5,5,0,0,0,0,0,0,0,0,0,0,6,4,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,3,3,4,4,4,4,3,2,1,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_num9 = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 39, .h = 61 }, .data_size = sizeof(bitmap_num9), .data = bitmap_num9 };
static const uint8_t bitmap_numcolon[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,255,255,255,255,0,0,0,0,0,0,0,255,255,255,255,255,255,0,0,0,0,0,255,255,255,255,255,255,255,255,0,
  0,0,0,255,255,255,255,255,255,255,255,0,0,0,0,255,255,255,255,255,255,255,255,0,0,0,0,255,255,255,255,255,
  255,255,255,0,0,0,0,0,255,255,255,255,255,255,0,0,0,0,0,0,0,255,255,255,255,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,255,255,255,255,0,0,0,0,0,0,0,255,255,255,255,255,255,0,0,0,0,0,255,255,255,255,255,
  255,255,255,0,0,0,0,255,255,255,255,255,255,255,255,0,0,0,0,255,255,255,255,255,255,255,255,0,0,0,0,255,
  255,255,255,255,255,255,255,0,0,0,0,0,255,255,255,255,255,255,0,0,0,0,0,0,0,255,255,255,255,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t img_numcolon = { .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 12, .h = 61 }, .data_size = sizeof(bitmap_numcolon), .data = bitmap_numcolon };

// Speaker on/off symbols derived from the user's provided 35px reference icons.
static const uint8_t speaker_on_pixels[] = {
  0,0,0,0,0,0,1,1,1,3,0,3,4,0,0,3,0,0,0,3,0,0,0,
  0,0,0,0,1,0,3,4,0,0,0,4,1,3,9,0,59,120,13,0,3,0,0,
  3,0,0,1,3,1,1,0,11,64,21,0,3,0,0,0,67,205,197,31,0,8,0,
  3,0,0,6,3,3,0,32,157,218,55,0,1,4,72,29,0,115,255,133,3,0,1,
  1,0,0,0,0,0,29,138,255,255,77,0,0,11,227,167,6,4,115,243,118,0,1,
  1,3,0,0,0,3,205,194,92,255,95,0,0,1,80,255,189,0,6,236,192,9,0,
  0,39,174,255,255,255,207,39,36,255,69,80,200,27,0,167,223,60,0,126,199,90,0,
  0,156,253,184,185,180,72,0,51,255,67,77,245,118,0,41,179,169,6,23,197,162,0,
  0,240,208,0,0,0,0,0,49,255,93,0,129,233,41,0,157,240,9,0,210,205,0,
  0,225,207,0,6,8,13,0,49,255,102,0,102,255,55,0,157,255,9,0,213,230,0,
  0,225,207,0,6,6,13,0,46,255,102,0,103,255,55,0,156,255,8,0,213,231,0,
  0,240,210,0,0,0,0,0,46,255,92,0,129,233,42,0,157,241,6,0,210,207,0,
  0,157,255,185,184,180,70,0,49,255,69,78,245,118,0,39,179,169,6,21,197,161,0,
  0,39,174,255,255,255,207,39,37,255,70,80,200,29,0,169,223,60,0,125,199,88,0,
  0,0,0,0,0,3,204,195,98,255,95,0,0,6,95,255,189,0,3,236,194,9,0,
  4,0,0,0,0,0,27,136,255,255,80,0,0,14,228,171,8,8,115,243,116,0,3,
  1,0,1,4,4,6,0,31,156,220,57,0,3,6,70,27,0,113,255,133,4,0,0,
  1,1,1,3,0,3,1,0,11,64,19,0,4,0,0,0,70,204,195,31,0,9,0,
  3,0,3,3,0,1,1,4,1,0,0,1,1,3,11,0,62,120,13,0,4,1,1,
  0,0,0,1,1,3,3,1,3,6,3,1,1,3,0,3,0,0,0,3,1,1,0,
};
static const lv_img_dsc_t speaker_on_img = {
  .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 23, .h = 20 },
  .data_size = sizeof(speaker_on_pixels), .data = speaker_on_pixels
};
static const uint8_t speaker_off_pixels[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,8,21,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,54,189,148,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,18,197,255,217,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,42,210,120,243,253,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,32,97,97,103,180,199,0,148,255,0,0,26,52,0,0,0,0,0,42,27,0,
  0,34,207,255,255,255,205,0,0,176,255,0,0,115,223,41,0,0,0,14,212,134,0,
  0,157,253,57,42,55,21,0,0,176,255,0,0,6,138,233,67,0,27,220,176,11,0,
  0,205,243,0,0,0,0,0,0,177,255,0,0,0,6,176,157,100,139,189,41,0,0,
  0,187,236,0,0,0,0,0,0,177,255,0,0,0,0,0,192,255,228,9,0,0,0,
  0,187,236,0,0,0,0,0,0,176,255,0,0,0,0,0,192,255,230,8,0,0,0,
  0,205,243,0,0,0,0,0,0,176,255,0,0,0,6,176,157,102,143,187,41,0,0,
  0,157,253,59,44,55,19,0,0,176,255,0,0,6,138,233,67,0,29,222,176,11,0,
  0,37,207,255,255,255,205,0,0,176,255,0,0,115,223,41,0,0,0,14,212,134,0,
  0,0,32,97,97,102,180,200,0,149,255,0,0,27,54,0,0,0,0,0,42,29,0,
  0,0,0,0,0,0,42,208,121,245,253,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,16,194,255,217,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,51,189,149,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,6,23,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
static const lv_img_dsc_t speaker_off_img = {
  .header = { .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0, .w = 23, .h = 20 },
  .data_size = sizeof(speaker_off_pixels), .data = speaker_off_pixels
};

// ===== Focus timer GUI =====
// Chinese text is rendered from embedded 8-bit alpha images.
static lv_obj_t *focusImage(lv_obj_t *parent, const lv_img_dsc_t *asset,
                             uint32_t color, int x, int y) {
  lv_obj_t *img = lv_img_create(parent);
  lv_img_set_src(img, asset);
  lv_obj_set_style_img_recolor(img, lv_color_hex(color), 0);
  lv_obj_set_style_img_recolor_opa(img, LV_OPA_COVER, 0);
  lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_pos(img, x, y);
  return img;
}
static lv_obj_t *focusImageCenter(lv_obj_t *parent, const lv_img_dsc_t *asset,
                                   uint32_t color, int centerY) {
  return focusImage(parent, asset, color, (240 - asset->header.w) / 2,
                    centerY - asset->header.h / 2);
}
static lv_obj_t *focusDigitImgs[5] = {nullptr};
static const lv_img_dsc_t *focusNumeralAssets[10] = {
  &img_num0,&img_num1,&img_num2,&img_num3,&img_num4,
  &img_num5,&img_num6,&img_num7,&img_num8,&img_num9
};
static void focusSetTimeDigits(const char *time) {
  for (uint8_t i = 0; i < 5; ++i) {
    if (!focusDigitImgs[i]) continue;
    char ch = time[i];
    lv_img_set_src(focusDigitImgs[i],
      ch == ':' ? &img_numcolon :
      (ch >= '0' && ch <= '9' ? focusNumeralAssets[ch - '0'] : &img_num0));
  }
}
static void focusSetVisible(lv_obj_t *obj, bool yes);
static lv_obj_t *focusRunningTitle = nullptr;
static lv_obj_t *focusPausedTitle = nullptr;
static void focusUpdatePauseStatus() {
  if (!focusRunningTitle || !focusPausedTitle || !focusPauseText) return;
  focusSetVisible(focusRunningTitle, !focusPaused);
  focusSetVisible(focusPausedTitle, focusPaused);
  lv_label_set_text(focusPauseText, focusPaused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
}

static void focusSetVisible(lv_obj_t *obj, bool yes) {
  if (!obj) return;
  if (yes) lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *focusLabel(lv_obj_t *parent, const char *text,
                             lv_color_t color, const lv_font_t *font) {
  lv_obj_t *obj = lv_label_create(parent);
  lv_label_set_text(obj, text);
  lv_obj_set_style_text_color(obj, color, 0);
  if (font) lv_obj_set_style_text_font(obj, font, 0);
  lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
  return obj;
}

static lv_obj_t *focusButton(lv_obj_t *parent, const char *text,
                              int x, int y, int w, int h, bool accent,
                              lv_event_cb_t cb, void *arg = nullptr) {
  lv_obj_t *btn = lv_btn_create(parent);
  lv_obj_set_pos(btn, x, y);
  lv_obj_set_size(btn, w, h);
  lv_obj_set_style_bg_color(btn, lv_color_hex(accent ? FOCUS_COLOR_ACCENT : FOCUS_COLOR_PANEL), 0);
  lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(btn, 12, 0);
  lv_obj_set_style_border_width(btn, 0, 0);
  lv_obj_set_style_shadow_width(btn, 0, 0);
  lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, arg);
  lv_obj_t *label = focusLabel(btn, text,
                        lv_color_hex(accent ? FOCUS_COLOR_BG : 0xFFFFFF), LV_FONT_DEFAULT);
  lv_obj_center(label);
  return btn;
}

static void focusUpdateSoundUI() {
  if (focusSoundIcon) {
    lv_img_set_src(focusSoundIcon, reminderAudible(globalAudioMuted.load(), focusSoundEnabled)
                   ? &speaker_on_img : &speaker_off_img);
  }
  for (uint8_t i = 0; i < 3; ++i) {
    if (!focusBeepButtons[i]) continue;
    const bool chosen = focusBeepCount == (i + 1);
    lv_obj_set_style_bg_color(focusBeepButtons[i],
      lv_color_hex(chosen ? FOCUS_COLOR_ACCENT : FOCUS_COLOR_PANEL), 0);
    lv_obj_t *label = lv_obj_get_child(focusBeepButtons[i], 0);
    if (label) lv_obj_set_style_text_color(label,
      lv_color_hex(chosen ? FOCUS_COLOR_BG : 0xFFFFFF), 0);
  }
}
static void focusSoundToggleEvent(lv_event_t *event) {
  if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
  focusSoundEnabled = !focusSoundEnabled;
  if (audioPrefsReady) audioPrefs.putBool("focus-sound", focusSoundEnabled);
  focusUpdateSoundUI();
  Serial.printf("Focus reminder sound: %s\n", focusSoundEnabled ? "ON" : "MUTED");
}
static void focusBeepCountEvent(lv_event_t *event) {
  if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
  uint8_t count = (uint8_t)(uintptr_t)lv_event_get_user_data(event);
  if (count < 1 || count > 3) return;
  focusBeepCount = count;
  focusUpdateSoundUI();
  Serial.printf("Focus reminder beep count: %u\n", (unsigned)count);
}

static void focusShowState() {
  focusSetVisible(focusChoose, !focusActive && !focusFinished);
  focusSetVisible(focusRunning, focusActive);
  focusSetVisible(focusDone, focusFinished);
  if (!focusActive) focusSetVisible(focusConfirm, false);
}

static void focusUpdateView() {
  if (!focusActive || !focusDigitImgs[0]) return;
  const uint32_t now = millis();
  uint32_t remain = focusRemainMs;
  if (!focusPaused) {
    const uint32_t elapsed = (uint32_t)(now - focusResumedAtMs);
    remain = elapsed >= remain ? 0 : remain - elapsed;
  }
  uint32_t displaySeconds = (remain + 999) / 1000;
  if (displaySeconds != focusLastUiSecond) {
    focusLastUiSecond = displaySeconds;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02lu:%02lu",
             (unsigned long)(displaySeconds / 60),
             (unsigned long)(displaySeconds % 60));
    focusSetTimeDigits(buf);
    const int progress = focusDurationMs ?
      (int)((uint64_t)remain * 100 / focusDurationMs) : 0;
    lv_bar_set_value(focusProgress, constrain(progress, 0, 100), LV_ANIM_OFF);
  }
}

// For a one-off 10-second test, set true; UI still labels the first preset 5 MIN.
static constexpr bool FOCUS_TEST_FIRST_PRESET_10S = false;
static void focusStart(uint16_t minutes) {
  focusDurationMs = (FOCUS_TEST_FIRST_PRESET_10S && minutes == 5)
                  ? 10000UL : (uint32_t)minutes * 60000UL;
  focusRemainMs = focusDurationMs;
  focusResumedAtMs = millis();
  focusActive = true;
  focusPaused = false;
  focusFinished = false;
  focusLastUiSecond = UINT32_MAX;
  clockMiniClaim(ClockTimerSource::Focus);
  focusUpdatePauseStatus();
  focusShowState();
  focusUpdateView();
  Serial.printf("Focus timer started: %u min\\n", minutes);
}

static void focusTogglePause() {
  if (!focusActive || (focusConfirm && !lv_obj_has_flag(focusConfirm, LV_OBJ_FLAG_HIDDEN))) return;
  if (!focusPaused) {
    const uint32_t elapsed = (uint32_t)(millis() - focusResumedAtMs);
    focusRemainMs = elapsed >= focusRemainMs ? 0 : focusRemainMs - elapsed;
    focusPaused = true;
    focusUpdatePauseStatus();
  } else {
    focusResumedAtMs = millis();
    focusPaused = false;
    clockMiniClaim(ClockTimerSource::Focus);
    focusUpdatePauseStatus();
  }
  focusLastUiSecond = UINT32_MAX;
  focusUpdateView();
  Serial.println(focusPaused ? "Focus paused" : "Focus resumed");
}

static void focusFinish() {
  if (!focusActive) return;
  focusActive = false;
  focusPaused = false;
  focusFinished = true;
  focusRemainMs = 0;
  clockMiniStop(ClockTimerSource::Focus);
  focusShowState();
  // Always show the finished screen even when the timer ran on a different page.
  for (uint8_t i = 0; i < pageCount; ++i) {
    if (pages[i] == focusPage) { currentPage = i; break; }
  }
  lv_scr_load(focusPage);
  updatePageDots();
  if (!screenOn) {
    screenOn = true;
    applyBacklight();
  }
  if (reminderAudible(globalAudioMuted.load(), focusSoundEnabled)) {
    alarmBeepCountToPlay = focusBeepCount;
    alarmRequest = true;
    Serial.printf("Focus finished: %u beep(s) requested.\n", (unsigned)focusBeepCount);
  } else {
    Serial.println("Focus finished: muted, no sound requested.");
  }
}

static void focusTick() {
  if (!focusActive) return;
  if (!focusPaused && (uint32_t)(millis() - focusResumedAtMs) >= focusRemainMs) {
    focusFinish();
    return;
  }
  focusUpdateView();
}

static void focusChooseEvent(lv_event_t *event) {
  if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
  const uint16_t mins = (uint16_t)(uintptr_t)lv_event_get_user_data(event);
  if (mins) focusStart(mins);
}
static void focusPauseEvent(lv_event_t *event) {
  if (lv_event_get_code(event) == LV_EVENT_CLICKED) focusTogglePause();
}
static void focusResetEvent(lv_event_t *event) {
  if (lv_event_get_code(event) == LV_EVENT_CLICKED && focusActive) {
    focusSetVisible(focusConfirm, true);
    lv_obj_move_foreground(focusConfirm);
  }
}
static void focusCancelResetEvent(lv_event_t *event) {
  if (lv_event_get_code(event) == LV_EVENT_CLICKED) focusSetVisible(focusConfirm, false);
}
static void focusConfirmResetEvent(lv_event_t *event) {
  if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
  focusActive = false;
  focusPaused = false;
  focusFinished = false;
  focusRemainMs = 0;
  clockMiniStop(ClockTimerSource::Focus);
  focusShowState();
}
static void focusDoneEvent(lv_event_t *event) {
  if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
  focusFinished = false;
  focusShowState();
}

void createFocusPage() {
  focusPage = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(focusPage, lv_color_hex(FOCUS_COLOR_BG), 0);
  lv_obj_set_style_bg_opa(focusPage, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(focusPage, 0, 0);
  lv_obj_set_style_pad_all(focusPage, 0, 0);
  lv_obj_clear_flag(focusPage, LV_OBJ_FLAG_SCROLLABLE);

  // 1. Select duration -- same 2x2 amber layout as the confirmed preview.
  focusChoose = lv_obj_create(focusPage);
  lv_obj_set_size(focusChoose, 240, 240);
  lv_obj_set_pos(focusChoose, 0, 0);
  lv_obj_set_style_bg_opa(focusChoose, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(focusChoose, 0, 0);
  lv_obj_set_style_pad_all(focusChoose, 0, 0);
  lv_obj_clear_flag(focusChoose, LV_OBJ_FLAG_SCROLLABLE);
  focusImageCenter(focusChoose, &img_choose, 0xC9AA86, 29);
  const uint16_t mins[4] = {5, 15, 30, 60};
  const int bx[4] = {19, 124, 19, 124};
  const int by[4] = {57, 57, 128, 128};
  for (int i = 0; i < 4; ++i) {
    lv_obj_t *b = focusButton(focusChoose, "", bx[i], by[i], 97, 63,
                             false, focusChooseEvent, (void *)(uintptr_t)mins[i]);
    // Explicit card padding prevents theme defaults from crowding the labels.
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_t *num = focusLabel(b, "", lv_color_white(), LV_FONT_DEFAULT);
    char value[3]; snprintf(value, sizeof(value), "%u", mins[i]);
    lv_label_set_text(num, value);
#if LV_FONT_MONTSERRAT_28
    lv_obj_set_style_text_font(num, &lv_font_montserrat_28, 0);
#endif
    // 30px number line + 6px gap + 15px unit line, with 6px top/bottom margins.
    lv_obj_align(num, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_t *unit = focusLabel(b, "min", lv_color_hex(0xC9AA86), &lv_font_montserrat_12);
    lv_obj_align(unit, LV_ALIGN_TOP_MID, 0, 42);
  }

  // Bottom controls: speaker on/off + beep count 1/2/3.
  // 240x240: presets end at y=191; controls at y=195..222 clear page dots.
  lv_obj_t *soundBtn = focusButton(focusChoose, "", 19, 195, 43, 27,
                                   false, focusSoundToggleEvent);
  focusSoundIcon = lv_img_create(soundBtn);
  lv_img_set_src(focusSoundIcon, &speaker_on_img);
  lv_obj_set_style_img_recolor(focusSoundIcon, lv_color_hex(FOCUS_COLOR_ACCENT), 0);
  lv_obj_set_style_img_recolor_opa(focusSoundIcon, LV_OPA_COVER, 0);
  lv_obj_clear_flag(focusSoundIcon, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_center(focusSoundIcon);
  for (uint8_t i = 0; i < 3; ++i) {
    char countText[3] = {char('1' + i), '\0', '\0'};
    focusBeepButtons[i] = focusButton(focusChoose, countText,
      87 + 45 * i, 195, 37, 27, i == 2,
      focusBeepCountEvent, (void *)(uintptr_t)(i + 1));
  }
  focusUpdateSoundUI();

  // 2 and 3. Running or paused -- large white time, amber progress, icon buttons.
  focusRunning = lv_obj_create(focusPage);
  lv_obj_set_size(focusRunning, 240, 240);
  lv_obj_set_pos(focusRunning, 0, 0);
  lv_obj_set_style_bg_opa(focusRunning, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(focusRunning, 0, 0);
  lv_obj_set_style_pad_all(focusRunning, 0, 0);
  lv_obj_clear_flag(focusRunning, LV_OBJ_FLAG_SCROLLABLE);
  focusRunningTitle = focusImageCenter(focusRunning, &img_running, 0xC9AA86, 36);
  focusPausedTitle = focusImageCenter(focusRunning, &img_paused, 0xC9AA86, 36);

  // 4 digits at 39x61 + 12px colon + 4 gaps x 5px = 188px; centered.
  int x = 26;
  for (uint8_t i = 0; i < 5; ++i) {
    const lv_img_dsc_t *initial = i == 2 ? &img_numcolon : &img_num0;
    focusDigitImgs[i] = focusImage(focusRunning, initial, 0xFFFFFF, x, 66);
    x += (i == 2 ? 12 : 39) + (i == 4 ? 0 : 5);
  }
  focusSetTimeDigits("15:00");
  focusProgress = lv_bar_create(focusRunning);
  lv_obj_set_size(focusProgress, 194, 7);
  lv_obj_set_pos(focusProgress, 23, 136);
  lv_bar_set_range(focusProgress, 0, 100);
  lv_obj_set_style_bg_color(focusProgress, lv_color_hex(FOCUS_COLOR_PANEL), LV_PART_MAIN);
  lv_obj_set_style_bg_color(focusProgress, lv_color_hex(FOCUS_COLOR_ACCENT), LV_PART_INDICATOR);
  focusPauseButton = focusButton(focusRunning, LV_SYMBOL_PAUSE, 23, 160, 94, 45,
                                true, focusPauseEvent);
  focusPauseText = lv_obj_get_child(focusPauseButton, 0);
  lv_obj_set_style_text_font(focusPauseText, LV_FONT_DEFAULT, 0);
  lv_obj_t *resetButton = focusButton(focusRunning, LV_SYMBOL_REFRESH, 124, 160, 94, 45,
                                    false, focusResetEvent);
  lv_obj_set_style_text_font(lv_obj_get_child(resetButton, 0), LV_FONT_DEFAULT, 0);

  // Reset confirmation, all Chinese rendered using embedded images.
  focusConfirm = lv_obj_create(focusPage);
  lv_obj_set_size(focusConfirm, 218, 130);
  lv_obj_align(focusConfirm, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(focusConfirm, lv_color_hex(0x302217), 0);
  lv_obj_set_style_border_color(focusConfirm, lv_color_hex(FOCUS_COLOR_ACCENT), 0);
  lv_obj_set_style_border_width(focusConfirm, 1, 0);
  lv_obj_set_style_radius(focusConfirm, 14, 0);
  lv_obj_set_style_pad_all(focusConfirm, 0, 0);
  lv_obj_clear_flag(focusConfirm, LV_OBJ_FLAG_SCROLLABLE);
  focusImage(focusConfirm, &img_confirm, 0xFFFFFF, (218-img_confirm.header.w)/2, 20);
  lv_obj_t *cancelBtn = focusButton(focusConfirm, "", 10, 75, 91, 43, false, focusCancelResetEvent);
  // Image coordinates are relative to the button content area. Remove theme
  // padding and let LVGL center each label inside the full button bounds.
  lv_obj_set_style_pad_all(cancelBtn, 0, 0);
  lv_obj_t *cancelImage = focusImage(cancelBtn, &img_cancel, 0xFFFFFF, 0, 0);
  lv_obj_center(cancelImage);
  lv_obj_t *resetBtn = focusButton(focusConfirm, "", 110, 75, 91, 43, true, focusConfirmResetEvent);
  lv_obj_set_style_pad_all(resetBtn, 0, 0);
  lv_obj_t *resetImage = focusImage(resetBtn, &img_reset, FOCUS_COLOR_BG, 0, 0);
  lv_obj_center(resetImage);

  // End screen, visually aligned to preview.
  focusDone = lv_obj_create(focusPage);
  lv_obj_set_size(focusDone, 240, 240);
  lv_obj_set_pos(focusDone, 0, 0);
  lv_obj_set_style_bg_opa(focusDone, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(focusDone, 0, 0);
  lv_obj_set_style_pad_all(focusDone, 0, 0);
  lv_obj_clear_flag(focusDone, LV_OBJ_FLAG_SCROLLABLE);
  focusImageCenter(focusDone, &img_done, FOCUS_COLOR_ACCENT, 45);
  lv_obj_t *endLabel = focusLabel(focusDone, "00:00", lv_color_white(), LV_FONT_DEFAULT);
#if LV_FONT_MONTSERRAT_28
  lv_obj_set_style_text_font(endLabel, &lv_font_montserrat_28, 0);
#endif
  lv_obj_align(endLabel, LV_ALIGN_CENTER, 0, -5);
  lv_obj_t *doneBtn = focusButton(focusDone, "", 64, 170, 112, 45, true, focusDoneEvent);
  focusImage(doneBtn, &img_complete, FOCUS_COLOR_BG,
             (112-img_complete.header.w)/2, (45-img_complete.header.h)/2);

  focusUpdatePauseStatus();
  focusShowState();
  registerPage(focusPage);
}

#include "WaterFeature.h"
#include "ClockAudioUI.h"
#include "ClockMiniTimer.h"

// ===== ES8311 alert audio (no external audio library required) =====
static bool es8311Write(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(0x18);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}
static uint8_t es8311Read(uint8_t reg) {
  Wire.beginTransmission(0x18);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0;
  if (Wire.requestFrom((uint8_t)0x18, (uint8_t)1) != 1) return 0;
  return Wire.read();
}
static bool initAlarmAudio() {
  Wire.beginTransmission(0x18);
  if (Wire.endTransmission() != 0) {
    Serial.println("Audio: ES8311 (0x18) not detected; silent fallback");
    return false;
  }
  // 16kHz mono, MCLK=4.096MHz (256x), ES8311 is I2S slave.
  bool ok = true;
  ok &= es8311Write(0x00, 0x1F);  // Reset
  delay(20);
  ok &= es8311Write(0x00, 0x00);
  ok &= es8311Write(0x00, 0x80);
  delay(10);
  ok &= es8311Write(0x01, 0x3F);
  ok &= es8311Write(0x02, 0x00);
  ok &= es8311Write(0x03, 0x10);
  ok &= es8311Write(0x04, 0x10);
  ok &= es8311Write(0x05, 0x00);
  ok &= es8311Write(0x06, 0x03);
  ok &= es8311Write(0x07, 0x00);
  ok &= es8311Write(0x08, 0xFF);
  ok &= es8311Write(0x09, 0x0C); // Verified standalone speaker-test setup
  ok &= es8311Write(0x0B, 0x00);
  ok &= es8311Write(0x0C, 0x00);
  ok &= es8311Write(0x0D, 0x01);
  ok &= es8311Write(0x0E, 0x02);
  ok &= es8311Write(0x12, 0x00);
  ok &= es8311Write(0x13, 0x00);
  ok &= es8311Write(0x31, 0x00);  // DAC unmute
  ok &= es8311Write(0x32, 0xBF);  // Verified audible configuration
  ok &= es8311Write(0x37, 0x08);
  if (!ok) {
    Serial.println("Audio: ES8311 init failed");
    return false;
  }

  i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  if (i2s_new_channel(&channel, &alarmTx, nullptr) != ESP_OK) return false;
  i2s_std_config_t config = {
    .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                    I2S_SLOT_MODE_STEREO),
    .gpio_cfg = {
      .mclk = (gpio_num_t)AUDIO_I2S_MCLK,
      .bclk = (gpio_num_t)AUDIO_I2S_BCLK,
      .ws = (gpio_num_t)AUDIO_I2S_WS,
      .dout = (gpio_num_t)AUDIO_I2S_DOUT,
      .din = I2S_GPIO_UNUSED,
      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
    },
  };
  if (i2s_channel_init_std_mode(alarmTx, &config) != ESP_OK ||
      i2s_channel_enable(alarmTx) != ESP_OK) {
    i2s_del_channel(alarmTx);
    alarmTx = nullptr;
    return false;
  }
  pinMode(AUDIO_PA_EN, OUTPUT);
  digitalWrite(AUDIO_PA_EN, LOW);
  Serial.println("Audio: ES8311 and I2S initialized");
  return true;
}

// Based on the standalone speaker test that produced audible sound on this board.
static bool playAlarmTone(bool audible, uint32_t durationMs) {
  if (!alarmAudioReady || alarmTx == nullptr) return false;
  constexpr int sampleRate = 16000;
  constexpr int chunkFrames = 160;
  // A stable gain for each tone prevents mid-tone volume jumps across tasks.
  const float amplitude = audioAmplitude(sharedAudioLevel.load());
  int16_t pcm[chunkFrames * 2];
  const uint32_t totalFrames = durationMs * (sampleRate / 1000);
  for (uint32_t offset = 0; offset < totalFrames; offset += chunkFrames) {
    const uint32_t frames = min((uint32_t)chunkFrames, totalFrames - offset);
    const bool soundOn = audible && !globalAudioMuted.load();
    for (uint32_t i = 0; i < frames; ++i) {
      const float phase = 6.283185307f * 880.0f * (offset + i) / sampleRate;
      const int16_t v = soundOn ? (int16_t)(sinf(phase) * amplitude) : 0;
      pcm[i * 2] = v;
      pcm[i * 2 + 1] = v;
    }
    const size_t bytes = frames * 2 * sizeof(int16_t);
    size_t written = 0;
    const esp_err_t e = i2s_channel_write(alarmTx, pcm, bytes, &written, 1000);
    if (e != ESP_OK || written != bytes) {
      Serial.printf("[AUDIO] I2S write failed: %s %u/%u bytes\n",
                    esp_err_to_name(e), (unsigned)written, (unsigned)bytes);
      return false;
    }
  }
  return true;
}
static void alarmTask(void *) {
  Serial.println("[AUDIO] Alarm task started");
  while (true) {
    if (alarmRequest) {
      const uint8_t count = constrain((int)alarmBeepCountToPlay, 1, 3);
      alarmRequest = false;
      alarmPlaying = true;
      if (alarmAudioReady && !globalAudioMuted.load()) {
        Serial.printf("[AUDIO] Playing %u beep(s)\n", (unsigned)count);
        digitalWrite(AUDIO_PA_EN, HIGH);
        vTaskDelay(pdMS_TO_TICKS(60));
        bool success = true;
        for (uint8_t i = 0; i < count; ++i) {
          success = playAlarmTone(true, 220) && playAlarmTone(false, 200);
          if (!success) break;
        }
        digitalWrite(AUDIO_PA_EN, LOW);
        Serial.println(success ? "[AUDIO] Beeps finished" : "[AUDIO] Playback aborted");
      } else {
        Serial.println("[AUDIO] Muted or ES8311/I2S unavailable, skipping audio");
      }
      alarmPlaying = false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void initPages() {
  // Original quota UI was created on the active screen.
  registerPage(lv_scr_act());
  createClockPage();
  createWeatherPage();
  createFocusPage();
  createWaterPage();
  // Start on page 2 (Beijing clock); preserve BOOT cycling through all pages.
  currentPage = 1;
  lv_scr_load(pages[currentPage]);
  createPageDots();
}

// SNTP automatically resynchronizes over time; no per-second HTTP calls.
void handleClockSync() {
  if (!clockNtpStarted && WiFi.status() == WL_CONNECTED) {
    configTime(8 * 3600, 0,
               "ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org");
    clockNtpStarted = true;
    Serial.println("Beijing time NTP sync started");
  }
  if (clockNtpStarted && !clockSyncedLogged) {
    time_t now = time(nullptr);
    if (now >= 1700000000) {
      clockSyncedLogged = true;
      Serial.println("Beijing time synchronized");
    }
  }
}

void handleBootKey() {
  const uint32_t now = millis();
  const bool pressed = (digitalRead(BOOT_KEY) == LOW);
  if (pressed != bootLastRaw) {
    bootLastRaw = pressed;
    bootLastChangeAt = now;
  }
  if ((uint32_t)(now - bootLastChangeAt) < BOOT_DEBOUNCE_MS) return;
  if (pressed && !bootKeyWasDown) {
    bootKeyWasDown = true;
  } else if (!pressed && bootKeyWasDown) {
    bootKeyWasDown = false;
    nextPage();
  }
}

// Li-ion voltage-to-percent approximation. This is NOT a fuel gauge;
// voltage is affected by load, temperature and USB charging.
static int batteryPercentFromVolts(float v) {
  static const float voltage[] = {3.30f, 3.50f, 3.60f, 3.70f, 3.75f,
                                  3.80f, 3.85f, 3.90f, 4.00f, 4.10f, 4.20f};
  static const int level[] = {0, 8, 18, 35, 48, 60, 70, 78, 88, 96, 100};
  if (v <= voltage[0]) return 0;
  for (int i = 1; i < 11; ++i) {
    if (v <= voltage[i]) {
      float t = (v - voltage[i - 1]) / (voltage[i] - voltage[i - 1]);
      return constrain((int)lroundf(level[i - 1] + t * (level[i] - level[i - 1])), 0, 100);
    }
  }
  return 100;
}

// Five discrete bars: 1..20%=1, 21..40%=2, ..., 81..100%=5.
// Color thresholds: <=10 red; <=20 orange; <=60 yellow; >60 white.
// This shows estimated battery state from ADC voltage, not precise fuel gauge.
static lv_color_t batteryColor(int percent) {
  if (percent <= 10) return lv_color_hex(0xFF4141);
  if (percent <= 20) return lv_color_hex(0xFF981F);
  if (percent <= 60) return lv_color_hex(0xFFD54A);
  return lv_color_white();
}

// The widget uses LVGL's TOP layer, so it persists when BOOT switches pages.
// Only the battery symbol is displayed: no numerical percentage.
static void waterBatteryVisibilityEvent(lv_event_t *event) {
  const bool hide = lv_event_get_code(event) == LV_EVENT_SCREEN_LOAD_START;
  // Restore after the outgoing water-page animation, avoiding overlap with its
  // count button. Ignore an old unload if navigation already targets water again.
  if (!hide && currentPage < pageCount && pages[currentPage] == waterPage) return;
  if (hide) {
    lv_obj_add_flag(batteryOutline, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(batteryTerminal, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(batteryOutline, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(batteryTerminal, LV_OBJ_FLAG_HIDDEN);
  }
}

void createBatteryOverlay() {
  lv_obj_t *top = lv_disp_get_layer_top(lv_disp_get_default());

  batteryOutline = lv_obj_create(top);
  lv_obj_set_size(batteryOutline, 31, 16);
  lv_obj_align(batteryOutline, LV_ALIGN_TOP_RIGHT, -10, 7);
  lv_obj_set_style_bg_opa(batteryOutline, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_color(batteryOutline, lv_color_white(), 0);
  lv_obj_set_style_border_width(batteryOutline, 2, 0);
  lv_obj_set_style_radius(batteryOutline, 3, 0);
  lv_obj_set_style_pad_all(batteryOutline, 0, 0);
  lv_obj_clear_flag(batteryOutline, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

  // Inner usable region is approx 25px wide: 5 bars of width 3 + 2px spaces.
  for (int i = 0; i < 5; ++i) {
    batteryBars[i] = lv_obj_create(batteryOutline);
    lv_obj_set_pos(batteryBars[i], 3 + i * 5, 3);
    lv_obj_set_size(batteryBars[i], 3, 6);
    lv_obj_set_style_bg_color(batteryBars[i], lv_color_white(), 0);
    lv_obj_set_style_bg_opa(batteryBars[i], LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(batteryBars[i], 0, 0);
    lv_obj_set_style_radius(batteryBars[i], 0, 0);
    lv_obj_set_style_pad_all(batteryBars[i], 0, 0);
    lv_obj_clear_flag(batteryBars[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
  }

  batteryTerminal = lv_obj_create(top);
  lv_obj_set_size(batteryTerminal, 3, 7);
  lv_obj_align_to(batteryTerminal, batteryOutline, LV_ALIGN_OUT_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(batteryTerminal, lv_color_white(), 0);
  lv_obj_set_style_bg_opa(batteryTerminal, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(batteryTerminal, 0, 0);
  lv_obj_set_style_pad_all(batteryTerminal, 0, 0);
  lv_obj_set_style_radius(batteryTerminal, 1, 0);
  lv_obj_clear_flag(batteryTerminal, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(waterPage, waterBatteryVisibilityEvent, LV_EVENT_SCREEN_LOAD_START, nullptr);
  lv_obj_add_event_cb(waterPage, waterBatteryVisibilityEvent, LV_EVENT_SCREEN_UNLOADED, nullptr);
}

// Sample 16 calibrated ADC readings every 30 seconds.
// GPIO1 reads ~1/3 of VBAT through the board's onboard resistor divider.
void updateBattery() {
  uint32_t now = millis();
  if (lastBatterySampleMs != 0 &&
      (uint32_t)(now - lastBatterySampleMs) < BATTERY_SAMPLE_INTERVAL_MS) return;
  lastBatterySampleMs = now ? now : 1;

  uint32_t totalMv = 0;
  for (int i = 0; i < 16; ++i) totalMv += analogReadMilliVolts(BAT_ADC);
  float vbat = (totalMv / 16.0f) * 3.0f / 1000.0f;
  if (!batteryOutline || !batteryTerminal) return;

  if (vbat < 2.7f || vbat > 4.45f) {
    lv_color_t unknown = lv_color_hex(0x888888);
    lv_obj_set_style_border_color(batteryOutline, unknown, 0);
    lv_obj_set_style_bg_color(batteryTerminal, unknown, 0);
    for (int i = 0; i < 5; ++i) lv_obj_add_flag(batteryBars[i], LV_OBJ_FLAG_HIDDEN);
    Serial.printf("Battery ADC implausible: %.2f V\n", vbat);
    return;
  }

  int pct = batteryPercentFromVolts(vbat);
  int count = pct == 0 ? 0 : (pct + 19) / 20;
  lv_color_t color = batteryColor(pct);
  lv_obj_set_style_border_color(batteryOutline, color, 0);
  lv_obj_set_style_bg_color(batteryTerminal, color, 0);
  for (int i = 0; i < 5; ++i) {
    lv_obj_set_style_bg_color(batteryBars[i], color, 0);
    if (i < count) lv_obj_clear_flag(batteryBars[i], LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(batteryBars[i], LV_OBJ_FLAG_HIDDEN);
  }
  Serial.printf("Battery: %.2f V, estimated %d%%, %d/5 bars\n", vbat, pct, count);
}

void setup() {
  // Enable battery power latch immediately
  // 保持电池供电
  pinMode(BAT_EN, OUTPUT);
  digitalWrite(BAT_EN, HIGH);

  // 初始化 Power 按键
  pinMode(PWR_KEY, INPUT_PULLUP);
  pinMode(PLUS_KEY, INPUT_PULLUP);
  pinMode(BOOT_KEY, INPUT_PULLUP);
  analogReadResolution(12);
  analogSetPinAttenuation(BAT_ADC, ADC_11db);

#ifdef DEV_DEVICE_INIT
  DEV_DEVICE_INIT();
#endif

  Serial.begin(115200);
  Serial.println("Codex Mini clock pages starting...");
  Serial.printf("LVGL %d.%d.%d\n", lv_version_major(),
                lv_version_minor(), lv_version_patch());

  if (!gfx->begin()) {
    Serial.println("gfx->begin() failed!");
  }
  gfx->fillScreen(RGB565_BLACK);
  initBacklight();

  touch.setPins(SENSOR_RST, SENSOR_IRQ);
  Wire.begin(SENSOR_SDA, SENSOR_SCL);
  isTouch = touch.begin(Wire, CST816_SLAVE_ADDRESS, SENSOR_SDA, SENSOR_SCL);
  if (isTouch) {
    attachInterrupt(SENSOR_IRQ, []() { isPressed = true; }, FALLING);
  }

  lv_init();
#if LV_USE_LOG != 0
  lv_log_register_print_cb(my_print);
#endif

  screenWidth = gfx->width();
  screenHeight = gfx->height();
  bufSize = screenWidth * 40;
  disp_draw_buf = (lv_color_t *)heap_caps_malloc(
    bufSize * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
  );
  if (!disp_draw_buf) {
    disp_draw_buf = (lv_color_t *)heap_caps_malloc(
      bufSize * sizeof(lv_color_t), MALLOC_CAP_8BIT
    );
  }
  if (!disp_draw_buf) {
    Serial.println("LVGL draw buffer allocation failed!");
    return;
  }

  lv_disp_draw_buf_init(&draw_buf, disp_draw_buf, nullptr, bufSize);
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = screenWidth;
  disp_drv.ver_res = screenHeight;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  if (isTouch) {
    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = my_touchpad_read;
    touchIndev = lv_indev_drv_register(&indev_drv);
  } else {
    Serial.println("Touch controller not detected");
  }

  create_codex_ui();
  initAudioSettings();
  initPages();
  createClockAudioControl();
  createClockMiniTimer();
  createBatteryOverlay();
  updateBattery();

  alarmAudioReady = initAlarmAudio();
  xTaskCreate(alarmTask, "codex-alarm", 4096, nullptr, 1, nullptr);

  // LVGL 8.3 performance monitor (FPS/CPU) is drawn on system layer.
  // Hide that layer so neither Quota nor Clock displays the diagnostic overlay.
  lv_obj_add_flag(lv_disp_get_layer_sys(lv_disp_get_default()), LV_OBJ_FLAG_HIDDEN);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  startWeatherWorker();
  lastWifiAttemptMs = millis();
  showStatus("Connecting WiFi...");
  Serial.println("Setup done");
  reportUiMemory();
}

void handlePowerKey() {
  unsigned long now = millis();
  bool rawPressed = (digitalRead(PWR_KEY) == LOW);

  // 1. 检测原始按键电平变化
  if (rawPressed != lastRawPowerKey) {
    lastPowerKeyChangeAt = now;
    lastRawPowerKey = rawPressed;
  }

  // 2. 等待按键状态稳定 30ms
  if (now - lastPowerKeyChangeAt < POWER_DEBOUNCE_MS) {
    return;
  }

  // 3. 确认按下
  if (rawPressed && !powerKeyWasDown) {
    powerKeyWasDown = true;
    powerKeyDownAt = now;
    longPressTriggered = false;
  }

  // 4. 长按 2 秒，只执行一次关机
  if (rawPressed && powerKeyWasDown &&
      !longPressTriggered &&
      now - powerKeyDownAt >= POWER_LONG_PRESS_MS) {

    longPressTriggered = true;
    digitalWrite(BAT_EN, LOW);
    return;
  }

  // 5. 确认松开
  if (!rawPressed && powerKeyWasDown) {
    powerKeyWasDown = false;

    // 长按关机后，不再触发单击
    if (!longPressTriggered) {
      screenOn = !screenOn;
      applyBacklight();
    }
  }
}

void handlePlusKey() {
  unsigned long now = millis();
  bool pressed = (digitalRead(PLUS_KEY) == LOW);

  // 检测电平变化
  if (pressed != plusLastRaw) {
    plusLastRaw = pressed;
    plusLastChangeAt = now;
  }

  // 30ms 防抖
  if (now - plusLastChangeAt < PLUS_DEBOUNCE_MS) {
    return;
  }

  // 确认按下
  if (pressed && !plusKeyWasDown) {
    plusKeyWasDown = true;
    plusPressedPage = currentPage;
    clockKeyGesture.press(now, currentPage == 1);
  }

  if (plusKeyWasDown && clockKeyGesture.hold(now, currentPage == 1)) {
    clockToggleGlobalMute();
  }

  // 确认松开：单击刷新一次
  if (!pressed && plusKeyWasDown) {
    plusKeyWasDown = false;
    if (clockKeyGesture.consumed || currentPage != plusPressedPage) return;

    if (waterModalVisible || (currentPage < pageCount && pages[currentPage] == waterPage)) {
      waterMarkDrank();
      return;
    }

    if (currentPage < pageCount && pages[currentPage] == focusPage) {
      if (focusFinished) { focusFinished = false; focusShowState(); }
      else focusTogglePause();
      return;
    }

    // Weather KEY requests the existing worker; no HTTP work on the UI thread.
    if (currentPage < pageCount && pages[currentPage] == weatherPage) {
      requestWeatherRefresh();
      weatherRefreshUI(nullptr);
      return;
    }

    // Clock retains its original brightness shortcut.
    if (currentPage < pageCount && currentPage == 1) {
      cycleBrightness();
      return;
    }

    // On the Codex quota page, +/KEY retains Codex refresh.
    if (!refreshRequested) {
      refreshRequested = true;
      showStatus("Refresh requested...");
      Serial.println("PLUS key: refresh requested");
    }
  }
}

void loop() {
  lv_timer_handler();
  if (pendingSwipe) {
    const int8_t direction = pendingSwipe;
    pendingSwipe = 0;
    if (!waterModalVisible) changePage(direction);
  }

  handlePowerKey();
  handlePlusKey();
  handleBootKey();

  focusTick();
  waterTick();
  clockMiniTick();
  // Optional USB serial speaker self-test: send 'b' to play three beeps.
  if (Serial.available()) {
    char cmd = (char)Serial.read();
    if (cmd == 'p' || cmd == 'P') reportUiMemory();
    if (cmd == 'n' || cmd == 'N') nextPage(); // same navigation as BOOT, for bounded USB checks
    if (cmd == 'b' || cmd == 'B') {
      // Diagnostic ignores per-page mute/count, while retaining global mute.
      Serial.println("[SERIAL] Received b: speaker self-test (3 beeps)");
      alarmBeepCountToPlay = 3;
      alarmRequest = true;
    }
  }
  handleClockSync();
  handleNetwork();
  updateBattery();

  delay(5);
}
