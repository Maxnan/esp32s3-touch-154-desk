#pragma once
#include <sys/time.h>
#include "WaterSchedule.h"
#include "WaterAssets.h"

static constexpr uint32_t WATER_BG = 0x101E2B;
static constexpr uint32_t WATER_PANEL = 0x203B4C;
static constexpr uint32_t WATER_ACCENT = 0x7BCDF6;
static constexpr uint32_t WATER_MUTED = 0xB2C7D8;
static constexpr uint16_t WATER_INTERVALS[] = {15, 30, 45, 60};
static Preferences waterPrefs;
static bool waterPrefsReady = false;
static bool waterSoundEnabled = true;
static uint8_t waterBeepCount = 1;
static constexpr uint8_t nextWaterBeepCount(uint8_t count) {
  return count >= 1 && count < 3 ? count + 1 : 1;
}
static_assert(nextWaterBeepCount(1) == 2 && nextWaterBeepCount(2) == 3 &&
              nextWaterBeepCount(3) == 1 && nextWaterBeepCount(0) == 1 &&
              nextWaterBeepCount(255) == 1, "Water beep selection check failed");
static uint8_t waterIntervalIndex = 3;
static ScheduledWaterReminder waterSchedule;
static WaterTimer &waterTimer = waterSchedule.timer;
static lv_obj_t *waterPage = nullptr;
static lv_obj_t *waterOverlay = nullptr;
static lv_obj_t *waterRemainingLabel = nullptr;
static lv_obj_t *waterStatusImage = nullptr;
static lv_obj_t *waterPauseImage = nullptr;
static lv_obj_t *waterSoundImage = nullptr;
static lv_obj_t *waterBeepLabel = nullptr;
static lv_obj_t *waterMasterSwitch = nullptr;
static lv_obj_t *waterPauseButton = nullptr;
static lv_obj_t *waterDrankButton = nullptr;
static lv_obj_t *waterIntervalButtons[4] = {};
static lv_obj_t *waterIntervalNumbers[4] = {};
static lv_obj_t *waterIntervalUnits[4] = {};
static uint32_t waterLastSecond = UINT32_MAX;
static bool waterAlertAnnounced = false;
static int waterLastUiState = -1;

static uint32_t waterDuration() {
  return uint32_t(WATER_INTERVALS[waterIntervalIndex]) * 60000UL;
}

static lv_obj_t *waterImage(lv_obj_t *parent, const lv_img_dsc_t *asset, uint32_t color) {
  lv_obj_t *image = focusImage(parent, asset, color, 0, 0);
  lv_obj_center(image);
  return image;
}

static lv_obj_t *waterButton(lv_obj_t *parent, int x, int y, int w, int h,
                              bool primary, lv_event_cb_t callback, void *arg = nullptr) {
  lv_obj_t *button = lv_btn_create(parent);
  lv_obj_set_pos(button, x, y);
  lv_obj_set_size(button, w, h);
  lv_obj_set_style_bg_color(button, lv_color_hex(primary ? WATER_ACCENT : WATER_PANEL), 0);
  lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(button, 0, 0);
  lv_obj_set_style_shadow_width(button, 0, 0);
  lv_obj_set_style_pad_all(button, 0, 0);
  lv_obj_set_style_radius(button, 10, 0);
  lv_obj_clear_flag(button, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, arg);
  return button;
}

static void waterHideAlert() {
  waterModalVisible = false;
  if (waterOverlay) lv_obj_add_flag(waterOverlay, LV_OBJ_FLAG_HIDDEN);
}

