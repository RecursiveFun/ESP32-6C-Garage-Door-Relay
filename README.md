# ESP32-C6 Garage Door Web App

WiFi-controlled garage door opener firmware for the **ESP32-C6 Relay X1 (B version)** board. A built-in web UI lets you trigger the onboard relay with a momentary pulse (like a wall button), and the physical button works the same way.

## Hardware

| Board | ESP32-C6Relay_X1 single-relay module |
|-------|--------------------------------------|
| MCU | ESP32-C6 (RISC-V dual-core, WiFi 6, BLE 5.3) |
| Relay | 1× 5V relay — AC 250V / DC 30V max |
| Power | DC 7–60V **or** USB-C 5V (use one supply only) |
| Programming | **5P UART header** (recommended) or Type-C USB |

### First flash — 5P UART (required)

**The first firmware install must be done over the 5-pin TTL/UART header.** OTA and web upload only work after this firmware is already running on the board.

Type-C USB is often unreliable on Windows, and the board used did not have a CP2102 or CH340 chip on board for USB flashing. Use a **USB-TTL adapter** (e.g. CP2102, CH340) on the board’s **5P header**:

```
Adapter RX  ←  board TX  (GPIO16)
Adapter TX  →  board RX  (GPIO17)
Adapter GND →  board GND
```

Power the board via Type-C **or** DC 7–60V (either is fine for logic).

To enter download mode: hold **BOOT** (GPIO **9**) while connecting power or pressing reset, then release after upload starts.

Set the serial port in `platformio.ini` (`upload_port` / `monitor_port`) to your adapter’s COM port (e.g. `COM5`), then flash:

```bash
python -m platformio run -t upload
python -m platformio device monitor
```

After the first UART flash and WiFi setup, all later updates can be done over WiFi (see **OTA updates** below).

### Default GPIO mapping (B version)

| Function | GPIO | Notes |
|----------|------|-------|
| Relay | **19** | Active HIGH — momentary pulse to opener terminals |
| Status LED | **8** | Active LOW |
| User button | **9** | Boot button; active LOW |
| Door sensor (optional) | **-1** | Set in `include/config.h` (e.g. GPIO3) |

If your board uses different pins, edit `include/config.h`.

### Wiring the garage opener

Connect the relay **COM** and **NO** (normally open) terminals in parallel with your wall button:

```
Wall button ──┬── Opener "button" terminals
              │
Relay COM/NO ─┘
```

The relay stays **de-energized at idle** (NO open). A trigger energizes it for **500 ms** (NO closes briefly). On **power loss** the relay drops out and NO stays open — the opener is not triggered.

The firmware sends a **500 ms** pulse by default (`PULSE_MS` in config). Most openers need 200–1000 ms.

### Optional door position sensor

Wire a magnetic reed switch between GPIO and GND. Set `PIN_DOOR_SENSOR` in `config.h`. LOW = door closed (magnet at sensor).

## Features

- Modern responsive web UI (mobile-friendly)
- HTTP basic auth
- WiFi captive portal for first-time setup (`GarageDoor-Setup` AP)
- mDNS: `http://garage-door.local`
- Physical button triggers the same pulse
- Cooldown between triggers (3 s default)
- Live status API (`/api/status`)
- Door open/closed display when a sensor is connected
- **OTA updates** — wireless flash via PlatformIO or browser upload (after first UART install)

## Quick start

### Prerequisites

