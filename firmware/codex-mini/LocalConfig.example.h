#pragma once

// Copy this file to LocalConfig.h and fill in your own values before compiling.
// Do not commit LocalConfig.h.
static const char *WIFI_SSID = "YOUR_WIFI_NAME";
static const char *WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
static const char *DEVICE_TOKEN = "PASTE_THE_TOKEN_FROM_device-token.txt";

// Windows hotspot gateway or your Windows computer's LAN IPv4 address.
// Both URLs must point to the device API on port 8766.
static const char *API_STATE = "http://192.168.137.1:8766/api/state";
static const char *API_REFRESH = "http://192.168.137.1:8766/api/refresh";
