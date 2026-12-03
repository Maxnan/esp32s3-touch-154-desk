#pragma once
#include "MiniTimerAssets.h"

static lv_obj_t *clockMiniButton = nullptr;
static lv_obj_t *clockMiniTitle = nullptr;
static lv_obj_t *clockMiniTime = nullptr;
static lv_obj_t *clockMiniPauseBars[2] = {};
static ClockTimerSource clockMiniRenderedSource = ClockTimerSource::None;
static uint32_t clockMiniRenderedSeconds = UINT32_MAX;
static bool clockMiniRenderedPaused = false;

static uint32_t clockMiniFocusLeft(uint32_t now) {
  if (!focusActive || focusFinished) return 0;
  if (focusPaused) return focusRemainMs;
  const uint32_t elapsed = now - focusResumedAtMs;
  return elapsed >= focusRemainMs ? 0 : focusRemainMs - elapsed;
}

static bool clockMiniWaterValid(uint32_t now) {
  return waterSchedule.active() && !waterSchedule.temporaryPaused && waterTimer.running &&
         !waterTimer.pending && !waterSchedule.noMoreThisSlot(now) && waterTimer.left(now) > 0;
}

static void clockMiniClaim(ClockTimerSource source) {
  const uint32_t now = millis();
  const bool focusValid = clockMiniFocusLeft(now) > 0;
  const bool waterValid = clockMiniWaterValid(now);
  clockTimerSlot.retain(focusValid, waterValid);
  if ((source == ClockTimerSource::Focus && focusValid) ||
      (source == ClockTimerSource::Water && waterValid)) clockTimerSlot.claim(source);
}

static void clockMiniStop(ClockTimerSource source) {
  clockTimerSlot.release(source);
}

static void clockMiniTick() {
  if (!clockMiniButton) return;
  const uint32_t now = millis();
  const uint32_t focusLeft = clockMiniFocusLeft(now);
  clockTimerSlot.retain(focusLeft > 0, clockMiniWaterValid(now));
  const ClockTimerSource owner = clockTimerSlot.owner;
  const bool reserveWeatherRow = owner != ClockTimerSource::None;
  if (reserveWeatherRow != clockMiniWeatherRowReserved) {
    clockMiniWeatherRowReserved = reserveWeatherRow;
    weatherRefreshUI(nullptr);
  }
  if (owner == ClockTimerSource::None) {
    if (!lv_obj_has_flag(clockMiniButton, LV_OBJ_FLAG_HIDDEN))
      lv_obj_add_flag(clockMiniButton, LV_OBJ_FLAG_HIDDEN);
    clockMiniRenderedSource = owner;
    return;
  }
  const uint32_t left = owner == ClockTimerSource::Focus ? focusLeft : waterTimer.left(now);
  const uint32_t seconds = (left + 999) / 1000;
  const bool paused = owner == ClockTimerSource::Focus && focusPaused;
  if (owner == clockMiniRenderedSource && seconds == clockMiniRenderedSeconds &&
      paused == clockMiniRenderedPaused) return;
  clockMiniRenderedSource = owner;
  clockMiniRenderedSeconds = seconds;
  clockMiniRenderedPaused = paused;
  const uint32_t color = owner == ClockTimerSource::Focus ? FOCUS_COLOR_ACCENT : WATER_ACCENT;
  lv_img_set_src(clockMiniTitle, owner == ClockTimerSource::Focus ? &mini_focus_img : &mini_water_img);
  lv_obj_set_style_img_recolor(clockMiniTitle, lv_color_hex(color), 0);
  // 2px compensates for the alpha mask's top padding versus Montserrat's ascent.
  lv_obj_align(clockMiniTitle, LV_ALIGN_TOP_MID, paused ? -4 : 0, 2);
  for (lv_obj_t *bar : clockMiniPauseBars) {
    if (paused) lv_obj_clear_flag(bar, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
  }
  lv_obj_set_style_text_color(clockMiniTime, lv_color_hex(color), 0);
  char text[24];
  snprintf(text, sizeof(text), "%02lu:%02lu",
           (unsigned long)(seconds / 60), (unsigned long)(seconds % 60));
  lv_label_set_text(clockMiniTime, text);
  lv_obj_align(clockMiniTime, LV_ALIGN_TOP_MID, 0, 18);
  if (lv_obj_has_flag(clockMiniButton, LV_OBJ_FLAG_HIDDEN))
    lv_obj_clear_flag(clockMiniButton, LV_OBJ_FLAG_HIDDEN);
}

static void clockMiniClick(lv_event_t *) {
  clockMiniTick(); // a timer may have ended between the press and release
  lv_obj_t *target = clockTimerSlot.owner == ClockTimerSource::Focus ? focusPage :
                     clockTimerSlot.owner == ClockTimerSource::Water ? waterPage : nullptr;
  if (!target) return;
  for (uint8_t i = 0; i < pageCount; ++i) {
    if (pages[i] == target) { jumpToPage(i, true); break; }
  }
}

static void createClockMiniTimer() {
  // The existing clock/weather/date/dots do not move. Only this blank region
  // is used: x=150..239, y=182..229. Name and weather are both 14px, aligned by ink.
  // Digits remain 24px. Weather only folds long summaries within its own area.
  clockMiniButton = lv_btn_create(pages[1]);
  lv_obj_set_pos(clockMiniButton, 150, 182);
  lv_obj_set_size(clockMiniButton, 90, 48);
  lv_obj_set_style_bg_opa(clockMiniButton, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(clockMiniButton, 0, 0);
  lv_obj_set_style_shadow_width(clockMiniButton, 0, 0);
  lv_obj_set_style_pad_all(clockMiniButton, 0, 0);
  lv_obj_clear_flag(clockMiniButton, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(clockMiniButton, clockMiniClick, LV_EVENT_CLICKED, nullptr);
  clockMiniTitle = focusImage(clockMiniButton, &mini_focus_img, FOCUS_COLOR_ACCENT, 0, 2);
  clockMiniPauseBars[0] = weatherBox(clockMiniButton, 56, 6, 2, 8, FOCUS_COLOR_ACCENT);
  clockMiniPauseBars[1] = weatherBox(clockMiniButton, 60, 6, 2, 8, FOCUS_COLOR_ACCENT);
  for (lv_obj_t *bar : clockMiniPauseBars) lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
  clockMiniTime = weatherText(clockMiniButton, "00:00", 0, 18, &lv_font_montserrat_24);
  lv_obj_add_flag(clockMiniButton, LV_OBJ_FLAG_HIDDEN);
  clockMiniTick();
}