static void waterScheduleSync() {
  struct timeval wallClock = {};
  gettimeofday(&wallClock, nullptr);
  const time_t wall = wallClock.tv_sec;
  static time_t lastWall = -1;
  static int32_t day = 0;
  static uint32_t seconds = 0;
  static bool valid = false;
  if (wall != lastWall) {
    lastWall = wall;
    struct tm local = {};
    valid = wall >= 1700000000 && localtime_r(&wall, &local) != nullptr;
    if (valid) {
      day = (local.tm_year + 1900) * 366 + local.tm_yday;
      seconds = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
    }
  }
  const int64_t previousSlot = waterSchedule.slotKey;
  waterSchedule.update(millis(), valid, day, seconds, wallClock.tv_usec / 1000);
  if (!waterSchedule.active() || waterSchedule.temporaryPaused || waterTimer.pending ||
      waterSchedule.noMoreThisSlot(millis())) clockMiniStop(ClockTimerSource::Water);
  else if (previousSlot != waterSchedule.slotKey) clockMiniClaim(ClockTimerSource::Water);
  if (!waterTimer.pending) waterAlertAnnounced = false;
}

static int waterViewState() {
  return (waterSchedule.enabled ? 1 : 0) | (waterSchedule.timeReady ? 2 : 0) |
         (waterSchedule.active() ? 4 : 0) | (waterSchedule.temporaryPaused ? 8 : 0) |
         (waterTimer.pending ? 16 : 0) | (waterSchedule.noMoreThisSlot(millis()) ? 32 : 0);
}

static void waterUpdateView() {
  if (!waterPage) return;
  const uint32_t seconds = (waterTimer.left(millis()) + 999) / 1000;
  const int state = waterViewState();
  if (seconds != waterLastSecond || state != waterLastUiState) {
    waterLastSecond = seconds;
    char text[12];
    if (waterSchedule.active() && !waterSchedule.noMoreThisSlot(millis()))
      snprintf(text, sizeof(text), "%02lu:%02lu", (unsigned long)(seconds / 60),
               (unsigned long)(seconds % 60));
    else snprintf(text, sizeof(text), "--:--");
    lv_label_set_text(waterRemainingLabel, text);
    lv_obj_align(waterRemainingLabel, LV_ALIGN_TOP_MID, 0, 64);
  }
  waterLastUiState = state;
  const lv_img_dsc_t *status = !waterSchedule.enabled ? &water_disabled_img :
      !waterSchedule.timeReady ? &water_clock_img :
      !waterSchedule.active() ? &water_outside_img :
      waterSchedule.temporaryPaused ? &water_paused_img :
      waterSchedule.noMoreThisSlot(millis()) ? &water_finished_img :
      waterTimer.pending ? &water_waiting_img : &water_until_img;
  lv_img_set_src(waterStatusImage, status);
  lv_obj_align(waterStatusImage, LV_ALIGN_TOP_MID, 0, 48);
  lv_img_set_src(waterPauseImage, waterSchedule.temporaryPaused ? &water_resume_img : &water_pause_img);
  lv_obj_center(waterPauseImage);
  if (waterSchedule.enabled) lv_obj_add_state(waterMasterSwitch, LV_STATE_CHECKED);
  else lv_obj_clear_state(waterMasterSwitch, LV_STATE_CHECKED);
  if (waterSchedule.active()) {
    lv_obj_clear_state(waterPauseButton, LV_STATE_DISABLED);
    lv_obj_clear_state(waterDrankButton, LV_STATE_DISABLED);
  } else {
    lv_obj_add_state(waterPauseButton, LV_STATE_DISABLED);
    lv_obj_add_state(waterDrankButton, LV_STATE_DISABLED);
  }
  lv_img_set_src(waterSoundImage, reminderAudible(globalAudioMuted.load(), waterSoundEnabled)
                 ? &speaker_on_img : &speaker_off_img);
  lv_obj_center(waterSoundImage);
  char beeps[2] = {char('0' + waterBeepCount), '\0'};
  lv_label_set_text(waterBeepLabel, beeps);
  lv_obj_center(waterBeepLabel);
  for (uint8_t i = 0; i < 4; ++i) {
    const bool selected = i == waterIntervalIndex;
    const uint32_t color = selected ? WATER_BG : WATER_MUTED;
    lv_obj_set_style_bg_color(waterIntervalButtons[i],
        lv_color_hex(selected ? WATER_ACCENT : WATER_PANEL), 0);
    lv_obj_set_style_text_color(waterIntervalNumbers[i], lv_color_hex(color), 0);
    lv_obj_set_style_text_color(waterIntervalUnits[i], lv_color_hex(color), 0);
  }
}

