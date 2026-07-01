#pragma once

// =============================================================================
// ESP32-C6 Garage Door Controller — hardware & runtime configuration
//
// Edit this file before deploying. All tunables live here so firmware logic in
// main.cpp stays board-agnostic.
// =============================================================================

// -----------------------------------------------------------------------------
// GPIO — ESP32-C6 Relay X1 (B version)
// Verify pin numbers against your board silkscreen before wiring.
// -----------------------------------------------------------------------------
#define PIN_RELAY        19   // Onboard relay coil (active HIGH)
#define PIN_STATUS_LED    8   // Status LED (active LOW on this board)
#define PIN_BUTTON        9   // Boot / user button (active LOW, internal pull-up)
#define PIN_DOOR_SENSOR  -1   // Optional reed switch to GND (-1 = not connected)

// Relay polarity: HIGH energizes the coil. Idle state is always de-energized
// (NO open) so a power loss cannot accidentally trigger the opener.
#define RELAY_ACTIVE_HIGH true
#define LED_ACTIVE_LOW    true

// -----------------------------------------------------------------------------
// Garage opener timing
// Most openers expect a momentary contact like a wall button (200–1000 ms).
// -----------------------------------------------------------------------------
#define PULSE_MS           500   // How long the relay stays energized per trigger
#define COOLDOWN_MS       3000   // Minimum gap between triggers (web or button)

// -----------------------------------------------------------------------------
// Network
// WiFiManager opens a captive portal AP on first boot (or after WiFi failure).
// mDNS lets you reach the device at http://garage-door.local on supported LANs.
// -----------------------------------------------------------------------------
#define WIFI_AP_NAME      "GarageDoor-Setup"
#define MDNS_HOSTNAME     "garage-door"

// -----------------------------------------------------------------------------
// Security — change defaults before installing on a real garage door
// -----------------------------------------------------------------------------
#define API_KEY           "ChangeME"   // Exchange for JWT at POST /api/auth/token
#define JWT_SECRET        "ChangeME"   // HS256 signing key (use a long random value)
#define JWT_EXPIRY_SEC    86400                 // JWT lifetime (24 hours)
#define OTA_PASSWORD      "ChangeME"   // ArduinoOTA (port 3232)

// -----------------------------------------------------------------------------
// Device identity (shown in web UI and /api/status)
// -----------------------------------------------------------------------------
#define DEVICE_NAME       "Garage Door"
#define FIRMWARE_VERSION  "1.2"
