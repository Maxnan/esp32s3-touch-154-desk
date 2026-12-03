#pragma once
#include "AudioIcons.h"

static lv_obj_t *clockAudioImage = nullptr;
static void updateClockAudioIcon() {
  if (!clockAudioImage) return;
  static const lv_img_dsc_t *icons[] = {&audio_low_img, &audio_medium_img, &audio_high_img};
  lv_img_set_src(clockAudioImage, globalAudioMuted ? &audio_muted_img :
                 icons[normalizedAudioLevel(sharedAudioLevel.load())]);
  lv_obj_center(clockAudioImage);
}

static void clockAudioClick(lv_event_t *) {
  cycleAudioVolume(); // mute remains controlled exclusively by clock KEY hold
  updateClockAudioIcon();
}

static void clockToggleGlobalMute() {
  toggleGlobalAudioMute();
  updateClockAudioIcon();
  focusUpdateSoundUI();
  waterUpdateView();
}

static void createClockAudioControl() {
  lv_obj_t *button = lv_btn_create(pages[1]);
  lv_obj_set_pos(button, 150, 0);
  lv_obj_set_size(button, 44, 34);
  lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(button, 0, 0);
  lv_obj_set_style_shadow_width(button, 0, 0);
  lv_obj_set_style_pad_all(button, 0, 0);
  lv_obj_clear_flag(button, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(button, clockAudioClick, LV_EVENT_CLICKED, nullptr);
  clockAudioImage = focusImage(button, &audio_low_img, 0xFFFFFF, 0, 0);
  updateClockAudioIcon();
}
