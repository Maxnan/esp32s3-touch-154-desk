#pragma once

// Keep the codec at its verified setting; scale generated PCM instead of
// touching the I2C bus from the audio worker. High equals the previous volume.
static constexpr int16_t AUDIO_LEVEL_AMPLITUDES[] = {1400, 2800, 5500};
static constexpr uint8_t normalizedAudioLevel(uint8_t level) {
  return level < 3 ? level : 0;
}
static constexpr int16_t audioAmplitude(uint8_t level) {
  return AUDIO_LEVEL_AMPLITUDES[normalizedAudioLevel(level)];
}
static_assert(audioAmplitude(0) < audioAmplitude(1) &&
              audioAmplitude(1) < audioAmplitude(2), "Volume levels must increase");
static_assert(audioAmplitude(2) == 5500 && audioAmplitude(255) == 1400,
              "Volume must not exceed the previously verified amplitude");

static Preferences audioPrefs;
static bool audioPrefsReady = false;
static std::atomic<uint8_t> sharedAudioLevel{0};
static std::atomic<bool> globalAudioMuted{false};

static constexpr bool reminderAudible(bool globalMuted, bool localEnabled) {
  return !globalMuted && localEnabled;
}
static_assert(!reminderAudible(true, true) && !reminderAudible(true, false) &&
              !reminderAudible(false, false) && reminderAudible(false, true),
              "Global mute must take priority over local reminder switches");

// Captures where KEY was pressed, so changing pages while holding KEY cannot
// turn a clock long press into an action on another page.
struct ClockKeyGesture {
  uint32_t pressedAt = 0;
  bool eligible = false;
  bool consumed = false;
  constexpr void press(uint32_t now, bool onClock) {
    pressedAt = now; eligible = onClock; consumed = false;
  }
  constexpr bool hold(uint32_t now, bool onClock) {
    if (eligible && onClock && !consumed && uint32_t(now - pressedAt) >= 800) {
      consumed = true;
      return true;
    }
    return false;
  }
};
constexpr bool clockKeyChecks() {
  ClockKeyGesture key;
  key.press(100, true);
  if (key.hold(899, true) || key.consumed || !key.hold(900, true) ||
      !key.consumed || key.hold(2000, true)) return false;
  key.press(2100, false);
  if (key.hold(3000, true)) return false;
  key.press(3100, true);
  if (key.hold(4000, false)) return false;
  key.press(0xFFFFFF00u, true);
  return !key.hold(543, true) && key.hold(544, true);
}
static_assert(clockKeyChecks(), "Clock KEY long/short press check failed");
static ClockKeyGesture clockKeyGesture;

static void initAudioSettings() {
  audioPrefsReady = audioPrefs.begin("codex-audio", false);
  if (audioPrefsReady) {
    // Switch once to the newly requested level-1 default, then retain edits.
    if (audioPrefs.getUChar("scheme", 0) != 2) {
      audioPrefs.putUChar("volume", 0);
      audioPrefs.putUChar("scheme", 2);
    }
    sharedAudioLevel = normalizedAudioLevel(audioPrefs.getUChar("volume", 0));
    globalAudioMuted = audioPrefs.getBool("global-mute", false);
    focusSoundEnabled = audioPrefs.getBool("focus-sound", true);
  }
  Serial.printf("[AUDIO] Saved volume %u/3, focus sound %s\n",
                unsigned(sharedAudioLevel.load() + 1), focusSoundEnabled ? "on" : "off");
}

static void toggleGlobalAudioMute() {
  const bool muted = !globalAudioMuted.load();
  globalAudioMuted = muted;
  if (audioPrefsReady) audioPrefs.putBool("global-mute", muted);
  Serial.printf("[AUDIO] Global mute %s\n", muted ? "on" : "off");
}

static void cycleAudioVolume() {
  const uint8_t next = (sharedAudioLevel.load() + 1) % 3;
  sharedAudioLevel = next;
  if (audioPrefsReady) audioPrefs.putUChar("volume", next);
  Serial.printf("[AUDIO] Volume %u/3\n", unsigned(next + 1));
}
