#pragma once
#include <stdint.h>

// UI-thread-owned countdown. Unsigned subtraction handles millis() rollover.
struct WaterTimer {
  uint32_t remaining = 3600000;
  uint32_t started = 0;
  bool running = false;
  bool pending = false;

  constexpr uint32_t left(uint32_t now) const {
    if (!running || pending) return remaining;
    const uint32_t elapsed = now - started;
    return elapsed >= remaining ? 0 : remaining - elapsed;
  }
  constexpr void start(uint32_t duration, uint32_t now) {
    remaining = duration; started = now; running = true; pending = false;
  }
  constexpr void tick(uint32_t now) {
    if (running && !pending && left(now) == 0) {
      remaining = 0; pending = true;
    }
  }
  constexpr void pause(uint32_t now) {
    remaining = left(now); running = false; pending = false;
  }
  constexpr void resume(uint32_t now) {
    started = now; running = true;
  }
};

// Compile-time regression checks exercise the actual timer without device waits.
constexpr bool waterTimerChecks() {
  WaterTimer t;
  if (t.running || t.pending || t.left(123) != 3600000) return false;
  t.start(60000, 100);
  t.pause(15100);
  if (t.left(90000) != 45000 || t.running) return false;
  t.resume(100000);
  t.tick(144999);
  if (t.pending || t.left(144999) != 1) return false;
  t.tick(145000);
  if (!t.pending || t.left(999999) != 0) return false;
  t.tick(999999); // pending stays latched while asleep or another alert is shown
  if (!t.pending) return false;
  t.start(600000, 999999); // snooze
  if (t.pending || t.left(1009999) != 590000) return false;
  t.start(30000, 0xFFFFFFF0u);
  t.tick(29983u);
  if (t.pending || t.left(29983u) != 1) return false;
  t.tick(29984u);
  if (!t.pending) return false;
  t.start(5400000, 30000); // changing interval clears the old alert
  return !t.pending && t.left(30000) == 5400000;
}
static_assert(waterTimerChecks(), "Water timer regression check failed");
