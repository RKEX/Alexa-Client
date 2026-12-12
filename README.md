Alexa-Client

""License: MIT" (https://img.shields.io/badge/License-MIT-yellow.svg)" (LICENSE)
""Platform" (https://img.shields.io/badge/Platform-ESP32--S3-blue)" (https://www.espressif.com/en/products/socs/esp32-s3)
""Firmware" (https://img.shields.io/badge/Firmware-FreeRTOS-green)" (https://www.freertos.org/)
""AI" (https://img.shields.io/badge/AI-Gemini%20Live-orange)" (https://ai.google.dev/)
""Maintainer" (https://img.shields.io/badge/Maintainer-RKEX-181717?logo=github)" (https://github.com/RKEX)

Alexa / God's Eye is an independently developed AI-powered voice assistant built around the ESP32-S3 microcontroller. It combines embedded firmware, local wake-word detection, real-time audio processing, cloud-based conversational AI, and external data integrations.

The project explores how affordable embedded hardware can be connected to modern AI services to create an interactive voice-assistant system.

Project Repositories

This project consists of two independently maintained components:

Component| Repository| Description
Alexa Client| "RKEX/Alexa-Client" (https://github.com/RKEX/Alexa-Client)| ESP32-S3 firmware, audio processing, wake-word detection and hardware interaction
Alexa Server| "RKEX/Alexa-server" (https://github.com/RKEX/Alexa-server)| FastAPI backend, Gemini Live integration and WebSocket communication

Both repositories are publicly available and licensed under the MIT License.

System Architecture

The system uses an embedded client and a cloud-hosted backend.

          User Voice
               |
               v
        ESP32-S3 Client
               |
       ESP-SR WakeNet
       Local Wake Word
               |
        Audio Processing
               |
        Secure WebSocket
               |
               v
        FastAPI Backend
               |
         Gemini Live API
               |
        AI Audio Response
               |
               v
        ESP32-S3 Client
               |
         I2S Amplifier
               |
            Speaker

The ESP32-S3 handles wake-word detection, hardware interaction and audio input/output. The backend manages the communication bridge to the Gemini Live service.

Key Features

AI Voice Interaction

- Gemini Live-powered conversational voice interaction.
- WebSocket-based communication between the ESP32-S3 and backend.
- Four-second wake-query window.
- Optional continuous conversation mode.
- Barge-in support for interrupting assistant speech.
- Audio buffering and playback management.

Embedded AI and Firmware

- Custom ESP32-S3 firmware.
- FreeRTOS-based task architecture.
- ESP-SR WakeNet local wake-word detection using the "Alexa" wake word.
- 128 KB PSRAM audio stream buffer.
- Microphone input and speaker output through I2S.
- Wi-Fi connectivity and configuration portal.

Display and Hardware Interaction

- SSD1306 OLED status display.
- Animated system screens and boot sequence.
- WS2812B/NeoPixel status indicator.
- PWM-controlled arc LED.
- System status and connection feedback.

God Mode

- Passcode-protected authentication.
- Three-attempt authentication limit.
- Wi-Fi signal visualization.
- Additional OLED-based system interface.

External Integrations

The system includes integrations for:

- Weather information.
- Science and astronomy queries.
- Alerts and alarms.
- Google Apps Script-based services.
- NASA and ISRO-related data services.

The availability of individual integrations depends on the configured backend services and API credentials.

Hardware Requirements

Main Development Board

Component| Specification
Development board| ESP32-S3 DevKitC-N16R8
Flash| 16 MB
PSRAM| 8 MB Octal PSRAM
Microcontroller| Dual-core Xtensa LX7
Operating environment| ESP32 Arduino / FreeRTOS

Peripheral Components

Component| Purpose
INMP441-compatible I2S microphone| Voice input
MAX98357A-compatible amplifier| Audio output
Speaker| Voice playback
SSD1306 OLED| System display
WS2812B/NeoPixel| RGB status indication
Arc LED| PWM status indication

Pin Configuration

Function| ESP32-S3 GPIO
Microphone SD/DOUT| 8
Microphone WS/LRCLK| 46
Microphone SCK/BCLK| 9
MAX98357A DIN| 3
MAX98357A LRC| 10
MAX98357A BCLK| 11
OLED SDA| 41
OLED SCL| 42
NeoPixel data| 48
Arc LED PWM| 4

The speaker BCLK/LRC configuration can be swapped using "SWAP_SPK_BCLK_LRC" in "Project_Alexa.ino".

Software Requirements

- Arduino IDE 2.x
- ESP32 board package by Espressif Systems
- ESP-SR integration
- Adafruit GFX
- Adafruit SSD1306
- Adafruit NeoPixel
- ArduinoJson
- WiFiManager
- WebSockets library

The project also uses standard ESP32 networking, FreeRTOS, I2S, HTTP and Wi-Fi APIs.

Flash Configuration

The board uses a custom partition layout for 16 MB flash.

Partition| Type| Offset| Size
NVS| data/nvs| "0x9000"| 20 KB
Factory app| app/factory| "0x10000"| 9 MB
Wake-word model| data/spiffs| "0x900000"| 4 MB
Storage| data/spiffs| "0xD00000"| 3 MB

The ESP-SR model file "srmodels.bin" must be flashed at offset "0x900000".

Example:

esptool.py --chip esp32s3 --port COM3 write_flash 0x900000 srmodels.bin

Replace "COM3" with your actual serial port.

Configuration

Wi-Fi

Configure your Wi-Fi credentials locally:

#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

Never publish real Wi-Fi credentials in a public repository.

Gemini Live and Backend

The firmware connects to the FastAPI backend through a WebSocket bridge.

Configuration example:

#define GEMINI_MODEL "YOUR_SUPPORTED_GEMINI_LIVE_MODEL"
#define GEMINI_BRIDGE_HOST "YOUR_BACKEND_HOST"
#define GEMINI_BRIDGE_PATH "/ws/gemini-bridge"
#define EDGE_SERVER_BASE "https://YOUR_BACKEND_HOST"

Use the exact model identifier supported by your Gemini API account and backend implementation.

Backend repository:

https://github.com/RKEX/Alexa-server

The backend must implement the WebSocket protocol and session configuration expected by the firmware.

External Services

The firmware can communicate with additional services through configured endpoints, including:

- Google Apps Script.
- Science-query backend.
- Weather and other data services.

Replace example endpoints and deployment identifiers with your own configuration.

Operation

1. Power on the ESP32-S3.
2. Wait for the startup animation and system initialization.
3. Connect to Wi-Fi using the configured credentials or setup portal.
4. Say "Alexa" to activate local wake-word detection.
5. Speak your request during the active query window.
6. The client sends audio through the backend WebSocket connection.
7. Gemini Live processes the conversation and returns the response.
8. The ESP32-S3 plays the response through the I2S audio output.

Technical Configuration

Parameter| Configuration
Serial monitor| 115200 baud
Microphone sample rate| 16 kHz
Speaker sample rate| 24 kHz
Audio buffer| 128 KB
Audio chunk| 640 samples / 40 ms
Wake-word sensitivity mode| DET_MODE_90
Alarm HTTP service| Port 8081
Wi-Fi portal timeout| 180 seconds

Security and Privacy

Alexa is a network-connected voice assistant. Although wake-word detection is performed locally using ESP-SR, conversational audio is transmitted to the configured backend and external AI service.

Before deploying or sharing the project:

- Remove all real Wi-Fi credentials.
- Never commit API keys, tokens or private deployment secrets.
- Use environment variables for backend credentials.
- Secure WebSocket and HTTP endpoints.
- Implement server-side authentication and device authorization.
- Review the privacy implications of microphone streaming.
- Rotate any credentials accidentally exposed in public commits.

Project Goals and Future Development

The project is an ongoing independent engineering initiative exploring:

- AI-powered embedded voice assistants.
- Real-time audio processing on resource-constrained hardware.
- FreeRTOS-based embedded system architecture.
- Cloud-connected conversational AI.
- Edge AI and local inference.
- Hardware and software integration.
- Improved reliability, documentation and developer accessibility.

Maintainer

Rick Das (RKEX)

Independent Developer | Computer Science Honours with Research Student

GitHub: https://github.com/RKEX

License

This project is licensed under the MIT License.

Copyright (c) 2026 Rick Das

See the "LICENSE" (LICENSE) file for details.