static void waterMarkDrank() {
  waterScheduleSync();
  if (!waterSchedule.active()) { waterHideAlert(); waterUpdateView(); return; }
  waterSchedule.confirm(millis());
  clockMiniClaim(ClockTimerSource::Water);
  waterAlertAnnounced = false;
  waterHideAlert();
  waterUpdateView();
  Serial.println("[WATER] Confirmed; next interval started");
}

static void waterDrankEvent(lv_event_t *) { waterMarkDrank(); }

static void waterLaterEvent(lv_event_t *) {
  waterScheduleSync();
  waterSchedule.snooze(millis());
  clockMiniClaim(ClockTimerSource::Water);
  waterAlertAnnounced = false;
  waterHideAlert();
  waterUpdateView();
  Serial.println("[WATER] Snoozed for 10 minutes");
}

static void waterPauseEvent(lv_event_t *) {
  waterScheduleSync();
  waterSchedule.togglePause(millis());
  if (waterSchedule.temporaryPaused) clockMiniStop(ClockTimerSource::Water);
  else clockMiniClaim(ClockTimerSource::Water);
  waterHideAlert();
  waterUpdateView();
}

static void waterIntervalEvent(lv_event_t *event) {
  waterIntervalIndex = uint8_t(uintptr_t(lv_event_get_user_data(event)));
  if (waterIntervalIndex >= 4) waterIntervalIndex = 3;
  if (waterPrefsReady) waterPrefs.putUShort("interval-min", WATER_INTERVALS[waterIntervalIndex]);
  waterScheduleSync();
  waterSchedule.setInterval(waterDuration(), millis());
  clockMiniClaim(ClockTimerSource::Water);
  waterAlertAnnounced = false;
  waterHideAlert();
  waterUpdateView();
}

static void waterMasterEvent(lv_event_t *) {
  const bool enabled = lv_obj_has_state(waterMasterSwitch, LV_STATE_CHECKED);
  if (enabled == waterSchedule.enabled) return;
  waterSchedule.setEnabled(enabled, millis());
  if (waterPrefsReady) waterPrefs.putBool("auto-enabled", enabled);
  waterScheduleSync();
  waterHideAlert();
  waterUpdateView();
  Serial.printf("[WATER] Automatic schedule %s\n", enabled ? "enabled" : "permanently paused");
}

static void waterSoundEvent(lv_event_t *event) {
  if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
  waterSoundEnabled = !waterSoundEnabled;
  if (waterPrefsReady) waterPrefs.putBool("sound", waterSoundEnabled);
  waterUpdateView();
  Serial.printf("[WATER] Local sound %s\n", waterSoundEnabled ? "on" : "muted");
}

static void waterBeepEvent(lv_event_t *) {
  waterBeepCount = nextWaterBeepCount(waterBeepCount);
  if (waterPrefsReady) waterPrefs.putUChar("beeps", waterBeepCount);
  waterUpdateView();
  Serial.printf("[WATER] Reminder beep count %u\n", unsigned(waterBeepCount));
}

static bool waterFocusHasPriority() {
  return focusFinished || (lv_scr_act() == focusPage && focusConfirm &&
         !lv_obj_has_flag(focusConfirm, LV_OBJ_FLAG_HIDDEN));
}