- [PlatformIO](https://platformio.org/) (VS Code extension or CLI)
- **USB-TTL adapter** for the **first flash** (5P UART header — see above)
- USB-C or DC power for the board

**Important:** ESP32-C6 requires **ESP-IDF 5.1+** (Arduino core **3.x**). This project uses the [pioarduino platform](https://github.com/pioarduino/platform-espressif32) — already configured in `platformio.ini`. Do not switch to the stock `platform = espressif32` entry; it ships Arduino 2.x and will fail with *"C6 requires ESP-IDF of 5.1.0 or newer"*.

### Build and flash (first time — UART only)

```bash
cd "ESP32-6C Garage Door Relay"
python -m platformio run -t upload --upload-port COM5
python -m platformio device monitor --port COM5
```

Replace `COM5` with your USB-TTL adapter’s port. Edit `upload_port` and `monitor_port` in `platformio.ini` to match.

### First boot — WiFi setup

1. Power the board (USB-C or 7–60V DC).
2. Connect to WiFi AP **`GarageDoor-Setup`**.
3. Open the captive portal and enter your home WiFi credentials.
4. Note the IP address in the serial monitor.

### Use the web app

Open in a browser:

- `http://garage-door.local` (if mDNS works on your network), or
- `http://<device-ip>/`

Default login (change in `include/config.h` before deploying):

| Field | Default |
|-------|---------|
| Username | `admin` |
| Password | `garage123` |

Click **Open / Close** to pulse the relay.

## Configuration

Edit `include/config.h`:

```cpp
#define PIN_RELAY        19
#define PIN_STATUS_LED    8
#define PIN_BUTTON        9
#define PIN_DOOR_SENSOR  -1    // e.g. 3 to enable

#define PULSE_MS           500
#define COOLDOWN_MS       3000

#define WEB_USERNAME      "admin"
#define WEB_PASSWORD      "your-secure-password"

#define MDNS_HOSTNAME     "garage-door"
#define DEVICE_NAME       "Garage Door"
#define FIRMWARE_VERSION  "1.1"
#define OTA_PASSWORD      "your-ota-password"
```

Re-flash after changes.

## OTA updates

After the **first UART flash** and WiFi setup, you can update firmware over WiFi without using the 5P header again.

### Method 1 — PlatformIO (recommended)

```bash
python -m platformio run -e esp32-c6-devkitc-1-ota -t upload
```

This uses the `esp32-c6-devkitc-1-ota` environment, which uploads to `garage-door.local` with password `garage123` (change in `platformio.ini` and `config.h` to match `OTA_PASSWORD`).

Override the host if mDNS does not resolve:

```bash
python -m platformio run -e esp32-c6-devkitc-1-ota -t upload --upload-port 192.168.1.42
```

### Method 2 — Web upload

1. Build the firmware: `python -m platformio run`
2. Open `http://garage-door.local/update` (log in with web credentials).
3. Select `.pio/build/esp32-c6-devkitc-1/firmware.bin` and upload.
4. The board reboots automatically on success.

During any OTA update, relay triggers are blocked and the status LED stays on.

### OTA notes

- The partition table is `min_spiffs` (dual OTA app slots) — required for safe over-the-air installs.
- Set `OTA_PASSWORD` in `include/config.h` and keep `upload_flags --auth=` in `platformio.ini` in sync.
- If OTA upload fails, fall back to a **5P UART flash** once, then retry OTA.

## API

All endpoints require HTTP Basic Auth.

| Method | Path | Description |
|--------|------|-------------|
| GET | `/` | Web UI |
| GET | `/update` | Firmware upload page |
| POST | `/update` | Upload `.bin` firmware |
| GET | `/api/status` | JSON status |
| POST | `/api/trigger` | Pulse relay |

**Example status response:**

```json
{
  "name": "Garage Door",
  "door": "closed",
  "busy": false,
  "cooldown": false,
  "ip": "192.168.1.42",
  "ssid": "MyWiFi",
  "rssi": -62,
  "uptime": 3600,
  "chip": "ESP32-C6",
  "version": "1.1",
  "relay_pin": 19
}
```

## Reset WiFi credentials

Erase flash or add a WiFiManager reset (hold BOOT 10 s at boot — not implemented by default). Quick reset:

```bash
pio run -t erase
pio run -t upload
```

## Safety

- Relay handles opener low-voltage control only — do not switch mains through this board unless you know what you are doing.
- Use a strong `WEB_PASSWORD` on any network you do not fully trust.
- Keep the cooldown to avoid stressing the opener motor.

## Project structure

```
ESP32-6C Garage Door Relay/
├── platformio.ini        # ESP32-C6 build config (set COM port for UART)
├── include/config.h        # Pins, timing, credentials
├── src/main.cpp            # Firmware + embedded web UI
└── README.md
```

## License

MIT — use and modify freely.
