#pragma once
#include <WiFiClientSecure.h>
#include "WeatherConfig.h"
#include "WeatherRootCA.h"
#include "WeatherLocation.h"

struct WeatherHour {
  char time[17];
  float temperature;
  uint8_t code;
  uint8_t rain;
  bool day;
};
struct WeatherDay {
  char date[11];
  float low, high;
  uint8_t code;
};
struct WeatherSnapshot {
  bool valid;
  float temperature, feels, wind;
  uint8_t humidity, code, rain;
  bool day;
  WeatherHour hours[8];
  WeatherDay days[7];
  uint32_t fetchedMs, revision;
};

static WeatherSnapshot weatherCache = {};
static SemaphoreHandle_t weatherMutex = nullptr;
static TaskHandle_t weatherTaskHandle = nullptr;
static lv_obj_t *weatherPage = nullptr;
static lv_obj_t *weatherContent = nullptr;
static lv_obj_t *clockWeather = nullptr;
static bool weatherSevenDays = false;
static uint32_t weatherRenderedRevision = UINT32_MAX;
static bool weatherRenderedStale = false;
static bool weatherRenderedMode = false;
static bool weatherRenderedClockMini = false;
// 0 = idle, 1 = manual request queued, 2 = fetching. One worker owns all I/O.
static std::atomic<uint8_t> weatherRequestState{0};
static std::atomic<int> weatherLastResult{0};
static int weatherRenderedRequest = -1;

static void requestWeatherRefresh() {
  uint8_t expected = 0;
  if (weatherTaskHandle && weatherRequestState.compare_exchange_strong(expected, 1)) {
    Serial.println("[WEATHER] KEY: manual refresh queued");
  }
}

static const char *weatherDescription(uint8_t code) {
  if (code == 0) return "Clear";
  if (code <= 3) return "Cloudy";
  if (code <= 48) return "Fog";
  if (code <= 67) return "Rain";
  if (code <= 77) return "Snow";
  if (code <= 82) return "Showers";
  if (code <= 86) return "Snow";
  if (code >= 95) return "Thunder";
  return "Cloudy";
}

static bool weatherDecode(JsonDocument &doc, WeatherSnapshot &out) {
  JsonObject cur = doc["current"];
  JsonObject hourly = doc["hourly"];
  JsonObject daily = doc["daily"];
  if (cur.isNull() || hourly.isNull() || daily.isNull() ||
      cur["temperature_2m"].isNull() || cur["weather_code"].isNull() ||
      hourly["time"].as<JsonArray>().size() < 8 ||
      hourly["temperature_2m"].as<JsonArray>().size() < 8 ||
      hourly["weather_code"].as<JsonArray>().size() < 8 ||
      hourly["precipitation_probability"].as<JsonArray>().size() < 8 ||
      hourly["is_day"].as<JsonArray>().size() < 8 ||
      daily["time"].as<JsonArray>().size() < 7 ||
      daily["weather_code"].as<JsonArray>().size() < 7 ||
      daily["temperature_2m_max"].as<JsonArray>().size() < 7 ||
      daily["temperature_2m_min"].as<JsonArray>().size() < 7) return false;
  out.temperature = cur["temperature_2m"].as<float>();
  out.feels = cur["apparent_temperature"].as<float>();
  out.wind = cur["wind_speed_10m"].as<float>();
  out.humidity = cur["relative_humidity_2m"].as<uint8_t>();
  out.code = cur["weather_code"].as<uint8_t>();
  out.day = cur["is_day"].as<int>() != 0;
  out.rain = hourly["precipitation_probability"][0].as<uint8_t>();
  if (!isfinite(out.temperature) || !isfinite(out.feels) || !isfinite(out.wind)) return false;
  for (int i = 0; i < 8; ++i) {
    const char *t = hourly["time"][i].as<const char *>();
    if (!t || strlen(t) < 16 || hourly["temperature_2m"][i].isNull()) return false;
    snprintf(out.hours[i].time, sizeof(out.hours[i].time), "%s", t);
    out.hours[i].temperature = hourly["temperature_2m"][i].as<float>();
    out.hours[i].code = hourly["weather_code"][i].as<uint8_t>();
    out.hours[i].rain = hourly["precipitation_probability"][i].as<uint8_t>();
    out.hours[i].day = hourly["is_day"][i].as<int>() != 0;
  }
  for (int i = 0; i < 7; ++i) {
    const char *d = daily["time"][i].as<const char *>();
    if (!d || strlen(d) < 10 || daily["temperature_2m_max"][i].isNull() ||
        daily["temperature_2m_min"][i].isNull()) return false;
    snprintf(out.days[i].date, sizeof(out.days[i].date), "%s", d);
    out.days[i].code = daily["weather_code"][i].as<uint8_t>();
    out.days[i].high = daily["temperature_2m_max"][i].as<float>();
    out.days[i].low = daily["temperature_2m_min"][i].as<float>();
    if (!isfinite(out.days[i].high) || !isfinite(out.days[i].low)) return false;
  }
  out.valid = true;
  out.fetchedMs = millis();
  return true;
}