static void waterTick() {
  waterScheduleSync();
  if (!waterSchedule.active() || waterSchedule.temporaryPaused || !screenOn || waterFocusHasPriority()) {
    waterHideAlert(); // retain one pending reminder until it can be shown
  } else if (waterTimer.pending) {
    if (!waterModalVisible) {
      lv_obj_clear_flag(waterOverlay, LV_OBJ_FLAG_HIDDEN);
      lv_obj_move_foreground(waterOverlay);
      waterModalVisible = true;
      // Do not let a touch already in progress click through into the popup.
      if (touchIndev) lv_indev_wait_release(touchIndev);
    }
    if (!waterAlertAnnounced && !alarmPlaying && !alarmRequest) {
      if (reminderAudible(globalAudioMuted.load(), waterSoundEnabled) && alarmAudioReady) {
        alarmBeepCountToPlay = waterBeepCount;
        alarmRequest = true;
      }
      waterAlertAnnounced = true;
      Serial.println("[WATER] Reminder shown");
    }
  }
  const uint32_t seconds = (waterTimer.left(millis()) + 999) / 1000;
  if (seconds != waterLastSecond || waterViewState() != waterLastUiState) waterUpdateView();
}

static void createWaterPage() {
  waterPrefsReady = waterPrefs.begin("codex-water", false);
  if (waterPrefsReady) {
    uint16_t minutes = waterPrefs.getUShort("interval-min", 0);
    if (minutes == 0) {
      static constexpr uint16_t previousIntervals[] = {30, 45, 60, 90};
      uint8_t oldIndex = waterPrefs.getUChar("interval", 2);
      minutes = oldIndex < 4 ? previousIntervals[oldIndex] : 60;
      if (minutes > 60) minutes = 60;
      waterPrefs.putUShort("interval-min", minutes);
    }
    for (uint8_t i = 0; i < 4; ++i) if (WATER_INTERVALS[i] == minutes) waterIntervalIndex = i;
    waterSchedule.enabled = waterPrefs.getBool("auto-enabled", true);
    waterSoundEnabled = waterPrefs.getBool("sound", true);
    waterBeepCount = waterPrefs.getUChar("beeps", 1);
    if (waterBeepCount < 1 || waterBeepCount > 3) waterBeepCount = 1;
  }
  waterSchedule.setInterval(waterDuration(), millis());
  waterPage = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(waterPage, lv_color_hex(WATER_BG), 0);
  lv_obj_set_style_bg_opa(waterPage, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(waterPage, 0, 0);
  lv_obj_set_style_pad_all(waterPage, 0, 0);
  lv_obj_clear_flag(waterPage, LV_OBJ_FLAG_SCROLLABLE);
  weatherText(waterPage, LV_SYMBOL_TINT, 12, 14, &lv_font_montserrat_16, WATER_ACCENT);
  lv_obj_t *title = focusImage(waterPage, &water_title_img, WATER_ACCENT, 35, 13);
  (void)title;
  waterMasterSwitch = lv_switch_create(waterPage);
  lv_obj_set_pos(waterMasterSwitch, 112, 10);
  lv_obj_set_size(waterMasterSwitch, 32, 20);
  lv_obj_set_ext_click_area(waterMasterSwitch, 3);
  lv_obj_set_style_bg_color(waterMasterSwitch, lv_color_hex(WATER_PANEL), LV_PART_MAIN);
  lv_obj_set_style_bg_color(waterMasterSwitch, lv_color_hex(WATER_ACCENT), LV_PART_INDICATOR | LV_STATE_CHECKED);
  lv_obj_add_event_cb(waterMasterSwitch, waterMasterEvent, LV_EVENT_VALUE_CHANGED, nullptr);
  focusImage(waterPage, &water_auto_img, WATER_MUTED, 116, 33);
  // Keep the visual at (194,2), 36x36, with 8px separation from the speaker.
  // A transparent 48x46 target reaches the physical right edge without overlap.
  lv_obj_t *sound = waterButton(waterPage, 150, 2, 36, 36, false, waterSoundEvent);
  lv_obj_set_ext_click_area(sound, 2);
  waterSoundImage = waterImage(sound, &speaker_on_img, WATER_MUTED);
  lv_obj_t *beepButton = waterButton(waterPage, 192, 0, 48, 46, false, waterBeepEvent);
  lv_obj_set_style_bg_opa(beepButton, LV_OPA_TRANSP, 0);
  lv_obj_t *beepFace = weatherBox(beepButton, 2, 2, 36, 36, WATER_PANEL, 10);
  waterBeepLabel = weatherText(beepFace, "1", 0, 0, &lv_font_montserrat_16, WATER_MUTED);
  lv_obj_center(waterBeepLabel);
  waterStatusImage = focusImage(waterPage, &water_until_img, WATER_MUTED, 0, 48);
  waterRemainingLabel = weatherText(waterPage, "60:00", 0, 64, &lv_font_montserrat_40);
  lv_obj_t *scheduleLabel = weatherText(waterPage, "09:30-11:30  14:00-18:30", 0, 110,
                                        &lv_font_montserrat_12, WATER_MUTED);
  lv_obj_align(scheduleLabel, LV_ALIGN_TOP_MID, 0, 110);
  for (uint8_t i = 0; i < 4; ++i) {
    lv_obj_t *b = waterButton(waterPage, 14 + 54 * i, 129, 48, 44, i == 2,
                             waterIntervalEvent, (void *)(uintptr_t)i);
    waterIntervalButtons[i] = b;
    char text[4]; snprintf(text, sizeof(text), "%u", WATER_INTERVALS[i]);
    waterIntervalNumbers[i] = weatherText(b, text, 1, 12, &lv_font_montserrat_16);
    waterIntervalUnits[i] = weatherText(b, "min", 23, 15, &lv_font_montserrat_12);
  }
  waterPauseButton = waterButton(waterPage, 14, 178, 102, 44, false, waterPauseEvent);
  waterPauseImage = waterImage(waterPauseButton, &water_pause_img, 0xF4F8FC);
  waterDrankButton = waterButton(waterPage, 124, 178, 102, 44, true, waterDrankEvent);
  waterImage(waterDrankButton, &water_drank_img, WATER_BG);
  registerPage(waterPage);

  // A single, persistent TOP-layer modal receives touches on every page.
  waterOverlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(waterOverlay, 240, 240);
  lv_obj_set_pos(waterOverlay, 0, 0);
  lv_obj_set_style_pad_all(waterOverlay, 0, 0);
  lv_obj_set_style_border_width(waterOverlay, 0, 0);
  lv_obj_set_style_radius(waterOverlay, 0, 0);
  lv_obj_set_style_bg_color(waterOverlay, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(waterOverlay, LV_OPA_70, 0);
  lv_obj_clear_flag(waterOverlay, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(waterOverlay, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t *dialog = weatherBox(waterOverlay, 11, 40, 218, 160, WATER_BG, 14);
  lv_obj_set_style_border_width(dialog, 1, 0);
  lv_obj_set_style_border_color(dialog, lv_color_hex(WATER_ACCENT), 0);
  lv_obj_t *drop = weatherText(dialog, LV_SYMBOL_TINT, 0, 12, &lv_font_montserrat_28, WATER_ACCENT);
  lv_obj_align(drop, LV_ALIGN_TOP_MID, 0, 12);
  lv_obj_t *alert = focusImage(dialog, &water_alert_img, 0xF4F8FC, 0, 49);
  lv_obj_align(alert, LV_ALIGN_TOP_MID, 0, 49);
  lv_obj_t *message = focusImage(dialog, &water_message_img, WATER_MUTED, 0, 81);
  lv_obj_align(message, LV_ALIGN_TOP_MID, 0, 81);
  lv_obj_t *later = waterButton(dialog, 9, 105, 95, 44, false, waterLaterEvent);
  waterImage(later, &water_later_img, 0xF4F8FC);
  lv_obj_t *confirm = waterButton(dialog, 112, 105, 95, 44, true, waterDrankEvent);
  waterImage(confirm, &water_drank_img, WATER_BG);
  waterHideAlert();
  waterScheduleSync();
  waterUpdateView();
  Serial.printf("[WATER] Ready: %u min, auto %s, daily 09:30-11:30 / 14:00-18:30\n",
                WATER_INTERVALS[waterIntervalIndex], waterSchedule.enabled ? "on" : "off");
}
