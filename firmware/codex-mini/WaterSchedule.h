#pragma once
#include "WaterTimer.h"

// Every day, in the same local time used by the clock: [09:30,11:30), [14:00,18:30).
static constexpr int waterWorkSlot(uint32_t seconds) {
  return seconds >= (9 * 60 + 30) * 60 && seconds < (11 * 60 + 30) * 60 ? 0 :
         seconds >= 14 * 3600 && seconds < (18 * 60 + 30) * 60 ? 1 : -1;
}

struct ScheduledWaterReminder {
  WaterTimer timer;
  uint32_t intervalMs = 3600000;
  bool enabled = true;
  bool timeReady = false;
  bool temporaryPaused = false;
  int64_t slotKey = -1;
  uint32_t windowEndsAt = 0;

  constexpr bool active() const { return enabled && timeReady && slotKey >= 0; }
  constexpr bool noMoreThisSlot(uint32_t now) const {
    const int32_t toEnd = int32_t(windowEndsAt - now);
    return active() && !temporaryPaused && !timer.pending &&
           (toEnd <= 0 || timer.left(now) >= uint32_t(toEnd));
  }

  constexpr void update(uint32_t now, bool validTime, int32_t day, uint32_t seconds,
                        uint16_t millisecond = 0) {
    timeReady = validTime;
    const int slot = validTime ? waterWorkSlot(seconds) : -1;
    const uint32_t secondsToEnd = slot == 0 ? 41400 - seconds : slot == 1 ? 66600 - seconds : 0;
    windowEndsAt = now + (secondsToEnd ? secondsToEnd * 1000UL - millisecond : 0);
    if (!enabled || slot < 0) {
      timer.pause(now); // clears pending alerts at lunch/end of day or loss of time
      slotKey = -1;
      temporaryPaused = false;
      return;
    }
    const int64_t key = int64_t(day) * 2 + slot;
    if (key != slotKey) {
      slotKey = key;
      temporaryPaused = false;
      timer.start(intervalMs, now);
    } else if (!temporaryPaused) timer.tick(now);
  }

  constexpr void setEnabled(bool value, uint32_t now) {
    if (enabled == value) return;
    enabled = value;
    timer.pause(now);
    slotKey = -1;
    temporaryPaused = false;
  }

  constexpr void setInterval(uint32_t duration, uint32_t now) {
    intervalMs = duration;
    if (active() && !temporaryPaused) timer.start(duration, now);
    else { timer.remaining = duration; timer.running = false; timer.pending = false; }
  }

  constexpr void confirm(uint32_t now) {
    if (!active()) return; // KEY/confirm must never override the persistent master switch
    temporaryPaused = false;
    timer.start(intervalMs, now);
  }

  constexpr void snooze(uint32_t now) {
    if (!active()) return;
    temporaryPaused = false;
    timer.start(600000, now);
  }

  constexpr void togglePause(uint32_t now) {
    if (!active()) return;
    if (!temporaryPaused) timer.pause(now);
    else if (timer.remaining == 0) timer.start(intervalMs, now);
    else timer.resume(now);
    temporaryPaused = !temporaryPaused;
  }
};

static_assert(waterWorkSlot(34199) == -1 && waterWorkSlot(34200) == 0 &&
              waterWorkSlot(41399) == 0 && waterWorkSlot(41400) == -1 &&
              waterWorkSlot(50399) == -1 && waterWorkSlot(50400) == 1 &&
              waterWorkSlot(66599) == 1 && waterWorkSlot(66600) == -1,
              "Water work-window boundary check failed");

constexpr bool waterScheduleChecks() {
  ScheduledWaterReminder s;
  s.setInterval(900000, 0);
  s.update(0, false, 0, 34200);
  if (s.active() || s.timer.running) return false;
  s.update(1000, true, 7, 34200);
  if (!s.active() || s.timer.left(1000) != 900000) return false;
  s.update(901000, true, 7, 35100);
  if (!s.timer.pending) return false;
  s.confirm(901000);
  if (s.timer.pending || s.timer.left(901000) != 900000) return false;
  s.togglePause(902000);
  s.update(1000000, true, 7, 36000);
  if (s.timer.running || !s.temporaryPaused || s.timer.left(1000000) != 899000) return false;
  s.update(2000000, true, 7, 41400);
  if (s.active() || s.timer.pending || s.timer.running) return false;
  s.update(3000000, true, 7, 50400);
  if (s.temporaryPaused || !s.timer.running || s.timer.left(3000000) != 900000) return false;
  s.setEnabled(false, 3000001);
  s.update(4000000, true, 8, 34200);
  s.confirm(4000000);
  s.snooze(4000000);
  if (s.active() || s.timer.running || s.timer.pending) return false;
  s.setEnabled(true, 4000001);
  s.update(4000001, true, 8, 34200);
  if (!s.timer.running || s.timer.left(4000001) != 900000) return false;
  s.update(5000000, true, 8, 66300);
  s.snooze(5000000);
  if (s.timer.left(5000000) != 600000 || !s.noMoreThisSlot(5000000)) return false;
  s.update(5300000, true, 8, 66600); // a snooze must not ring after work
  if (s.active() || s.timer.pending || s.timer.running) return false;
  s.update(6000000, true, 9, 34200);
  if (!s.timer.running || s.timer.left(6000000) != 900000) return false;
  s.update(6001000, false, 9, 34200);
  return !s.active() && !s.timer.pending && !s.timer.running;
}
static_assert(waterScheduleChecks(), "Water daily schedule regression check failed");

constexpr bool waterEndOfWindowChecks() {
  ScheduledWaterReminder s;
  s.setInterval(600000, 0);
  s.update(0, true, 0, 66000, 500); // 18:20:00.500; ten minutes would be after work
  if (!s.noMoreThisSlot(0) || !s.noMoreThisSlot(250)) return false;
  s.update(250, true, 0, 66000, 750);
  if (!s.noMoreThisSlot(250)) return false;
  s.setInterval(599000, 250); // still just enough time to remind before 18:30
  return !s.noMoreThisSlot(250);
}
static_assert(waterEndOfWindowChecks(), "End-of-window display check failed");
