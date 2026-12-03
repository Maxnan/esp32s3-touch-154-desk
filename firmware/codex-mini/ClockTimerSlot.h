#pragma once

enum class ClockTimerSource { None, Focus, Water };

// A single slot, with no queue. Only an explicit new start/resume may claim it.
struct ClockTimerSlot {
  ClockTimerSource owner = ClockTimerSource::None;
  constexpr void claim(ClockTimerSource source) {
    if (owner == ClockTimerSource::None) owner = source;
  }
  constexpr void release(ClockTimerSource source) {
    if (owner == source) owner = ClockTimerSource::None;
  }
  constexpr void retain(bool focusValid, bool waterValid) {
    if ((owner == ClockTimerSource::Focus && !focusValid) ||
        (owner == ClockTimerSource::Water && !waterValid)) owner = ClockTimerSource::None;
  }
};

constexpr bool clockTimerSlotChecks() {
  ClockTimerSlot s;
  s.claim(ClockTimerSource::Focus);
  s.claim(ClockTimerSource::Water);
  if (s.owner != ClockTimerSource::Focus) return false;
  s.retain(true, true); // paused focus remains valid and keeps its slot
  if (s.owner != ClockTimerSource::Focus) return false;
  s.retain(false, true);
  if (s.owner != ClockTimerSource::None) return false;
  s.retain(false, true); // an already-running ignored timer never fills the slot
  if (s.owner != ClockTimerSource::None) return false;
  s.claim(ClockTimerSource::Water); // a new round may now claim it
  s.release(ClockTimerSource::Focus);
  if (s.owner != ClockTimerSource::Water) return false;
  s.claim(ClockTimerSource::Focus);
  if (s.owner != ClockTimerSource::Water) return false;
  s.retain(true, false); // water pause/off-hours/pending clears its entry
  if (s.owner != ClockTimerSource::None) return false;
  s.retain(true, false);
  if (s.owner != ClockTimerSource::None) return false;
  s.claim(ClockTimerSource::Focus);
  return s.owner == ClockTimerSource::Focus;
}
static_assert(clockTimerSlotChecks(), "Clock mini-timer ownership regression check failed");
static ClockTimerSlot clockTimerSlot;
static bool clockMiniWeatherRowReserved = false;
static void clockMiniClaim(ClockTimerSource source);
static void clockMiniStop(ClockTimerSource source);
