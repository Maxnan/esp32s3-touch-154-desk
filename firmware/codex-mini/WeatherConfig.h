#pragma once

// Change these together when moving the device. The API timezone sets daily
// boundaries; the existing clock continues to use its own NTP configuration.
static constexpr double WEATHER_LATITUDE = 39.90420;
static constexpr double WEATHER_LONGITUDE = 116.40740;
static const char WEATHER_TIMEZONE[] = "Asia/Shanghai";
static const char WEATHER_LOCATION_NAME[] = "北京";
static constexpr uint32_t WEATHER_UPDATE_MS = 30UL * 60UL * 1000UL;
static constexpr uint32_t WEATHER_REQUEST_TIMEOUT_MS = 10000;
