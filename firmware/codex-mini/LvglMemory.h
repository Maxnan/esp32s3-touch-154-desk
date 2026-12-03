#pragma once
#include <stddef.h>
#include "esp_heap_caps.h"
#include "esp_system.h"

// Called once by LVGL. Preserve its own allocator and memory monitor while
// keeping the enlarged pool out of internal RAM when PSRAM is available.
static inline void *codexLvglPoolAlloc(size_t size) {
  void *pool = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!pool) pool = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!pool) esp_system_abort("Cannot allocate LVGL pool");
  return pool;
}