static bool weatherFetch() {
  char url[440];
  snprintf(url, sizeof(url),
    "https://api.open-meteo.com/v1/forecast?latitude=%.5f&longitude=%.5f"
    "&current=temperature_2m,apparent_temperature,relative_humidity_2m,wind_speed_10m,weather_code,is_day"
    "&hourly=temperature_2m,weather_code,precipitation_probability,is_day"
    "&daily=weather_code,temperature_2m_max,temperature_2m_min"
    "&forecast_days=7&forecast_hours=8&temperature_unit=celsius&timezone=%s",
    WEATHER_LATITUDE, WEATHER_LONGITUDE, WEATHER_TIMEZONE);
  WiFiClientSecure client;
  client.setCACert(WEATHER_ROOT_CA); // hostname and chain are verified by mbedTLS
  client.setTimeout(WEATHER_REQUEST_TIMEOUT_MS);
  HTTPClient http;
  http.setConnectTimeout(WEATHER_REQUEST_TIMEOUT_MS);
  http.setTimeout(WEATHER_REQUEST_TIMEOUT_MS);
  if (!http.begin(client, url)) return false;
  const int status = http.GET();
  bool ok = false;
  if (status == HTTP_CODE_OK) {
    JsonDocument doc;
    // HTTPClient decodes both Content-Length and chunked replies in getString().
    const String payload = http.getString();
    const DeserializationError err = deserializeJson(doc, payload);
    if (!err) {
      WeatherSnapshot next = {};
      if (weatherDecode(doc, next)) {
        if (xSemaphoreTake(weatherMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          next.revision = weatherCache.revision + 1;
          weatherCache = next;
          xSemaphoreGive(weatherMutex);
          ok = true;
        }
      }
    } else Serial.printf("[WEATHER] JSON: %s\n", err.c_str());
  }
  if (!ok) Serial.printf("[WEATHER] fetch failed, HTTP %d\n", status);
  http.end();
  return ok;
}

static void weatherWorker(void *) {
  uint32_t nextAt = 0;
  uint32_t retryMs = 60000;
  for (;;) {
    const uint32_t now = millis();
    // TLS validation requires NTP time. Keep the last cached forecast while
    // WiFi is down or the display is asleep.
    if (screenOn && WiFi.status() == WL_CONNECTED && time(nullptr) >= 1700000000 &&
        (weatherRequestState == 1 || (int32_t)(now - nextAt) >= 0)) {
      uint8_t expected = weatherRequestState.load();
      if (expected != 2 && weatherRequestState.compare_exchange_strong(expected, 2)) {
        const bool ok = weatherFetch();
        weatherLastResult = ok ? 1 : -1;
        if (ok) {
          retryMs = 60000;
          nextAt = millis() + WEATHER_UPDATE_MS;
        } else {
          nextAt = millis() + retryMs;
          retryMs = min(retryMs * 2, WEATHER_UPDATE_MS);
        }
        weatherRequestState = 0;
        Serial.printf("[WEATHER] free heap %u, min %u\n",
                      (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
      }
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

static void startWeatherWorker() {
  if (weatherTaskHandle || !weatherMutex) return;
  const BaseType_t result = xTaskCreatePinnedToCore(weatherWorker, "codex-weather",
      12288, nullptr, 1, &weatherTaskHandle, 0);
  if (result != pdPASS) {
    weatherTaskHandle = nullptr;
    Serial.println("[WEATHER] task creation failed");
  }
}

static bool weatherSnapshot(WeatherSnapshot &copy) {
  if (!weatherMutex || xSemaphoreTake(weatherMutex, pdMS_TO_TICKS(5)) != pdTRUE) return false;
  copy = weatherCache;
  xSemaphoreGive(weatherMutex);
  return true;
}

static lv_obj_t *weatherText(lv_obj_t *parent, const char *value,
                             int x, int y, const lv_font_t *font = &lv_font_montserrat_14,
                             uint32_t color = 0xF3F5FA) {
  lv_obj_t *label = lv_label_create(parent);
  lv_label_set_text(label, value);
  lv_obj_set_pos(label, x, y);
  lv_obj_set_style_text_font(label, font, 0);
  lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
  lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
  return label;
}

static lv_obj_t *weatherBox(lv_obj_t *parent, int x, int y, int w, int h,
                             uint32_t color, int radius = 0) {
  lv_obj_t *obj = lv_obj_create(parent);
  lv_obj_set_pos(obj, x, y);
  lv_obj_set_size(obj, w, h);
  lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
  lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(obj, 0, 0);
  lv_obj_set_style_radius(obj, radius, 0);
  lv_obj_set_style_pad_all(obj, 0, 0);
  lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
  return obj;
}

static void weatherIcon(lv_obj_t *parent, int x, int y, uint8_t code, bool day, int size) {
  const int c = size / 2;
  if (code == 0 || code <= 3) {
    if (day) {
      weatherBox(parent, x + c - 5, y + 2, 10, 10, 0xFFC857, LV_RADIUS_CIRCLE);
      weatherBox(parent, x + c - 1, y, 2, 2, 0xFFC857);
      weatherBox(parent, x + c - 1, y + 12, 2, 2, 0xFFC857);
      weatherBox(parent, x + c - 8, y + 6, 2, 2, 0xFFC857);
      weatherBox(parent, x + c + 6, y + 6, 2, 2, 0xFFC857);
    } else {
      weatherBox(parent, x + c - 6, y + 1, 13, 13, 0xCDD9FF, LV_RADIUS_CIRCLE);
      weatherBox(parent, x + c - 1, y, 12, 12,
                 parent == clockWeather ? 0x000000 : 0x172438, LV_RADIUS_CIRCLE);
    }
  }
  if (code != 0) {
    weatherBox(parent, x + 2, y + 9, size - 4, 7, 0xC9D6E8, LV_RADIUS_CIRCLE);
    weatherBox(parent, x + 6, y + 5, size / 2, 10, 0xC9D6E8, LV_RADIUS_CIRCLE);
    if (code >= 51 && code <= 99) {
      weatherBox(parent, x + 5, y + 17, 2, 4, code >= 71 && code <= 86 ? 0xE8F4FF : 0x58B6FA);
      weatherBox(parent, x + 12, y + 17, 2, 4, code >= 71 && code <= 86 ? 0xE8F4FF : 0x58B6FA);
    }
  }
}

static void weatherRenderToday(const WeatherSnapshot &s) {
  char b[64];
  snprintf(b, sizeof(b), "%.0f C", s.temperature);
  weatherText(weatherContent, b, 11, 37, &lv_font_montserrat_28);
  weatherIcon(weatherContent, 184, 42, s.code, s.day, 25);
  weatherText(weatherContent, weatherDescription(s.code), 11, 73, &lv_font_montserrat_16, 0x8DCAFF);
  snprintf(b, sizeof(b), "Feels %.0f C   H/L %.0f/%.0f C", s.feels, s.days[0].high, s.days[0].low);
  weatherText(weatherContent, b, 11, 96, &lv_font_montserrat_12, 0xB9C6D6);
  snprintf(b, sizeof(b), "Humidity %u%%  Wind %.0f km/h", s.humidity, s.wind);
  weatherText(weatherContent, b, 11, 117, &lv_font_montserrat_12, 0xB9C6D6);
  snprintf(b, sizeof(b), "Rain %u%%", s.rain);
  weatherText(weatherContent, b, 11, 138, &lv_font_montserrat_12, 0xB9C6D6);
  weatherBox(weatherContent, 11, 159, 217, 1, 0x41536B);
  for (int i = 0; i < 4; ++i) {
    const WeatherHour &h = s.hours[1 + i * 2];
    const int x = 12 + i * 56;
    snprintf(b, sizeof(b), "%.2s:00", h.time + 11);
    weatherText(weatherContent, b, x, 161, &lv_font_montserrat_12, 0xA6B8CD);
    weatherIcon(weatherContent, x + 12, 176, h.code, h.day, 20);
    snprintf(b, sizeof(b), "%.0fC", h.temperature);
    weatherText(weatherContent, b, x + 5, 199, &lv_font_montserrat_12);
  }
}

static void weatherRenderWeek(const WeatherSnapshot &s) {
  float minTemp = s.days[0].low, maxTemp = s.days[0].high;
  for (int i = 1; i < 7; ++i) {
    minTemp = min(minTemp, s.days[i].low);
    maxTemp = max(maxTemp, s.days[i].high);
  }
  const float span = max(1.0f, maxTemp - minTemp);
  for (int i = 0; i < 7; ++i) {
    const WeatherDay &d = s.days[i];
    const int y = 40 + i * 25;
    char b[30];
    int year = 0, month = 0, date = 0;
    sscanf(d.date, "%d-%d-%d", &year, &month, &date);
    struct tm tmDate = {};
    tmDate.tm_year = year - 1900; tmDate.tm_mon = month - 1; tmDate.tm_mday = date;
    mktime(&tmDate);
    static const char *weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    snprintf(b, sizeof(b), "%02d/%02d %s", month, date, weekdays[tmDate.tm_wday]);
    weatherText(weatherContent, b, 7, y + 2, &lv_font_montserrat_12);
    weatherIcon(weatherContent, 74, y, d.code, true, 19);
    snprintf(b, sizeof(b), "%.0f", d.low);
    weatherText(weatherContent, b, 100, y + 2, &lv_font_montserrat_12, 0x9EB7D1);
    weatherBox(weatherContent, 130, y + 9, 65, 5, 0x34445B, LV_RADIUS_CIRCLE);
    int start = (int)((d.low - minTemp) * 65 / span);
    int end = (int)((d.high - minTemp) * 65 / span);
    weatherBox(weatherContent, 130 + start, y + 9, max(3, end - start), 5, 0xFFBB62, LV_RADIUS_CIRCLE);
    snprintf(b, sizeof(b), "%.0f", d.high);
    weatherText(weatherContent, b, 202, y + 2, &lv_font_montserrat_12, 0xFFD28D);
  }
}

static void weatherRefreshUI(lv_timer_t *) {
  WeatherSnapshot s = {};
  if (!weatherSnapshot(s)) return;
  const bool stale = !s.valid || WiFi.status() != WL_CONNECTED ||
                     (uint32_t)(millis() - s.fetchedMs) > WEATHER_UPDATE_MS + 15UL * 60UL * 1000UL;
  int request = weatherRequestState.load();
  if (request == 0 && weatherLastResult == -1) request = 3;
  if (WiFi.status() != WL_CONNECTED) request = 4;
  else if (time(nullptr) < 1700000000) request = 5;
  if (s.revision == weatherRenderedRevision && stale == weatherRenderedStale &&
      weatherSevenDays == weatherRenderedMode && request == weatherRenderedRequest &&
      weatherRenderedClockMini == clockMiniWeatherRowReserved) return;
  weatherRenderedClockMini = clockMiniWeatherRowReserved;
  weatherRenderedRequest = request;
  weatherRenderedRevision = s.revision;
  weatherRenderedStale = stale;
  weatherRenderedMode = weatherSevenDays;
  if (clockWeather) {
    lv_obj_clean(clockWeather);
    if (s.valid) {
      weatherIcon(clockWeather, 4, 4, s.code, s.day, 22);
      char b[80];
      snprintf(b, sizeof(b), "%.0f C  %s  %.0f/%.0f C", s.temperature,
               weatherDescription(s.code), s.days[0].high, s.days[0].low);
      lv_point_t textSize = {};
      lv_txt_get_size(&textSize, b, &lv_font_montserrat_14, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
      const bool fold = clockMiniWeatherRowReserved && textSize.x > 136;
      if (fold) {
        snprintf(b, sizeof(b), "%.0f C  %s", s.temperature, weatherDescription(s.code));
        weatherText(clockWeather, b, 32, 5, &lv_font_montserrat_14, stale ? 0x8B97A7 : 0xD9E5F3);
        snprintf(b, sizeof(b), "%.0f/%.0fC%s", s.days[0].high, s.days[0].low, stale ? " STALE" : "");
        weatherText(clockWeather, b, 32, 21, &lv_font_montserrat_12, stale ? 0xFFB16D : 0xD9E5F3);
      } else {
        weatherText(clockWeather, b, 32, 5, &lv_font_montserrat_14, stale ? 0x8B97A7 : 0xD9E5F3);
        if (stale) weatherText(clockWeather, "STALE", 32, 21, &lv_font_montserrat_12, 0xFFB16D);
      }
    } else weatherText(clockWeather, "Weather loading...", 25, 7, &lv_font_montserrat_12, 0x8B97A7);
  }
  if (!weatherContent) return;
  lv_obj_clean(weatherContent);
  lv_obj_t *location = lv_img_create(weatherContent);
  lv_img_set_src(location, &weatherLocationImage);
  lv_obj_set_pos(location, 10, 7);
  lv_obj_set_style_img_recolor(location, lv_color_hex(0xF3F5FA), 0);
  lv_obj_set_style_img_recolor_opa(location, LV_OPA_COVER, 0);
  lv_obj_clear_flag(location, LV_OBJ_FLAG_CLICKABLE);
  weatherText(weatherContent, weatherSevenDays ? "7 DAYS" : "TODAY",
              104, 11, &lv_font_montserrat_12, 0x7DC5FF);
  weatherText(weatherContent, request == 1 || request == 2 ? "SYNC" :
              request == 3 ? "RETRY" : stale ? "STALE" : "LIVE", 10, 216,
              &lv_font_montserrat_12, stale ? 0xFFB16D : 0x83D8A5);
  if (!s.valid) {
    weatherText(weatherContent, request == 4 ? "Waiting for WiFi" :
                request == 5 ? "Waiting for clock sync" :
                request == 3 ? "Failed; retrying later" : "Waiting for weather data",
                12, 95, &lv_font_montserrat_14);
    weatherText(weatherContent, "KEY: refresh weather", 12, 120, &lv_font_montserrat_12, 0xB9C6D6);
  } else if (weatherSevenDays) weatherRenderWeek(s);
  else weatherRenderToday(s);
}

static void weatherClick(lv_event_t *) {
  weatherSevenDays = !weatherSevenDays;
  weatherRefreshUI(nullptr);
}

static void createWeatherPage() {
  weatherMutex = xSemaphoreCreateMutex();
  clockWeather = weatherBox(pages[1], 7, 177, 226, 43, 0x000000);
  lv_obj_t *screen = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(screen, lv_color_hex(0x172438), 0);
  lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(screen, 0, 0);
  lv_obj_set_style_pad_all(screen, 0, 0);
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
  weatherPage = screen;
  weatherContent = weatherBox(screen, 0, 0, 240, 231, 0x172438);
  lv_obj_add_flag(weatherContent, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(weatherContent, weatherClick, LV_EVENT_CLICKED, nullptr);
  weatherText(screen, "Source: Open-Meteo", 68, 216, &lv_font_montserrat_12, 0x8396AC);
  registerPage(screen);
  weatherRefreshUI(nullptr);
  lv_timer_create(weatherRefreshUI, 1000, nullptr);
}
