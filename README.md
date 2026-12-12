# Alexa-Client

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![Owner](https://img.shields.io/badge/GitHub-RKEX-181717?logo=github)](https://github.com/RKEX)

An ESP32-S3 voice-assistant client that uses the **"Alexa"** wake word, ESP-SR
WakeNet, Gemini Live through a WebSocket bridge, Wi-Fi, and connected
I2S/audio/LED peripherals.

Repository: [github.com/RKEX/Alexa-Client](https://github.com/RKEX/Alexa-Client)

## Features

- **Offline wake-word detection** with ESP-SR WakeNet and `Alexa`
- **Gemini Live voice conversations** over secure WebSockets
- **Four-second wake-query window** and optional continuous conversation mode
- **Alexa wake-word authorization** before voice queries are processed
- **God Mode authentication** with a passcode and a three-attempt limit
- **Weather, science, alerts, alarms, and Apps Script integrations**
- **Barge-in support** so a new request can interrupt assistant speech
- **Sci-fi boot sequence**, boot speech/beep, and progress display
- **128 KB PSRAM audio stream buffer** for smoother playback
- **OLED status display** at 60/30 FPS with animated system screens
- **NeoPixel status color** and a PWM-controlled arc LED
- **Wi-Fi setup portal** named `Alexa_Setup_AP`
- **Wi-Fi radar display** in God Mode
- **Alarm HTTP service** for browser-triggered alarm tones

## Hardware

### Main board

| Part | Specification |
|---|---|
| ESP32-S3 DevKitC | ESP32-S3 DevKitC-N16R8 |
| Flash | 16 MB |
| PSRAM | 8 MB octal PSRAM |
| Microcontroller | Dual-core ESP32-S3 |

### Peripheral parts

| Part | Purpose |
|---|---|
| I2S digital microphone | Voice input (commonly an INMP441-compatible 24-bit I2S microphone) |
| I2S audio amplifier | Speaker output (MAX98357A-compatible I2S amplifier) |
| Speaker | 4 Ω or 8 Ω speaker, as supported by the amplifier |
| SSD1306 OLED | 128 x 64 monochrome status display |
| WS2812B/NeoPixel | Single RGB status LED |
| Arc LED | PWM-controlled status indicator |
| Two 3.3 V logic wiring sets | OLED I2C and peripheral power/signal connections |

> **Note:** The firmware uses the I2S, OLED, and LED pin assignments listed below.
> Verify all board, microphone, amplifier, and LED part labels before wiring.

## Pinout

| Function | ESP32-S3 GPIO |
|---:|---:|
| I2S microphone SD/DOUT | 8 |
| I2S microphone WS/LRCLK | 46 |
| I2S microphone SCK/BCLK | 9 |
| MAX98357A DIN | 3 |
| MAX98357A LRC | 10 |
| MAX98357A BCLK | 11 |
| SSD1306 OLED SDA | 41 |
| SSD1306 OLED SCL | 42 |
| NeoPixel data | 48 |
| Arc LED PWM | 4 |

The speaker BCLK/LRC pair can be swapped by setting `SWAP_SPK_BCLK_LRC` to
`true` in `Project_Alexa.ino`. This changes the GPIO mapping to:

| Function | GPIO |
|---|---:|
| MAX98357A LRC | 11 |
| MAX98357A BCLK | 10 |

## Wiring

```text
ESP32-S3                  I2S Microphone
3.3 V -------------------- VDD
GND  --------------------- GND
GPIO 8 ------------------- SD
GPIO 46 ------------------ WS/LRCLK
GPIO 9 ------------------- SCK/BCLK

ESP32-S3                  MAX98357A
3.3 V -------------------- VIN
GND  --------------------- GND
GPIO 3 ------------------- DIN
GPIO 10 ------------------ LRC
GPIO 11 ------------------ BCLK
MAX98357A OUTPUT ------- Speaker

ESP32-S3                  SSD1306 OLED
3.3 V -------------------- VCC
GND ---------------------- GND
GPIO 41 ------------------ SDA
GPIO 42 ------------------ SCL

ESP32-S3                  Status LEDs
GPIO 48 ------------------ WS2812B/NeoPixel DIN
GPIO 4 ------------------- Arc LED (through suitable resistor)
```

Use a common ground for every module. If the microphone or amplifier is noisy,
reduce wiring length and provide a stable 3.3 V/5 V supply appropriate for the
selected module. Do not connect a 5 V digital input directly to ESP32-S3 GPIO.

## Software Requirements

### Arduino IDE

1. Install Arduino IDE 2.x.
2. Install the Espressif **ESP32 by Espressif Systems** board package.
3. Select board `ESP32S3 Dev Module`.
4. Enable 8 MB PSRAM:
   - **PSRAM:** `Octal PSRAM`
   - **Partition Scheme:** use the custom partition file `partitions.csv`

### Arduino libraries

Install these libraries from the Arduino Library Manager:

- **Adafruit GFX Library**
- **Adafruit SSD1306**
- **Adafruit NeoPixel**
- **ArduinoJson**
- **WiFiManager** by tzapu
- **WebSockets** by Markus Sattler
- **Espressif ESP-SR** and its Arduino ESP32 integration

The project also uses the standard ESP32, Arduino, FreeRTOS, I2S, base64, and
HTTP/Wi-Fi APIs.

## Flash Configuration

The board is configured for 16 MB flash with these partition entries:

| Partition | Type | Offset | Size |
|---|---|---:|---:|
| NVS | data/nvs | `0x9000` | 20 KB |
| Factory app | app/factory | `0x10000` | 9 MB |
| Wake-word model | data/spiffs | `0x900000` | 4 MB |
| Storage | data/spiffs | `0xD00000` | 3 MB |

### Flashing steps

1. Open `Project_Alexa.ino` in Arduino IDE.
2. Copy `partitions.csv` into the board configuration workflow or select the
   matching custom partition scheme.
3. Flash `Project_Alexa.ino`.
4. Flash `srmodels.bin` to offset `0x900000` using Espressif Flash Download
   Tools or `esptool.py`:

```bash
esptool.py --chip esp32s3 --port COM3 write_flash 0x900000 srmodels.bin
```

Replace `COM3` with the actual serial port.

The wake-word model partition must contain `srmodels.bin` before ESP-SR can
initialize the Alexa WakeNet model.

## Configuration

Edit the configuration values near the top of `Project_Alexa.ino`.

### Wi-Fi

```cpp
#define WIFI_SSID "Gandiva 2.4G"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"
```

The firmware may open a Wi-Fi captive portal instead of using hard-coded
credentials. After a first-time connection, the portal is named:

```text
Alexa_Setup_AP
```

Do not commit real Wi-Fi passwords or private API keys. A Wi-Fi credential
change should require a rebuild or a portal credential reset.

### Gemini and server bridge

```cpp
#define GEMINI_MODEL "gemini-3.8-live"
#define GEMINI_BRIDGE_HOST "alexa-server-f10a.onrender.com"
#define GEMINI_BRIDGE_PATH "/ws/gemini-bridge"
#define EDGE_SERVER_BASE "https://alexa-server-f10a.onrender.com"
```

Update these values to point to your own Gemini bridge and backend. The bridge
must support the WebSocket protocol used by this firmware and provide the
required voice session configuration.

### Service endpoints

The firmware can also call:

- Google Apps Script through `APPS_SCRIPT_URL`
- A science-query API through `RENDER_SCIENCE_QUERY_URL`
- The edge-server backend through `EDGE_SERVER_BASE`

Replace the deployed URLs and Google Apps Script deployment ID with endpoints
you control.

### Location defaults

```cpp
#define DEFAULT_CITY "Barasat"
#define DEFAULT_PIN "700124"
#define DEFAULT_STATE "West Bengal"
#define DEFAULT_COUNTRY "India"
#define LAT "22.7261"
#define LON "88.4750"
```

Change these values for weather, astronomy, and location-based responses.

## Operation

1. Power the assembled device.
2. Wait for the boot animation and boot speech/beep.
3. Connect the ESP32-S3 to Wi-Fi.
4. Say **"Alexa"** to activate WakeNet.
5. Ask the question during the active query window.
6. Listen for a Gemini response through the I2S speaker.

While connected to the Gemini Live session, the microphone streams PCM audio
to the bridge. Playback audio is buffered and written through I2S to
MAX98357A. Barge-in logic can stop or interrupt an assistant response when
new user speech is detected.

## Repository Files

| File | Description |
|---|---|
| `Project_Alexa.ino` | Main ESP32-S3 Arduino firmware |
| `partitions.csv` | Custom 16 MB flash partition layout |
| `srmodels.bin` | ESP-SR wake-word model data |
| `LICENSE` | MIT license |
| `README.md` | Project documentation |

## Build Notes

- Serial monitor speed: `115200`
- Microphone sample rate: `16 kHz`
- Speaker I2S sample rate: `24 kHz`
- OLED I2C speed: `800 kHz`
- Microphone chunk size: `640 samples` / `40 ms`
- Audio stream buffer: `128 KB`, allocated from PSRAM
- ESP-SR WakeNet sensitivity mode: `DET_MODE_90`
- Alarm HTTP server port: `8081`
- Wi-Fi captive portal timeout: `180 seconds`

## Troubleshooting

### WakeNet model is not found

- Confirm `srmodels.bin` was flashed at offset `0x900000`.
- Confirm `model` is a data partition in the selected partition table.
- Select the custom 16 MB partition layout rather than the default one.

### Microphone or speaker is silent

- Verify the SD/WS/SCK and DIN/LRC/BCLK pin assignments.
- Confirm that microphone and amplifier grounds are common.
- Confirm PSRAM is enabled and the board is ESP32-S3 N16R8.
- Check the serial monitor for I2S initialization errors.
- Verify that the speaker amplifier supply and speaker are connected.

### OLED does not start

- Check SDA/SCL wiring on GPIO 41 and 42.
- Confirm the OLED I2C address is `0x3C`.
- Verify that the board supplies 3.3 V at the OLED input.

### NeoPixel or arc LED is not visible

- Confirm NeoPixel data is on GPIO 48.
- Confirm arc LED PWM output is on GPIO 4.
- Use an appropriate resistor for a bare LED.

### Wi-Fi captive portal does not appear

- Disconnect and reconnect power.
- Look for Wi-Fi SSID `Alexa_Setup_AP`.
- If the project is using stored Wi-Fi credentials, add a credential-reset
  mechanism or erase NVS before rebuilding.

### TLS or WebSocket connection fails

- Verify internet access and DNS.
- Confirm the bridge hostname and WebSocket path.
- Confirm the bridge service is running and publicly accessible.
- Check free heap/PSRAM and serial monitor logs.

## Security

This is a network-connected client and may send microphone audio to remote
services. Use endpoints you control and review the privacy implications before
deployment.

Before publishing a fork:

- Remove real Wi-Fi credentials.
- Remove private URLs, deployment IDs, and API keys.
- Rotate any credentials that have already been exposed.
- Add server-side authentication and per-device authorization.
- Do not store passcodes or secrets only in public source code.

## License

This project is licensed under the [MIT License](LICENSE).

Copyright (c) 2026 Rick Das
