/*
  ===========================================================
  PROJECT ALEXA - ESP32-S3 Voice Assistant
  (v25.9 GEMINI 3.8 LIVE — STARTUP FADE-IN + TAIL CUTOFF FIX)
  - ADDED: 10ms (240-sample) smooth fade-in on utterance start to
           eliminate MAX98357A pop/clipping
  - FIXED: Trailing word cutoff (added geminiAudioActive to WStype_BIN
           authorization so final PCM chunks are never dropped)
  - KEPT: All v25.8 features untouched (God Mode 3-attempt strict auth,
          800 kHz I2C Smart 60/30 FPS, anti-clipping limiter, WDT fix,
          WS loop fix, 12x512 DMA, 128KB PSRAM buffer, 1x Boot Beep,
          Sci-Fi Boot TTS, Conversation Mode)
  ===========================================================
*/

#include <esp_heap_caps.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_NeoPixel.h>
#include "driver/i2s_std.h"
#include <base64.h>
#include <time.h>
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/stream_buffer.h>
#include <freertos/semphr.h>
#include "esp_system.h"
#include "esp_wifi.h"
#include <WiFiManager.h>
#include <WebSocketsClient.h>

extern "C" {
  #include "esp_wn_iface.h"
  #include "esp_wn_models.h"
  #include "model_path.h"
}

// ============================================================
// ---------------------- CONFIG -----------------------------
// ============================================================
#define WIFI_SSID        "Gandiva 2.4G"
#define WIFI_PASSWORD    "YOUR_WIFI_PASSWORD"

#define GEMINI_MODEL          "gemini-3.8-live"
#define GEMINI_BRIDGE_HOST    "alexa-server-f10a.onrender.com"
#define GEMINI_BRIDGE_PATH    "/ws/gemini-bridge"

#define APPS_SCRIPT_URL  "https://script.google.com/macros/s/AKfycbwRwNIy_Rk-bi4c2KrJGGilmBi7VJYytRkHRFLd6NaRCH9TugQ5LJ-pNX5ol0m6i7Yb/exec"
#define RENDER_SCIENCE_QUERY_URL "https://alexa-server-f10a.onrender.com/api/science/query"
#define EDGE_SERVER_BASE "https://alexa-server-f10a.onrender.com" 

#define DEFAULT_CITY "Barasat"
#define DEFAULT_PIN  "700124"
#define DEFAULT_STATE "West Bengal"
#define DEFAULT_COUNTRY "India"

#define LAT "22.7261"
#define LON "88.4750"

#define MIC_SD   8
#define MIC_WS   46
#define MIC_SCK  9

// Speaker Pins for MAX98357A
#define SWAP_SPK_BCLK_LRC false

#define SPK_DIN  3
#if SWAP_SPK_BCLK_LRC
  #define SPK_LRC  11
  #define SPK_BCLK 10
#else
  #define SPK_LRC  10
  #define SPK_BCLK 11
#endif

#define OLED_SDA 41
#define OLED_SCL 42
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C

#define RGB_PIN 48
#define NUM_LEDS 1
#define ARC_LED_PIN 4

#define SAMPLE_RATE      16000
#define RECORD_SECONDS   4
#define RECORD_BYTES     (SAMPLE_RATE * 2 * RECORD_SECONDS)
#define WAV_HEADER_SIZE  44
#define MAX_WAV_SIZE     (RECORD_BYTES + WAV_HEADER_SIZE)

#define TLS_MUTEX_WAIT_MS         65000 
#define REQUIRE_ALEXA_WAKE_WORD   true

// ============================================================
// ---------------------- GLOBALS ----------------------------
// ============================================================
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
Adafruit_NeoPixel rgb(NUM_LEDS, RGB_PIN, NEO_GRB + NEO_KHZ800);

WebSocketsClient geminiWS;
static bool geminiWsInitialized = false;
volatile bool geminiWsConnected = false;
volatile bool geminiSetupComplete = false;
volatile bool geminiTurnComplete = false;
volatile bool geminiAudioActive = false;
volatile bool geminiLiveError = false;
volatile bool geminiLiveSessionActive = false;
volatile bool conversationMode = false;
volatile unsigned long lastConversationActivityMs = 0;
volatile bool geminiMicStreaming = false;
volatile float geminiMicRms = 0.0f;
volatile unsigned long lastUserVoiceMs = 0;
volatile bool geminiBargeIn = false;
volatile uint8_t geminiBargeCandidateChunks = 0;
volatile unsigned long geminiBargeInStartedMs = 0;
volatile size_t geminiAudioBytes = 0;
volatile bool currentTurnProducedAudio = false;
volatile bool weatherSpeakPending = false;
volatile bool toolResponseAudioExpected = false;

#define ALEXA_WAKE_QUERY_WINDOW_MS 4000UL
#define GOD_PASSCODE_WINDOW_MS     6000UL
#define GOD_AUTH_MAX_ATTEMPTS      3
volatile unsigned long alexaWakeUntil = 0;
volatile bool alexaWakeQueryWindowActive = false;
volatile bool alexaQueryReceivedThisTurn = false;
volatile bool alexaQueryStartedThisTurn = false;
volatile unsigned long alexaWakeDetectedAtMs = 0;
volatile uint8_t alexaSpeechCandidateChunks = 0;

esp_wn_iface_t *wakenet = nullptr;
model_iface_data_t *wakenetModelData = nullptr;
char wakewordModelName[64] = {0};
static int16_t wakeNetFrame[512];
static size_t wakeNetFrameCount = 0;
static int wakeNetChunkSamples = 0;
volatile bool bootAudioActive = false;
volatile bool currentTurnAlexaAuthorized = false;

String geminiInputTranscript = "";
String geminiOutputTranscript = "";
String geminiFinalInputBuffer = "";
String sessionResumptionHandle = "";
static volatile bool geminiResumeAttempt = false;
static uint8_t geminiResumeFailures = 0;
volatile unsigned long geminiWsConnectedAtMs = 0;

SemaphoreHandle_t geminiDone = NULL;
SemaphoreHandle_t geminiConnectDone = NULL;
StreamBufferHandle_t geminiAudioStream = NULL;
i2s_chan_handle_t spk_tx_handle = NULL;
static const char* GEMINI_VOICE = "Callirrhoe";

#define GEMINI_MIC_CHUNK_SAMPLES 640       // 40 ms @ 16 kHz
#define GEMINI_B64_BUFFER_SIZE 2048
#define GEMINI_WS_AUDIO_JSON_SIZE 2048
static char geminiB64Buffer[GEMINI_B64_BUFFER_SIZE];
static char geminiWsAudioJson[GEMINI_WS_AUDIO_JSON_SIZE];
#define GEMINI_AUDIO_STREAM_BYTES 131072   // 128 KB PSRAM ring buffer for smooth playback
volatile unsigned long lastSpeakerWriteMs = 0;
volatile uint32_t geminiAudioDroppedBytes = 0;

static uint8_t* geminiPendingAudioBuffer = nullptr;
static size_t geminiPendingAudioBytes = 0;
#define GEMINI_PENDING_AUDIO_BYTES 131072

WiFiServer alarmBeepServer(8081);
WiFiClient alarmBeepClient;
volatile bool alarmBeepServing = false;
uint32_t alarmBeepSample = 0;
uint32_t alarmBeepTotalSamples = 0;

i2s_chan_handle_t mic_rx_handle = NULL;
SemaphoreHandle_t micI2SMutex = NULL;
volatile bool micEnabled = false;
volatile bool aiSpeakingMicLock = false;
volatile bool isSystemBooting = true; 

volatile int bootProgress = 0;
volatile bool bootAudioFinished = false;
volatile bool geminiLiveReady = false; 

enum Mood { IDLE, LISTENING, THINKING, SPEAKING, HAPPY, MISCHIEVOUS, WEATHER_MOOD, ALARM_MOOD, ERROR_MOOD };
volatile Mood currentMood = IDLE;

enum SystemState { SYS_IDLE, SYS_LISTENING, SYS_PROCESSING, SYS_API_FETCH, SYS_WHATSAPP_READ, SYS_SPEAKING, SYS_COOLDOWN };
volatile SystemState sysState = SYS_IDLE;
volatile bool isGodMode = false; 

volatile unsigned long lastNetworkActivityMs = 0; 
volatile bool awaitingGodModeAuth = false;
volatile bool godAuthPromptPending = false;
volatile uint8_t godAuthAttempts = 0;

struct AlarmSlot { bool active; int hour; int minute; String message; };
AlarmSlot alarms[5];
int alarmCount = 0;

char gApiActivity[40] = "";
volatile bool weatherFetchUi = false; 
portMUX_TYPE uiStateMux = portMUX_INITIALIZER_UNLOCKED;
String cachedWeatherLine = "Barasat, West Bengal.";
volatile float gWeatherTemp = 28, gWeatherHumidity = 70;
String gWeatherCondition = "clear";
String gAstronomySunrise = "05:45";
String gAstronomySunset = "17:30";
String gLatestAlert = "No new alerts.";
bool gHasAlerts = false;

volatile unsigned long wakeCooldownUntil = 0;
volatile int currentVolume = 21;

volatile unsigned long modeNoticeUntil = 0;
char modeNoticeText[20] = "";

#define WIFI_RADAR_REFRESH_MS 15000UL
#define WIFI_RADAR_MAX_POINTS 8
volatile uint8_t wifiRadarCount = 0;
volatile uint8_t wifiRadarMax = 0;
volatile float wifiRadarShownMax = 0.0f;
volatile int8_t wifiRadarRssi[WIFI_RADAR_MAX_POINTS] = {0};
volatile uint32_t wifiRadarKey[WIFI_RADAR_MAX_POINTS] = {0};
volatile int8_t wifiRadarX[WIFI_RADAR_MAX_POINTS] = {0};
volatile int8_t wifiRadarY[WIFI_RADAR_MAX_POINTS] = {0};
volatile int8_t wifiRadarTargetX[WIFI_RADAR_MAX_POINTS] = {0};
volatile int8_t wifiRadarTargetY[WIFI_RADAR_MAX_POINTS] = {0};
volatile int8_t wifiRadarTargetRssi[WIFI_RADAR_MAX_POINTS] = {0};
volatile uint8_t wifiRadarAlpha[WIFI_RADAR_MAX_POINTS] = {0};
volatile uint8_t wifiRadarTargetAlpha[WIFI_RADAR_MAX_POINTS] = {0};
volatile unsigned long wifiRadarLastScanMs = 0;
volatile bool wifiRadarScanRunning = false;

SemaphoreHandle_t tlsMutex = NULL;
uint8_t* globalWavBuffer = nullptr;

// ============================================================
// --------------- NETWORK WORKER -----------------------------
// ============================================================
enum NetworkJobType {
  NET_JOB_SCIENCE,
  NET_JOB_APPSCRIPT,
  NET_JOB_WEATHER,
  NET_JOB_ALERTS
};

struct NetworkJob {
  NetworkJobType type;
  String text1;
  String result;
  bool ok;
  SemaphoreHandle_t done;
};

QueueHandle_t networkJobQueue = NULL;

void speak(String text, String userMsg, Mood faceMood);
void speakBoot();
void setMood(Mood m);
void playBootBeep1x();
void playAlarmBeep3x();
bool fetchScienceAnswer(const String& query, String& answer);
String callAppsScriptAPI(const String& endpoint);
String callAppsScriptAPIDirect(const String& endpoint);
static void stopGeminiLiveConversation(bool closeSocket = false);
static bool sendLiveText(const String& text, bool waitForTurn);
static void clearPendingGeminiAudio();
static void releasePendingGeminiAudio();
static void queueGeminiPcm(const uint8_t* data, size_t len);
static void enterConversationMode();
static void geminiWsEvent(WStype_t type, uint8_t * payload, size_t length);
static void resetWakeNetState();

// ============================================================
// ---------------------- HELPER FUNCTIONS --------------------
// ============================================================

String urlEncode(String str) {
  String encodedString = "";
  for (int i = 0; i < str.length(); i++){
    char c = str.charAt(i);
    if (isalnum(c) || c == '.' || c == ',' || c == '-' || c == '_' || c == '~' || c == '!' || c == '?') {
      encodedString += c;
    } else if (c == ' ') {
      encodedString += "+"; 
    } else {
      char buf[4];
      sprintf(buf, "%%%02X", (unsigned char)c);
      encodedString += buf;
    }
  }
  return encodedString;
}

String jsonEscape(const String &s) {
  String out;
  out.reserve(s.length() + 16);
  for (size_t i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (c < 0x20) {
          char buf[8];
          sprintf(buf, "\\u%04x", c);
          out += buf;
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

void initNetwork() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFiManager wifiManager;
  wifiManager.setConfigPortalTimeout(180);

  if (!wifiManager.autoConnect("Alexa_Setup_AP")) {
    Serial.println("❌ WiFi captive portal timeout. Restarting...");
    delay(1000);
    ESP.restart();
  }

  WiFi.setSleep(false);
  Serial.println("\n🌐 WiFi connected successfully (Power-Save OFF).");
  Serial.print("📡 IP Address: ");
  Serial.println(WiFi.localIP());

  configTime(19800, 0, "pool.ntp.org", "time.google.com");

  Serial.println("🔎 [BOOT] Checking backend health endpoint...");
  WiFiClientSecure wakeClient;
  wakeClient.setInsecure();
  wakeClient.setTimeout(10000);
  HTTPClient http;
  bool backendHealthOk = false;
  for (int attempt = 1; attempt <= 5; ++attempt) {
    if (WiFi.status() != WL_CONNECTED) break;
    if (http.begin(wakeClient, String(EDGE_SERVER_BASE) + "/health")) {
      http.setTimeout(10000);
      int code = http.GET();
      Serial.printf("⚡ [Backend Health] attempt=%d/5 HTTP=%d\n", attempt, code);
      backendHealthOk = (code >= 200 && code < 300);
      http.end();
      if (backendHealthOk) break;
    }
    if (attempt < 5) delay(2000);
  }
  wakeClient.stop();
  delay(200);
}

void maintainNetwork() {
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.disconnect();
    WiFi.reconnect();
    unsigned long startT = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - startT < 5000) delay(100);
    WiFi.setSleep(false);
  }
}

uint32_t wifiBssidHash(const uint8_t *bssid) {
  uint32_t h = 2166136261UL;
  for (int i = 0; i < 6; i++) { h ^= bssid[i]; h *= 16777619UL; }
  return h;
}

void applyWifiRadarSnapshot(int n) {
  uint32_t newKey[WIFI_RADAR_MAX_POINTS] = {0};
  int8_t newRssi[WIFI_RADAR_MAX_POINTS] = {0};
  int8_t newX[WIFI_RADAR_MAX_POINTS] = {0};
  int8_t newY[WIFI_RADAR_MAX_POINTS] = {0};
  uint8_t count = (uint8_t)min(n, WIFI_RADAR_MAX_POINTS);

  for (uint8_t i = 0; i < count; i++) {
    newRssi[i] = (int8_t)constrain(WiFi.RSSI(i), -100, -20);
    const uint8_t *bssid = WiFi.BSSID(i);
    newKey[i] = bssid ? wifiBssidHash(bssid) : (0x9E3779B9UL ^ i);
    float a = ((newKey[i] & 0xFFFF) / 65535.0f) * TWO_PI;
    int ring = map((int)newRssi[i], -100, -20, 26, 6);
    newX[i] = (int8_t)(64 + (int)(cosf(a) * ring));
    newY[i] = (int8_t)(32 + (int)(sinf(a) * ring));
  }

  portENTER_CRITICAL(&uiStateMux);
  for (uint8_t slot = 0; slot < WIFI_RADAR_MAX_POINTS; slot++) wifiRadarTargetAlpha[slot] = 0;

  for (uint8_t i = 0; i < count; i++) {
    int slot = -1;
    for (uint8_t j = 0; j < WIFI_RADAR_MAX_POINTS; j++) { if (wifiRadarKey[j] == newKey[i] && wifiRadarAlpha[j] > 0) { slot = j; break; } }
    if (slot < 0) { for (uint8_t j = 0; j < WIFI_RADAR_MAX_POINTS; j++) { if (wifiRadarTargetAlpha[j] == 0 && wifiRadarAlpha[j] == 0) { slot = j; break; } } }
    if (slot < 0) { uint8_t weakest = 0; for (uint8_t j = 1; j < WIFI_RADAR_MAX_POINTS; j++) { if (wifiRadarTargetRssi[j] < wifiRadarTargetRssi[weakest]) weakest = j; } slot = weakest; }

    wifiRadarKey[slot] = newKey[i];
    wifiRadarTargetX[slot] = newX[i];
    wifiRadarTargetY[slot] = newY[i];
    wifiRadarTargetRssi[slot] = newRssi[i];
    wifiRadarTargetAlpha[slot] = 255;
  }

  wifiRadarCount = count;
  wifiRadarMax = (uint8_t)min(n, 32);
  portEXIT_CRITICAL(&uiStateMux);
}

void updateWifiRadarAnimation() {
  portENTER_CRITICAL(&uiStateMux);
  for (uint8_t i = 0; i < WIFI_RADAR_MAX_POINTS; i++) {
    int x = wifiRadarX[i]; int y = wifiRadarY[i];
    int tx = wifiRadarTargetX[i]; int ty = wifiRadarTargetY[i];
    int rssi = wifiRadarRssi[i]; int trssi = wifiRadarTargetRssi[i];
    int alpha = wifiRadarAlpha[i]; int ta = wifiRadarTargetAlpha[i];

    x += (tx - x) / 5; y += (ty - y) / 5; rssi += (trssi - rssi) / 5;
    if (x == wifiRadarX[i] && x != tx) x += (tx > x) ? 1 : -1;
    if (y == wifiRadarY[i] && y != ty) y += (ty > y) ? 1 : -1;
    if (rssi == wifiRadarRssi[i] && rssi != trssi) rssi += (trssi > rssi) ? 1 : -1;

    if (alpha < ta) alpha = min(255, alpha + 18);
    else if (alpha > ta) alpha = max(0, alpha - 18);

    wifiRadarX[i] = (int8_t)x; wifiRadarY[i] = (int8_t)y;
    wifiRadarRssi[i] = (int8_t)rssi; wifiRadarAlpha[i] = (uint8_t)alpha;
  }
  float shown = wifiRadarShownMax; float target = (float)wifiRadarMax;
  shown += (target - shown) * 0.12f;
  if (fabsf(target - shown) < 0.05f) shown = target;
  wifiRadarShownMax = shown;
  portEXIT_CRITICAL(&uiStateMux);
}

void updateWifiRadarCache() {
  if (!isGodMode) return;
  if (WiFi.status() != WL_CONNECTED) return;

  const unsigned long now = millis();
  const bool audioBusy = geminiAudioActive ||
      (geminiAudioStream && xStreamBufferBytesAvailable(geminiAudioStream) > 0) ||
      sysState == SYS_SPEAKING || conversationMode || sysState == SYS_LISTENING;

  if (wifiRadarScanRunning) {
    int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) {
      if (audioBusy) {
        esp_err_t stopErr = esp_wifi_scan_stop();
        if (stopErr == ESP_OK || stopErr == ESP_ERR_WIFI_STATE) {
          WiFi.scanDelete();
          wifiRadarScanRunning = false;
        }
      }
      return;
    }

    wifiRadarScanRunning = false;
    if (n >= 0) applyWifiRadarSnapshot(n);
    WiFi.scanDelete();
    return;
  }

  if (audioBusy || sysState != SYS_IDLE) return;
  if (now - wifiRadarLastScanMs < WIFI_RADAR_REFRESH_MS) return;

  wifiRadarLastScanMs = now;
  int result = WiFi.scanNetworks(true, false, false, 120);
  if (result == WIFI_SCAN_RUNNING) {
    wifiRadarScanRunning = true;
  } else if (result >= 0) {
    applyWifiRadarSnapshot(result);
    WiFi.scanDelete();
  }
}

void setupOLED() {
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setClock(800000); // 800 kHz Fast-Mode+ I2C for 60 FPS OLED with low CPU load
  display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  display.clearDisplay(); display.display();
}

void setupRGB() { rgb.begin(); rgb.setBrightness(60); rgb.show(); }

// ============================================================
/* ESP-SR WakeNet: pre-trained Alexa model from srmodels.bin */
static bool setupWakeNet() {
  srmodel_list_t *models = esp_srmodel_init("model");
  if (!models) {
    Serial.println("❌ [WakeNet] Model partition not found.");
    return false;
  }

  char *modelName = esp_srmodel_filter(models, ESP_WN_PREFIX, "alexa");
  if (!modelName) {
    Serial.println("❌ [WakeNet] Trained Alexa model not found.");
    return false;
  }

  strlcpy(wakewordModelName, modelName, sizeof(wakewordModelName));
  wakenet = (esp_wn_iface_t *)esp_wn_handle_from_name(modelName);
  if (!wakenet) return false;

  wakenetModelData = wakenet->create(modelName, DET_MODE_90);
  if (!wakenetModelData) return false;

  wakeNetChunkSamples = wakenet->get_samp_chunksize(wakenetModelData);
  if (wakeNetChunkSamples <= 0 || wakeNetChunkSamples > (int)(sizeof(wakeNetFrame) / sizeof(wakeNetFrame[0]))) {
    wakenetModelData = nullptr;
    wakenet = nullptr;
    return false;
  }

  wakeNetFrameCount = 0;
  Serial.printf("✅ [WakeNet] Alexa model ready: %s (%d samples/frame).\n",
                wakewordModelName, wakeNetChunkSamples);
  return true;
}

static bool feedWakeNet(const int16_t *pcm, size_t samples) {
  if (!wakenet || !wakenetModelData || wakeNetChunkSamples <= 0 || !pcm) return false;

  for (size_t i = 0; i < samples; ++i) {
    wakeNetFrame[wakeNetFrameCount++] = pcm[i];
    if (wakeNetFrameCount == (size_t)wakeNetChunkSamples) {
      int detected = wakenet->detect(wakenetModelData, wakeNetFrame);
      wakeNetFrameCount = 0;
      if (detected != 0) return true;
    }
  }
  return false;
}

static void resetWakeNetState() {
  wakeNetFrameCount = 0;
  if (wakenet && wakenetModelData && wakeNetChunkSamples > 0) {
    static int16_t zeroFrame[512] = {0};
    for (int i = 0; i < 45; i++) {
      wakenet->detect(wakenetModelData, zeroFrame);
    }
  }
}

// ============================================================
// ---------------- I2S & MICROPHONE --------------------------
// ============================================================
void setupI2SMic() {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  i2s_new_channel(&chan_cfg, NULL, &mic_rx_handle);
  
  i2s_std_config_t std_cfg = {
    .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
    .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = (gpio_num_t)MIC_SCK, .ws = (gpio_num_t)MIC_WS, .dout = I2S_GPIO_UNUSED, .din = (gpio_num_t)MIC_SD, .invert_flags = {false, false, false} },
  };
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
  i2s_channel_init_std_mode(mic_rx_handle, &std_cfg);
  
  if (!micEnabled) { i2s_channel_enable(mic_rx_handle); micEnabled = true; }
  Serial.println("🎤 [MIC] I2S Microphone initialized.");
}

void pauseMic() {
  if (!mic_rx_handle) return;
  if (micI2SMutex && xSemaphoreTake(micI2SMutex, pdMS_TO_TICKS(250)) != pdTRUE) return;

  if (micEnabled) {
    esp_err_t err = i2s_channel_disable(mic_rx_handle);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
      micEnabled = false;
    }
  }
  if (micI2SMutex) xSemaphoreGive(micI2SMutex);
}

void resumeMic() {
  if (!mic_rx_handle) return;
  if (micI2SMutex && xSemaphoreTake(micI2SMutex, pdMS_TO_TICKS(250)) != pdTRUE) return;

  bool enabledNow = micEnabled;
  if (!enabledNow) {
    esp_err_t err = i2s_channel_enable(mic_rx_handle);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
      micEnabled = true;
      enabledNow = true;
      delay(15);
    }
  }

  if (enabledNow) {
    size_t bytesRead = 0;
    int32_t dump[256];
    for (int i = 0; i < 3; i++) {
      esp_err_t err = i2s_channel_read(mic_rx_handle, dump, sizeof(dump), &bytesRead, pdMS_TO_TICKS(20));
      if (err != ESP_OK) break;
    }
  }
  if (micI2SMutex) xSemaphoreGive(micI2SMutex);
}

// ============================================================
// ----------------------- SPEAKER & AUDIO --------------------
// ============================================================
static void configureSpeakerPins(int bclkPin, int lrcPin, int dinPin) {
  if (spk_tx_handle) {
    i2s_channel_disable(spk_tx_handle);
    i2s_del_channel(spk_tx_handle);
    spk_tx_handle = NULL;
  }

  i2s_chan_config_t tx_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  tx_cfg.dma_desc_num = 12;   // Larger DMA cushion (~256 ms) to eliminate voice breaking
  tx_cfg.dma_frame_num = 512;
  tx_cfg.auto_clear = true;

  if (i2s_new_channel(&tx_cfg, &spk_tx_handle, NULL) != ESP_OK) {
    spk_tx_handle = NULL;
    return;
  }

  i2s_std_config_t tx_std = {
    .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(24000),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
      I2S_DATA_BIT_WIDTH_16BIT,
      I2S_SLOT_MODE_STEREO
    ),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = (gpio_num_t)bclkPin,
      .ws   = (gpio_num_t)lrcPin,
      .dout = (gpio_num_t)dinPin,
      .din  = I2S_GPIO_UNUSED,
      .invert_flags = {false, false, false}
    },
  };
  tx_std.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
  tx_std.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT; // MAX98357A clock lock fix

  if (i2s_channel_init_std_mode(spk_tx_handle, &tx_std) != ESP_OK) {
    i2s_del_channel(spk_tx_handle);
    spk_tx_handle = NULL;
    return;
  }
  i2s_channel_enable(spk_tx_handle);
}

void setupSpeaker() {
  if (geminiAudioStream) {
    vStreamBufferDelete(geminiAudioStream);
    geminiAudioStream = NULL;
  }

  geminiAudioStream = xStreamBufferCreateWithCaps(GEMINI_AUDIO_STREAM_BYTES, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!geminiAudioStream) {
    geminiAudioStream = xStreamBufferCreate(32768, 1);
  }

  configureSpeakerPins(SPK_BCLK, SPK_LRC, SPK_DIN);
  Serial.printf("🔈 [SPEAKER] Active I2S pins set to: DIN=%d BCLK=%d LRC=%d (32-bit slot, 12x512 DMA)\n", SPK_DIN, SPK_BCLK, SPK_LRC);
  Serial.println("🔔 [SPEAKER] Playing 1x boot beep...");
  playBootBeep1x();
}

static void speakerHardwareReset() {
  if (!spk_tx_handle) return;
  i2s_channel_disable(spk_tx_handle);
  delay(2);
  i2s_channel_enable(spk_tx_handle);
}

static void clearPendingGeminiAudio() {
  geminiPendingAudioBytes = 0;
}

static void releasePendingGeminiAudio() {
  if (!geminiPendingAudioBuffer || geminiPendingAudioBytes == 0) return;
  if (!aiSpeakingMicLock) {
    aiSpeakingMicLock = true;
    pauseMic();
    Serial.println("🔇 [MIC OFF] Authorized pending response is starting; microphone paused.");
  }
  geminiAudioActive = true;
  currentTurnProducedAudio = true;
  lastNetworkActivityMs = millis();
  lastSpeakerWriteMs = millis();
  sysState = SYS_SPEAKING;
  setMood(isGodMode ? MISCHIEVOUS : (weatherSpeakPending ? WEATHER_MOOD : SPEAKING));
  geminiAudioBytes += geminiPendingAudioBytes;
  queueGeminiPcm(geminiPendingAudioBuffer, geminiPendingAudioBytes);
  geminiPendingAudioBytes = 0;
}

static void flushGeminiAudio() {
  geminiBargeIn = false;
  geminiAudioActive = false;

  if (geminiAudioStream) {
    xStreamBufferReset(geminiAudioStream);
  }
}

static void queueGeminiPcm(const uint8_t* data, size_t len) {
  if (!geminiAudioStream || !data || !len) return;

  size_t totalSent = 0;
  const TickType_t sendWait = pdMS_TO_TICKS(8);
  uint8_t zeroSendRetries = 0;
  while (totalSent < len) {
    size_t sent = xStreamBufferSend(
      geminiAudioStream,
      data + totalSent,
      len - totalSent,
      sendWait
    );

    if (sent == 0) {
      if (++zeroSendRetries < 7) continue;
      size_t dropped = len - totalSent;
      geminiAudioDroppedBytes += (uint32_t)dropped;
      break;
    }
    zeroSendRetries = 0;
    totalSent += sent;
  }
}

static void speakerAudioTask(void* pvParameters) {
  (void)pvParameters;

  uint8_t raw[1024];
  int16_t stereoBuf[1024];

  uint32_t bufferWaitStartedMs = 0;
  bool speakerPrimed = false;
  uint16_t fadeInSamples = 0;

  for (;;) {
    if (!geminiAudioStream || !spk_tx_handle) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }

    // 256 ms jitter pre-buffer (12288 bytes @ 24kHz 16-bit mono) absorbs Wi-Fi/Render jitter
    if (!speakerPrimed && geminiAudioActive) {
      size_t queuedBeforeStart = xStreamBufferBytesAvailable(geminiAudioStream);
      if (bufferWaitStartedMs == 0) bufferWaitStartedMs = millis();
      if (queuedBeforeStart < 12288 && millis() - bufferWaitStartedMs < 280) {
        vTaskDelay(pdMS_TO_TICKS(3));
        continue;
      }
      speakerPrimed = true;
      fadeInSamples = 240; // 10ms fade-in @ 24kHz to eliminate startup pop/clipping
      bufferWaitStartedMs = 0;
    }

    size_t got = xStreamBufferReceive(
      geminiAudioStream,
      raw,
      sizeof(raw),
      pdMS_TO_TICKS(100)
    );

    if (!got) {
      // Turn-aware tail timeout: wait 950ms after turnComplete, or 1600ms mid-turn
      const unsigned long tailTimeoutMs = geminiTurnComplete ? 950UL : 1600UL;
      if (geminiAudioActive && (millis() - lastSpeakerWriteMs > tailTimeoutMs)) {
        geminiAudioActive = false;
        speakerPrimed = false;
        fadeInSamples = 0;
        bufferWaitStartedMs = 0;

        if (aiSpeakingMicLock) {
          aiSpeakingMicLock = false;
          resumeMic();
          resetWakeNetState();
          Serial.println("🎤 [MIC ON] Assistant playback finished; microphone re-enabled.");
        }

        // God Mode auth: auto-open 6s passcode window up to 3 attempts, then return to normal mode
        if (awaitingGodModeAuth) {
          if (godAuthPromptPending || godAuthAttempts < GOD_AUTH_MAX_ATTEMPTS) {
            godAuthPromptPending = false;
            godAuthAttempts++;
            alexaWakeQueryWindowActive = true;
            alexaWakeUntil = millis() + GOD_PASSCODE_WINDOW_MS;
            alexaWakeDetectedAtMs = millis();
            alexaQueryStartedThisTurn = true;
            alexaQueryReceivedThisTurn = true;
            currentTurnAlexaAuthorized = true;
            geminiTurnComplete = false;
            sysState = SYS_LISTENING;
            setMood(LISTENING);
            Serial.printf("🔐 [GOD AUTH] Passcode listening window OPEN (6s) [Attempt %u/%u] — say passcode now.\n",
                          (unsigned)godAuthAttempts, (unsigned)GOD_AUTH_MAX_ATTEMPTS);
          } else {
            awaitingGodModeAuth = false;
            godAuthPromptPending = false;
            godAuthAttempts = 0;
            alexaWakeQueryWindowActive = false;
            alexaWakeUntil = 0;
            currentTurnAlexaAuthorized = conversationMode;
            sysState = conversationMode ? SYS_LISTENING : SYS_IDLE;
            setMood(conversationMode ? LISTENING : IDLE);
            wakeCooldownUntil = millis() + 1000;
            Serial.println("🔐 [GOD AUTH] 3 wrong attempts reached; staying in normal Alexa mode.");
          }
        } else if (sysState == SYS_SPEAKING) {
          if (conversationMode) {
            sysState = SYS_LISTENING;
            setMood(LISTENING);
          } else {
            sysState = SYS_IDLE;
            setMood(IDLE);
            wakeCooldownUntil = millis() + 1200; // Block ghost wakeup after playback
          }
        }
      }
      continue;
    }

    if (got & 1U) --got;
    if (!got) continue;

    geminiAudioActive = true;
    lastSpeakerWriteMs = millis();

    const size_t monoSamples = got / sizeof(int16_t);
    const int16_t* mono = reinterpret_cast<const int16_t*>(raw);

    for (size_t i = 0; i < monoSamples; ++i) {
      // Smooth anti-clipping gain + soft-knee limiter for MAX98357A
      int32_t v = ((int32_t)mono[i] * (int32_t)currentVolume) / 30;
      int32_t magnitude = (v < 0) ? -v : v;
      if (magnitude > 15000) {
        magnitude = 15000 + ((magnitude - 15000) / 5);
        if (magnitude > 18500) magnitude = 18500;
        v = (v < 0) ? -magnitude : magnitude;
      }
      v = constrain(v, -18500, 18500);

      // Smooth 10ms fade-in on utterance start to eliminate MAX98357A pop/clipping
      if (fadeInSamples > 0) {
        int32_t ramp = 240 - fadeInSamples;
        v = (v * ramp) / 240;
        fadeInSamples--;
      }

      const int16_t sample = (int16_t)v;
      stereoBuf[i * 2]     = sample;
      stereoBuf[i * 2 + 1] = sample;
    }

    size_t bytesToWrite = monoSamples * 2 * sizeof(int16_t);
    size_t offset = 0;
    uint8_t writeRetries = 0;

    while (offset < bytesToWrite) {
      size_t written = 0;
      esp_err_t err = i2s_channel_write(
        spk_tx_handle,
        reinterpret_cast<const uint8_t*>(stereoBuf) + offset,
        bytesToWrite - offset,
        &written,
        pdMS_TO_TICKS(100)
      );

      if (err != ESP_OK) {
        writeRetries++;
        if (writeRetries < 3) {
          vTaskDelay(pdMS_TO_TICKS(1));
          continue;
        }
        speakerHardwareReset();
        vTaskDelay(pdMS_TO_TICKS(2));
        size_t recoveredWritten = 0;
        esp_err_t recoveredErr = i2s_channel_write(
          spk_tx_handle,
          reinterpret_cast<const uint8_t*>(stereoBuf) + offset,
          bytesToWrite - offset,
          &recoveredWritten,
          pdMS_TO_TICKS(100)
        );
        if (recoveredErr == ESP_OK && recoveredWritten > 0) {
          offset += recoveredWritten;
          writeRetries = 0;
          continue;
        }
        break;
      }

      if (written == 0) break;
      writeRetries = 0;
      offset += written;
    }
  }
}

static bool containsConversationStartPhrase(const String& text) {
  String s = text;
  s.toLowerCase();
  s.trim();

  if (s.indexOf("turn on conversation mode") >= 0 ||
      s.indexOf("enable conversation mode") >= 0 ||
      s.indexOf("start conversation mode") >= 0 ||
      s.indexOf("conversation mode on") >= 0) {
    return true;
  }

  const bool mentionsConversationMode =
      s.indexOf("conversation") >= 0 && s.indexOf("mode") >= 0;
  const bool explicitlyRequestsOff =
      s.indexOf("turn off") >= 0 ||
      s.indexOf("disable") >= 0 ||
      s.indexOf("deactivate") >= 0 ||
      s.indexOf("mode off") >= 0 ||
      s.indexOf("stop conversation") >= 0 ||
      s.indexOf("end conversation") >= 0;

  return mentionsConversationMode && !explicitlyRequestsOff;
}

static bool containsConversationEndPhrase(const String& text) {
  String s = text;
  s.toLowerCase();
  return s.indexOf("stop listening") >= 0 ||
         s.indexOf("go to sleep") >= 0 ||
         s.indexOf("end conversation") >= 0 ||
         s.indexOf("end the conversation") >= 0 ||
         s.indexOf("goodbye alexa") >= 0 ||
         s.indexOf("bye alexa") >= 0 ||
         s.indexOf("turn off conversation mode") >= 0 ||
         s.indexOf("disable conversation mode") >= 0 ||
         s.indexOf("conversation mode off") >= 0;
}

static void enterConversationMode() {
  conversationMode = true;
  alexaWakeQueryWindowActive = false;
  alexaWakeUntil = 0;
  alexaQueryReceivedThisTurn = false;
  alexaQueryStartedThisTurn = false;
  alexaWakeDetectedAtMs = 0;
  alexaSpeechCandidateChunks = 0;
  currentTurnAlexaAuthorized = true;
  lastConversationActivityMs = millis();
  sysState = SYS_LISTENING;
  setMood(LISTENING);
  Serial.println("🟢 [Alexa] CONVERSATION MODE ON");
}

static void enterAlexaStandby() {
  conversationMode = false;
  alexaWakeQueryWindowActive = false;
  alexaWakeUntil = 0;
  alexaQueryReceivedThisTurn = false;
  alexaQueryStartedThisTurn = false;
  alexaWakeDetectedAtMs = 0;
  alexaSpeechCandidateChunks = 0;
  lastConversationActivityMs = millis();
  flushGeminiAudio();
  resetWakeNetState();
  sysState = SYS_IDLE;
  setMood(IDLE);
  wakeCooldownUntil = millis() + 1000;
  Serial.println("🔵 [Alexa] STANDBY — waiting for 'Alexa'");
}

void allocatePSRAM() {
  globalWavBuffer = (uint8_t *)ps_malloc(MAX_WAV_SIZE);
  geminiPendingAudioBuffer = (uint8_t *)ps_malloc(GEMINI_PENDING_AUDIO_BYTES);
}

void setMood(Mood m) {
  currentMood = m; uint32_t color = 0;
  switch (m) {
    case IDLE:         color = rgb.Color(0, 30, 60);   break;
    case LISTENING:    color = rgb.Color(0, 120, 255); break;
    case THINKING:     color = rgb.Color(255, 140, 0); break;
    case SPEAKING:     color = rgb.Color(0, 255, 90);  break;
    case HAPPY:        color = rgb.Color(255, 220, 0); break;
    case MISCHIEVOUS:  color = rgb.Color(180, 0, 255); break;
    case WEATHER_MOOD: color = rgb.Color(0, 200, 255); break;
    case ALARM_MOOD:
    case ERROR_MOOD:   color = rgb.Color(255, 0, 0);   break;
  }
  rgb.setPixelColor(0, color); rgb.show();
}

// ============================================================
// ---------------------- DISPLAY ENGINE ----------------------
// ============================================================
void drawGodNetworkHud(unsigned long now) {
  const int cx = 64, cy = 32;
  const int r = 30;

  display.drawLine(cx-r, cy-r/2, cx-r, cy-r+4, WHITE); display.drawLine(cx-r, cy-r+4, cx-r+4, cy-r, WHITE); display.drawLine(cx-r+4, cy-r, cx-r/2, cy-r, WHITE);
  display.drawLine(cx+r, cy-r/2, cx+r, cy-r+4, WHITE); display.drawLine(cx+r, cy-r+4, cx+r-4, cy-r, WHITE); display.drawLine(cx+r-4, cy-r, cx+r/2, cy-r, WHITE);
  display.drawLine(cx-r, cy+r/2, cx-r, cy+r-4, WHITE); display.drawLine(cx-r, cy+r-4, cx-r+4, cy+r, WHITE); display.drawLine(cx-r+4, cy+r, cx-r/2, cy+r, WHITE);
  display.drawLine(cx+r, cy+r/2, cx+r, cy+r-4, WHITE); display.drawLine(cx+r, cy+r-4, cx+r-4, cy+r, WHITE); display.drawLine(cx+r-4, cy+r, cx+r/2, cy+r, WHITE);

  display.drawCircle(cx, cy, r-4, WHITE); display.drawCircle(cx, cy, r-16, WHITE);

  float spinAngle = (now % 4000) * (TWO_PI / 4000.0f);
  display.drawLine(cx + cosf(spinAngle)*(r-4), cy + sinf(spinAngle)*(r-4), cx + cosf(spinAngle+PI)*(r-4), cy + sinf(spinAngle+PI)*(r-4), WHITE);
  display.drawLine(cx + cosf(spinAngle+PI/2)*(r-4), cy + sinf(spinAngle+PI/2)*(r-4), cx + cosf(spinAngle-PI/2)*(r-4), cy + sinf(spinAngle-PI/2)*(r-4), WHITE);

  float sweepAngle = (now % 2500) * (TWO_PI / 2500.0f);
  display.drawLine(cx, cy, cx + cosf(sweepAngle)*(r-4), cy + sinf(sweepAngle)*(r-4), WHITE);
  display.drawLine(cx, cy, cx + cosf(sweepAngle-0.1f)*(r-4), cy + sinf(sweepAngle-0.1f)*(r-4), WHITE);

  updateWifiRadarAnimation();
  
  portENTER_CRITICAL(&uiStateMux);
  int strongIdx = -1; int maxRssi = -100;
  for (uint8_t i = 0; i < WIFI_RADAR_MAX_POINTS; i++) {
    uint8_t alpha = wifiRadarAlpha[i];
    if (alpha == 0) continue;
    int px = wifiRadarX[i]; int py = wifiRadarY[i];
    int dx = px - cx; int dy = py - cy;
    if (dx * dx + dy * dy <= (r-4) * (r-4)) {
      display.drawPixel(px, py, WHITE);
      if (alpha > 150) { display.drawCircle(px, py, 2, WHITE); display.drawPixel(px, py, WHITE); }
      if (wifiRadarRssi[i] > maxRssi) { maxRssi = wifiRadarRssi[i]; strongIdx = i; }
    }
  }

  if (strongIdx >= 0 && (now / 200) % 2 == 0) {
    int px = wifiRadarX[strongIdx]; int py = wifiRadarY[strongIdx];
    display.drawLine(px-4, py-4, px-2, py-4, WHITE); display.drawLine(px-4, py-4, px-4, py-2, WHITE);
    display.drawLine(px+4, py+4, px+2, py+4, WHITE); display.drawLine(px+4, py+4, px+4, py-2, WHITE);
    display.drawLine(px-4, py+4, px-2, py+4, WHITE); display.drawLine(px-4, py+4, px-4, py+2, WHITE);
    display.drawLine(px+4, py-4, px+2, py-4, WHITE); display.drawLine(px+4, py-4, px+4, py-2, WHITE);
  }
  float shownAp = wifiRadarShownMax;
  portEXIT_CRITICAL(&uiStateMux);

  display.setTextSize(1); display.setTextColor(WHITE);
  display.setCursor(0, 0); display.print("TGT:"); display.print((int)shownAp);
  display.setCursor(108, 0); display.print("UHF");
  display.setCursor(0, 56); display.print("SYS");
  display.setCursor(102, 56); display.print("SCAN");
}

void drawGodListeningHud(unsigned long now) {
  const int cx = 64, cy = 32; float t = now * 0.010f;
  display.drawRoundRect(7, 8, 114, 45, 3, WHITE); display.drawFastHLine(14, cy, 100, WHITE);
  for (int i = 0; i < 15; i++) { int h = 3 + (int)(fabsf(sinf(t + i * 0.63f)) * 15.0f); int x = 14 + i * 7; display.drawFastVLine(x, cy - h, h * 2 + 1, WHITE); }
  display.drawCircle(cx, cy, 4, WHITE); display.fillCircle(cx, cy, 1, WHITE);
  display.setTextSize(1); display.setCursor(31, 55); display.print("VOICE INTERCEPT");
}

void drawGodProcessingHud(unsigned long now) {
  const int cx = 64, cy = 31; float t = now * 0.0035f; int nodeX[6], nodeY[6];
  for (int i = 0; i < 6; i++) { float a = t + i * (TWO_PI / 6.0f); int r = 12 + ((i & 1) ? 5 : 0); nodeX[i] = cx + (int)(cosf(a) * r); nodeY[i] = cy + (int)(sinf(a) * r); }
  display.drawRect(8, 7, 112, 44, WHITE);
  for (int i = 0; i < 6; i++) { int j = (i + 1) % 6; display.drawLine(nodeX[i], nodeY[i], nodeX[j], nodeY[j], WHITE); display.drawLine(cx, cy, nodeX[i], nodeY[i], WHITE); display.fillCircle(nodeX[i], nodeY[i], ((now / 180UL + i) % 4 == 0) ? 3 : 2, WHITE); }
  int scanY = 8 + (int)((now / 20UL) % 42UL); display.drawFastHLine(10, scanY, 108, WHITE);
  display.drawCircle(cx, cy, 5, WHITE); display.fillCircle(cx, cy, ((now / 120UL) % 2) ? 2 : 1, WHITE);
  display.setTextSize(1); display.setCursor(42, 55); display.print("NEURAL CORE");
}

void drawGodSpeakingHud(unsigned long now) {
  const int cx = 64, cy = 31;
  display.drawRoundRect(5, 7, 118, 45, 3, WHITE); display.drawFastHLine(10, cy, 108, WHITE);
  for (int i = 0; i < 17; i++) { int x = 10 + i * 6; int h = 2 + (int)(fabsf(sinf(now * 0.012f + i * 0.82f)) * 17.0f); if (i == 8) h += 4; display.drawFastVLine(x, cy - h, h * 2 + 1, WHITE); }
  display.drawCircle(cx, cy, 21, WHITE); display.fillCircle(cx, cy, 2, WHITE);
  display.setTextSize(1); display.setCursor(45, 55); display.print("VOICE LINK");
}

void drawGodActivationHud(unsigned long now, bool activating) {
  unsigned long remaining = modeNoticeUntil > now ? modeNoticeUntil - now : 0;
  unsigned long elapsed = 4500UL > remaining ? 4500UL - remaining : 0;
  float p = constrain(elapsed / 4500.0f, 0.0f, 1.0f);
  const int cx = 64, cy = 29; int r = activating ? (int)(3 + p * 17.0f) : (int)(20 - p * 17.0f); if (r < 2) r = 2;
  display.drawCircle(cx, cy, r, WHITE); display.drawCircle(cx, cy, max(2, r - 6), WHITE); display.drawFastHLine(15, cy, 98, WHITE); display.drawFastVLine(cx, 8, 42, WHITE);
  float a = ((int)(elapsed * 0.16f) % 360) * DEG_TO_RAD; display.drawLine(cx, cy, cx + (int)(cosf(a) * 21), cy + (int)(sinf(a) * 21), WHITE);
  int bar = activating ? (int)(p * 108.0f) : 108 - (int)(p * 108.0f); display.drawRect(10, 52, 108, 6, WHITE); display.fillRect(10, 52, constrain(bar, 0, 108), 6, WHITE);
  display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(36, 0); display.print(activating ? "GOD'S EYE" : "ALEXA MODE"); display.setCursor(35, 41); display.print(activating ? "ONLINE" : "TERMINATED");
}

void displayTask(void * pvParameters) {
  (void)pvParameters;
  uint32_t lastArcUpdateMs = 0; int lastArcPwm = -1;

  for(;;) {
    unsigned long now = millis();
    int arcPwm;
    if (isSystemBooting) { arcPwm = (sin(now / 30.0) * 127.5) + 127.5; } 
    else if (sysState == SYS_LISTENING) { arcPwm = 255; } 
    else if (sysState == SYS_SPEAKING) { arcPwm = (sin(now / 80.0) * 127.5) + 127.5; } 
    else { float breathWave = (sin(now / 1500.0) + 1.0) / 2.0; arcPwm = (breathWave * breathWave * 200.0f) + 20; }
    
    if (arcPwm != lastArcPwm && (now - lastArcUpdateMs >= 16 || lastArcPwm < 0)) {
      analogWrite(ARC_LED_PIN, arcPwm); lastArcPwm = arcPwm; lastArcUpdateMs = now;
    }

    display.clearDisplay();

    if (isSystemBooting) {
      int progressWidth = constrain(bootProgress, 0, 100);
      float angle = now * 0.005;
      display.drawCircle(64, 22, 12, WHITE); display.drawCircle(64, 22, 4, WHITE);
      display.drawLine(64, 22, 64 + cos(angle)*12, 22 + sin(angle)*12, WHITE); display.drawPixel(64 + cos(angle+PI)*16, 22 + sin(angle+PI)*16, WHITE);
      display.drawRect(14, 42, 100, 8, WHITE); display.fillRect(14, 42, progressWidth, 8, WHITE);
      display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(26, 54);
      if ((now / 500) % 3 == 0) display.print("SYSTEM INIT."); else if ((now / 500) % 3 == 1) display.print("SYSTEM INIT.."); else display.print("SYSTEM INIT...");
    }
    else if (awaitingGodModeAuth) {
       int cx = 64, cy = 28;
       display.drawRoundRect(cx-8, cy-4, 16, 14, 2, WHITE); 
       display.drawCircle(cx, cy-4, 5, WHITE); 
       display.fillRect(cx-4, cy-4, 9, 5, BLACK); 
       display.drawLine(cx-5, cy-4, cx-5, cy, WHITE);
       display.drawLine(cx+5, cy-4, cx+5, cy, WHITE);
       display.fillCircle(cx, cy+3, 2, WHITE); 
       
       if (sysState == SYS_LISTENING) {
           float t = now * 0.010f;
           for (int i = 0; i < 3; i++) {
               int h = 4 + (int)(fabsf(sinf(t + i)) * 10.0f);
               display.drawFastVLine(cx - 20 - i*6, cy + 5 - h, h*2, WHITE);
               display.drawFastVLine(cx + 20 + i*6, cy + 5 - h, h*2, WHITE);
           }
           display.setTextSize(1); display.setTextColor(WHITE);
           display.setCursor(16, 52); display.print("AWAITING PASSCODE");
       } 
       else if (sysState == SYS_PROCESSING) {
           float a = now * 0.005f;
           display.drawCircle(cx, cy, 18, WHITE);
           display.drawLine(cx, cy, cx + cosf(a)*18, cy + sinf(a)*18, WHITE);
           display.setTextSize(1); display.setTextColor(WHITE);
           display.setCursor(20, 52); display.print("VERIFYING...");
       } 
       else if (sysState == SYS_SPEAKING) {
           float t = now * 0.012f;
           for (int i = 0; i < 4; i++) {
               int h = 6 + (int)(fabsf(sinf(t + i)) * 16.0f);
               display.drawFastVLine(cx - 20 - i*6, cy + 5 - h, h*2, WHITE);
               display.drawFastVLine(cx + 20 + i*6, cy + 5 - h, h*2, WHITE);
           }
           display.setTextSize(1); display.setTextColor(WHITE);
           display.setCursor(16, 52); display.print("AUTHENTICATING...");
       }

       if ((now / 200) % 2 == 0) { display.drawRect(2, 2, 124, 60, WHITE); } 
    }
    else if (isGodMode && sysState == SYS_IDLE && modeNoticeUntil <= now) { drawGodNetworkHud(now); }
    else if (modeNoticeUntil > now) { drawGodActivationHud(now, isGodMode); }
    else if (sysState == SYS_LISTENING) {
      if (isGodMode) {
        drawGodListeningHud(now);
      } else {
        int heights[5];
        for(int i = 0; i < 5; i++) heights[i] = random(10, 40);
        for(int i = 0; i < 5; i++) display.fillRoundRect(28 + i*16, 32 - heights[i]/2, 8, heights[i], 3, WHITE);
        display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(28, 54);
        display.print(conversationMode ? "CONVO LIVE..." : "LISTENING...");
      }
    }
    else if (sysState == SYS_PROCESSING) {
      if (isGodMode) {
        drawGodProcessingHud(now);
      } else {
        int offset1 = sin(now / 150.0) * 8; 
        int offset2 = sin((now / 150.0) + PI/4) * 8; 
        int offset3 = sin((now / 150.0) + PI/2) * 8;
        display.fillCircle(64 - 24, 30 + offset1, 6, WHITE); 
        display.fillCircle(64, 30 + offset2, 6, WHITE); 
        display.fillCircle(64 + 24, 30 + offset3, 6, WHITE);
        display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(34, 54); display.print("THINKING...");
      }
    }
    else if (sysState == SYS_API_FETCH) {
       display.fillRect(0, 0, 128, 64, BLACK);
       char apiLabel[40];
       portENTER_CRITICAL(&uiStateMux);
       snprintf(apiLabel, sizeof(apiLabel), "%s", gApiActivity[0] ? gApiActivity : "API");
       portEXIT_CRITICAL(&uiStateMux);
      
      display.setTextColor(WHITE); display.setTextSize(1); display.setCursor(2, 1);
      int16_t x1, y1; uint16_t w, h; 
      display.getTextBounds(apiLabel, 0, 0, &x1, &y1, &w, &h);
      display.setCursor((128 - w) / 2, 5); display.print(apiLabel);

       const int cx = 64, cy = 32;
       char labelUpper[40];
       snprintf(labelUpper, sizeof(labelUpper), "%s", apiLabel);
       for (size_t i = 0; labelUpper[i]; ++i) labelUpper[i] = (char)toupper((unsigned char)labelUpper[i]);

      if (weatherFetchUi) {
        display.drawRoundRect(0, 0, 128, 64, 4, WHITE);
        display.drawRoundRect(3, 3, 122, 12, 2, WHITE);
        display.setTextSize(1); display.setCursor(34, 6);
        display.drawRoundRect(4, 18, 58, 28, 3, WHITE);
        display.drawRoundRect(66, 18, 58, 28, 3, WHITE);
        display.setCursor(10, 22); display.print("TEMP");
        display.setCursor(72, 22); display.print("HUMID");
        display.setCursor(10, 52); display.print("FETCHING");
        display.setCursor(84, 52); display.print("DATA...");
      } else {
        display.drawRoundRect(0, 0, 128, 64, 4, WHITE);
        display.drawRoundRect(3, 3, 122, 12, 2, WHITE);
        display.setTextSize(1); display.setCursor(40, 6);
        display.drawRoundRect(4, 18, 36, 28, 3, WHITE);
        display.drawRoundRect(46, 18, 36, 28, 3, WHITE);
        display.drawRoundRect(88, 18, 36, 28, 3, WHITE);
        display.setCursor(12, 22); display.print("LINK");
        display.setCursor(95, 22); display.print("DATA");
        display.fillCircle(22, 36, 3, WHITE);
        display.fillCircle(64, 36, 3, WHITE);
        display.fillCircle(106, 36, 3, WHITE);
      }
      
      if (strstr(labelUpper, "FLIGHT") != nullptr || strstr(labelUpper, "AIRSPACE") != nullptr) {
        display.drawCircle(cx, cy, 18, WHITE);
        display.drawFastHLine(cx - 22, cy, 44, WHITE);
        display.drawFastVLine(cx, cy - 22, 44, WHITE);
        int offset = (now / 40) % 36;
        int px = cx - 18 + offset;
        int py = cy + 10 - (offset / 2);
        display.fillTriangle(px, py, px - 6, py + 4, px + 2, py + 2, WHITE);
        display.fillTriangle(px, py, px - 6, py - 4, px + 2, py - 2, WHITE);
        display.drawLine(px - 6, py + 4, px - 6, py - 4, WHITE);
      }
      else if (strstr(labelUpper, "ISRO") != nullptr) {
        display.drawCircle(cx, cy, 14, WHITE); display.drawCircle(cx, cy, 2, WHITE);
        float a = (now % 1500UL) * 0.00418f; 
        display.drawLine(cx, cy, cx + (int)(cos(a)*14), cy + (int)(sin(a)*14), WHITE);
        int satX = cx + (int)(cos(a + 2.5f) * 20.0f); int satY = cy + (int)(sin(a + 2.5f) * 10.0f);
        display.fillRect(satX - 3, satY - 2, 6, 4, WHITE); display.drawLine(satX - 7, satY, satX + 7, satY, WHITE);
      } 
      else if (strstr(labelUpper, "DONKI") != nullptr) {
        display.fillCircle(cx, cy, 8, WHITE);
        for(int i=0; i<6; i++) {
           float angle = (now * 0.002) + (i * TWO_PI / 6.0);
           int flareLen = 12 + (sin(now * 0.01 + i) * 6); 
           display.drawLine(cx + cos(angle)*10, cy + sin(angle)*10, cx + cos(angle)*flareLen, cy + sin(angle)*flareLen, WHITE);
        }
      } 
      else if (strstr(labelUpper, "NEO") != nullptr || strstr(labelUpper, "ASTEROID") != nullptr) {
        int offset = (now / 20) % 40;
        int ax = cx + 20 - offset; int ay = cy - 20 + offset;
        display.fillCircle(ax, ay, 4, WHITE);
        display.drawLine(ax+4, ay-4, ax+16, ay-16, WHITE);
        display.drawLine(ax+2, ay-5, ax+10, ay-13, WHITE);
        display.drawLine(ax+5, ay-2, ax+13, ay-10, WHITE);
      }
      else if (strstr(labelUpper, "ECLIPSE") != nullptr) {
        display.fillCircle(cx, cy, 12, WHITE); 
        int offset = -24 + (int)((now / 50) % 48);
        display.fillCircle(cx + offset, cy, 12, BLACK); 
        display.drawCircle(cx, cy, 12, WHITE); 
      }
      else if (strstr(labelUpper, "EXOPLANET") != nullptr) {
        display.drawRoundRect(cx-18, cy-4, 36, 8, 4, WHITE); 
        display.fillCircle(cx, cy, 10, BLACK); 
        display.fillCircle(cx, cy, 7, WHITE); 
        display.drawLine(cx-18, cy-1, cx-8, cy+2, WHITE); display.drawLine(cx+8, cy+2, cx+18, cy-1, WHITE);
      }
      else if (strstr(labelUpper, "APOD") != nullptr) {
        display.drawRoundRect(cx-14, cy-10, 28, 20, 3, WHITE);
        display.fillRect(cx-6, cy-13, 12, 3, WHITE);
        display.drawCircle(cx, cy, 6, WHITE); display.fillCircle(cx, cy, 2, WHITE);
        if ((now / 500) % 2 == 0) display.fillCircle(cx+9, cy-6, 2, WHITE);
      }
      else if (strstr(labelUpper, "QUAKE") != nullptr) {
        display.drawFastHLine(cx - 25, cy, 50, WHITE);
        int offset = (now / 50) % 50;
        for(int i = -20; i < 20; i+=4) {
           int spike = (sin((i - offset) * 0.5) * 12);
           display.drawLine(cx + i, cy, cx + i + 2, cy - spike, WHITE);
           display.drawLine(cx + i + 2, cy - spike, cx + i + 4, cy, WHITE);
        }
      }
      else if (strstr(labelUpper, "WMM") != nullptr || strstr(labelUpper, "MAGNETIC") != nullptr) {
        display.drawRoundRect(cx-10, cy-12, 20, 24, 10, WHITE);
        display.fillRoundRect(cx-5, cy-12, 10, 24, 5, BLACK);
        display.fillRect(cx-10, cy-12, 20, 10, BLACK); 
        display.fillRect(cx-10, cy-12, 6, 8, WHITE);
        display.fillRect(cx+4, cy-12, 6, 8, WHITE);
        int wave = (now / 150) % 3;
        if(wave >= 0) { display.drawFastHLine(cx-8, cy-16, 4, WHITE); display.drawFastHLine(cx+4, cy-16, 4, WHITE); }
        if(wave >= 1) { display.drawFastHLine(cx-10, cy-20, 8, WHITE); display.drawFastHLine(cx+2, cy-20, 8, WHITE); }
      }
      else if (strstr(labelUpper, "HABITABILITY") != nullptr) {
        display.drawCircle(cx, cy, 14, WHITE);
        display.drawLine(cx-14, cy, cx-6, cy, WHITE); display.drawLine(cx-6, cy, cx-3, cy-8, WHITE);
        display.drawLine(cx-3, cy-8, cx+3, cy+8, WHITE); display.drawLine(cx+3, cy+8, cx+6, cy, WHITE);
        display.drawLine(cx+6, cy, cx+14, cy, WHITE);
      }
      else if (strstr(labelUpper, "NASA") != nullptr) {
        display.fillCircle(cx, cy, 5, WHITE); 
        display.drawLine(cx - 14, cy - 2, cx + 14, cy + 2, WHITE); display.drawLine(cx - 14, cy - 1, cx + 14, cy + 3, WHITE);
        float a = (now % 2000UL) * 0.00314f; 
        int px = cx + (int)(cos(a)*18); int py = cy + (int)(sin(a)*8);
        display.drawCircle(px, py, 2, WHITE); display.drawPixel(px, py, BLACK);
      } 
      else if (strstr(labelUpper, "GMAIL") != nullptr) {
        display.drawRect(cx - 16, cy - 10, 32, 20, WHITE);
        display.drawLine(cx - 16, cy - 10, cx, cy + 2, WHITE);
        display.drawLine(cx + 16, cy - 10, cx, cy + 2, WHITE);
        if ((now / 300) % 2 == 0) display.drawFastHLine(cx - 6, cy - 2, 12, WHITE); 
      } 
      else if (strstr(labelUpper, "CALENDAR") != nullptr) {
        display.drawRoundRect(cx-12, cy-10, 24, 22, 2, WHITE);
        display.drawLine(cx-8, cy-12, cx-8, cy-8, WHITE); display.drawLine(cx+8, cy-12, cx+8, cy-8, WHITE);
        display.drawFastHLine(cx-12, cy-3, 24, WHITE);
        if ((now / 500) % 2 == 0) display.fillRect(cx-6, cy+2, 5, 5, WHITE);
      }
      else if (strstr(labelUpper, "TO-DO") != nullptr) {
        display.drawRect(cx-14, cy-12, 5, 5, WHITE); display.drawFastHLine(cx-5, cy-10, 18, WHITE);
        display.drawRect(cx-14, cy-2, 5, 5, WHITE); display.drawFastHLine(cx-5, cy, 18, WHITE);
        display.drawRect(cx-14, cy+8, 5, 5, WHITE); display.drawFastHLine(cx-5, cy+10, 18, WHITE);
        if ((now / 400) % 2 == 0) { display.drawLine(cx-13, cy-10, cx-12, cy-8, WHITE); display.drawLine(cx-12, cy-8, cx-10, cy-14, WHITE); }
      }
      else if (strstr(labelUpper, "WEATHER") != nullptr || strstr(labelUpper, "AIR") != nullptr) {
        display.fillCircle(cx - 6, cy + 2, 6, WHITE); display.fillCircle(cx + 6, cy + 2, 6, WHITE);
        display.fillCircle(cx, cy - 4, 8, WHITE); display.drawFastHLine(cx - 6, cy + 8, 12, WHITE);
        if ((now / 200) % 2 == 0) { display.drawLine(cx - 4, cy + 12, cx - 8, cy + 16, WHITE); display.drawLine(cx + 4, cy + 12, cx, cy + 16, WHITE); }
      }
      else {
        float t = now * 0.003;
        for(int i=0; i<3; i++) {
            float angle = t + (i * (2.0 * PI) / 3.0); 
            int nx = cx + (int)(cos(angle) * 16); int ny = cy + (int)(sin(angle) * 12);
            display.drawCircle(nx, ny, 3, WHITE); display.drawLine(cx, cy, nx, ny, WHITE);
            if ((now / 100) % 3 == i) display.fillCircle(nx, ny, 1, WHITE);
        }
        display.drawCircle(cx, cy, 6, WHITE); 
        if ((now / 200) % 2 == 0) display.fillCircle(cx, cy, 3, WHITE);
      }
      display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(24, 54); display.print("FETCHING...");
    }
    else if (sysState == SYS_WHATSAPP_READ) {
      display.fillRoundRect(44, 16, 40, 24, 4, WHITE); 
      display.fillTriangle(44, 36, 44, 46, 52, 40, WHITE);
      display.setTextColor(BLACK); display.setCursor(50, 24); display.print("WA");
      display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(20, 54); display.print("READING MESSAGE...");
    }
    else if (sysState == SYS_SPEAKING) {
      if (isGodMode) {
        drawGodSpeakingHud(now);
      } else {
        if (currentMood == WEATHER_MOOD) {
           display.drawRoundRect(0, 0, 128, 64, 3, WHITE); 
           display.drawRoundRect(4, 4, 58, 36, 2, WHITE); 
           display.drawRoundRect(66, 4, 58, 36, 2, WHITE); 
           display.drawRoundRect(4, 44, 120, 16, 2, WHITE);
           display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(10, 10); display.print("TEMP:");
           display.setTextSize(2); display.setCursor(10, 22); display.print((int)gWeatherTemp); 
           display.setTextSize(1); display.print("c");
           display.setCursor(72, 10); display.print("HUMID:"); 
           display.setTextSize(2); display.setCursor(72, 22); display.print((int)gWeatherHumidity); 
           display.setTextSize(1); display.print("%");
           int16_t x1, y1; uint16_t w, h; 
           display.getTextBounds(gWeatherCondition, 0, 0, &x1, &y1, &w, &h);
           display.setCursor(64 - w/2, 48); display.print(gWeatherCondition);
        } 
        else if (currentMood == ALARM_MOOD) {
           bool flash = ((now / 250) % 2 == 0);
           if (flash) { 
             display.fillCircle(64, 28, 16, WHITE); display.setTextColor(BLACK); 
             display.setTextSize(2); display.setCursor(58, 20); display.print("!"); 
           } else { 
             display.drawCircle(64, 28, 16, WHITE); display.setTextColor(WHITE); 
             display.setTextSize(2); display.setCursor(58, 20); display.print("!"); 
           }
           display.setTextSize(1); display.setTextColor(WHITE); display.setCursor(40, 52); display.print("ALARMING");
        } 
        else {
           for (int i = -2; i <= 2; i++) {
              int barH = 10 + abs(sin(now / 100.0 + i * 0.5) * 20); 
              display.fillRoundRect(64 + i*16 - 6, 32 - barH/2, 12, barH, 4, WHITE);
           }
        }
      }
    }
    else if (sysState == SYS_IDLE) {
      if (isGodMode) {
        drawGodNetworkHud(now);
      } else {
        long idleTime = (long)(now - wakeCooldownUntil);
        if (idleTime > 12000) {
          display.fillRoundRect(38 - 12, 32 - 2, 24, 4, 2, WHITE); 
          display.fillRoundRect(90 - 12, 32 - 2, 24, 4, 2, WHITE);
          display.drawLine(26, 32, 20, 36, WHITE); display.drawLine(30, 32, 24, 37, WHITE);
          display.drawLine(102, 32, 108, 36, WHITE); display.drawLine(98, 32, 104, 37, WHITE);
          int zState = (now / 400) % 4; 
          display.setTextColor(WHITE);
          if (zState >= 1) { display.setTextSize(1); display.setCursor(64, 20); display.print("z"); }
          if (zState >= 2) { display.setTextSize(2); display.setCursor(78, 10); display.print("Z"); }
          if (zState >= 3) { display.setTextSize(3); display.setCursor(100, -4); display.print("Z"); }
        }
        else {
          if (idleTime < 0) idleTime = 0;
          int cycle = (idleTime / 1500) % 6; 
          int shiftX = 0; bool mischievous = false;
          if (cycle == 1) shiftX = -8; 
          else if (cycle == 3) shiftX = 8; 
          else if (cycle == 5) mischievous = true;

          bool blink = ((now % 3500) < 150); 
          float blinkPhase = blink ? 1.0 : 0.0;

          for (int eye = 0; eye < 2; eye++) {
             int cx = (eye == 0) ? 38 + shiftX : 90 + shiftX; 
             int w = 26; int h = 20; 
             int eyeX = cx - w/2; int eyeY = 32 - h/2;
             
             display.fillRoundRect(eyeX, eyeY, w, h, 8, WHITE);
             if (eye == 0) {
               display.fillTriangle(eyeX, eyeY + h/3, eyeX - 6, eyeY - 2, eyeX + 6, eyeY + h/2, WHITE);
               display.drawLine(eyeX + 4, eyeY + 2, eyeX - 4, eyeY - 6, WHITE);
               display.drawLine(eyeX + 10, eyeY + 1, eyeX + 2, eyeY - 7, WHITE);
             } else {
               display.fillTriangle(eyeX + w, eyeY + h/3, eyeX + w + 6, eyeY - 2, eyeX + w - 6, eyeY + h/2, WHITE);
               display.drawLine(eyeX + w - 4, eyeY + 2, eyeX + w + 4, eyeY - 6, WHITE);
               display.drawLine(eyeX + w - 10, eyeY + 1, eyeX + w - 2, eyeY - 7, WHITE);
             }
             if (mischievous) display.fillTriangle(eyeX-8, eyeY-4, eyeX+w+8, eyeY+h/2, eyeX+w+8, eyeY-12, BLACK);
             
             if (blinkPhase > 0) { 
               display.fillRect(eyeX - 8, eyeY - 4, w + 16, h + 8, BLACK); 
               display.fillRoundRect(eyeX, 32, w, 3, 1, WHITE); 
               if (eye == 0) {
                   display.drawLine(eyeX + 2, 32, eyeX - 4, 36, WHITE);
                   display.drawLine(eyeX + 6, 32, eyeX, 37, WHITE);
               } else {
                   display.drawLine(eyeX + w - 2, 32, eyeX + w + 4, 36, WHITE);
                   display.drawLine(eyeX + w - 6, 32, eyeX + w, 37, WHITE);
               }
             }
          }
        }
      }
    }
    display.display();
    // Smart Dynamic FPS: 60 FPS (16ms) for Eyes/Radar/Listening, 30 FPS (33ms) during Speaking/API Fetch
    const bool heavyIo = (sysState == SYS_SPEAKING || sysState == SYS_API_FETCH || geminiAudioActive);
    vTaskDelay(pdMS_TO_TICKS(heavyIo ? 33 : 16));
  }
}

// ============================================================
// ----------------- APIs AND HELPER FUNCTIONS ----------------
// ============================================================

int httpGetFollowingRedirect(const String& url, String& responseOut, int maxRedirects = 3) {
  String currentUrl = url;
  for (int hop = 0; hop <= maxRedirects; hop++) {
    vTaskDelay(pdMS_TO_TICKS(10)); // Yield to IDLE0 watchdog before TLS handshake
    WiFiClientSecure client; client.setInsecure(); client.setTimeout(15000); client.setHandshakeTimeout(15000);
    HTTPClient http; http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS); http.setReuse(false); http.setTimeout(15000);
    http.addHeader("User-Agent", "Mozilla/5.0 (ESP32)");
    static const char* headerKeys[] = {"Location"}; http.collectHeaders(headerKeys, 1);
    if (!http.begin(client, currentUrl)) { http.end(); client.stop(); return -1; }
    int httpCode = http.GET();
    vTaskDelay(pdMS_TO_TICKS(10)); // Yield after GET
    if (httpCode == HTTP_CODE_FOUND || httpCode == HTTP_CODE_MOVED_PERMANENTLY || httpCode == 303 || httpCode == 307 || httpCode == 308) {
      String location = http.header("Location"); http.end(); client.stop();
      if (location.length() == 0) return httpCode;
      currentUrl = location;
      vTaskDelay(pdMS_TO_TICKS(15));
      continue;
    }
    if (httpCode == 200) responseOut = http.getString();
    http.end(); client.stop(); return httpCode;
  }
  return -1;
}

String scienceApiLabel(const String& query) {
  String t = query; t.toLowerCase();
  if (t.indexOf("air traffic") >= 0 || t.indexOf("flight") >= 0 || t.indexOf("airspace") >= 0) return "FLIGHT RADAR";
  if (t.indexOf("vedas") >= 0) return "ISRO VEDAS";
  if (t.indexOf("bhoonidhi") >= 0 || t.indexOf("nisar") >= 0 || t.indexOf("cartosat") >= 0 || t.indexOf("isro") >= 0) return "ISRO BHOONIDHI";
  if (t.indexOf("solar weather") >= 0 || t.indexOf("solar flare") >= 0 || t.indexOf("cme") >= 0 || t.indexOf("space weather") >= 0 || t.indexOf("donki") >= 0) return "NASA DONKI";
  if (t.indexOf("asteroid") >= 0 || t.indexOf("neo") >= 0) return "NASA NEO";
  if (t.indexOf("eclipse") >= 0) return "NASA ECLIPSE";
  if (t.indexOf("exoplanet") >= 0) return "NASA EXOPLANET";
  if (t.indexOf("apod") >= 0 || t.indexOf("picture of the day") >= 0) return "NASA APOD";
  if (t.indexOf("nasa") >= 0) return "NASA";
  if (t.indexOf("earthquake") >= 0 || t.indexOf("quake") >= 0) return "USGS QUAKE";
  if (t.indexOf("magnetic") >= 0 || t.indexOf("geomagnetic") >= 0) return "WMM2025";
  if (t.indexOf("habitability") >= 0 || t.indexOf("life") >= 0) return "HABITABILITY";
  if (t.indexOf("aqi") >= 0 || t.indexOf("air quality") >= 0) return "AIR QUALITY";
  if (t.indexOf("weather") >= 0 || t.indexOf("temperature") >= 0) return "WEATHER DATA";
  return "RESEARCH"; 
}

void showApiActivity(const String& apiName) { portENTER_CRITICAL(&uiStateMux); snprintf(gApiActivity, sizeof(gApiActivity), "%s", apiName.c_str()); portEXIT_CRITICAL(&uiStateMux); weatherFetchUi = false; sysState = SYS_API_FETCH; }
void beginWeatherFetchUi() { portENTER_CRITICAL(&uiStateMux); snprintf(gApiActivity, sizeof(gApiActivity), "%s", "WEATHER"); weatherFetchUi = true; portEXIT_CRITICAL(&uiStateMux); sysState = SYS_API_FETCH; }
void endWeatherFetchUi() { portENTER_CRITICAL(&uiStateMux); weatherFetchUi = false; portEXIT_CRITICAL(&uiStateMux); }

static void refreshWeather();
void refreshWeatherUser() { beginWeatherFetchUi(); refreshWeather(); endWeatherFetchUi(); }

bool fetchScienceAnswerDirect(const String& query, String& answer);
String callAppsScriptAPIDirect(const String& endpoint);
void refreshWeatherDirect();
void refreshAlertsDirect();

static String runNetworkJob(NetworkJob& job) {
  if (!networkJobQueue || !job.done) return "Servers unreachable.";
  job.result = ""; job.ok = false;
  NetworkJob* jobPtr = &job;
  if (xQueueSend(networkJobQueue, &jobPtr, pdMS_TO_TICKS(1000)) != pdTRUE) return "Network worker busy.";
  if (xSemaphoreTake(job.done, pdMS_TO_TICKS(TLS_MUTEX_WAIT_MS + 65000)) != pdTRUE) return "Network request timed out.";
  return job.result;
}

bool fetchScienceAnswer(const String& query, String& answer) {
  NetworkJob job{}; job.type = NET_JOB_SCIENCE; job.text1 = query;
  job.done = xSemaphoreCreateBinary(); if (!job.done) { answer = "Network worker unavailable."; return false; }
  answer = runNetworkJob(job); bool ok = job.ok; vSemaphoreDelete(job.done); return ok;
}

String callAppsScriptAPI(const String& endpoint) {
  NetworkJob job{}; job.type = NET_JOB_APPSCRIPT; job.text1 = endpoint;
  job.done = xSemaphoreCreateBinary(); if (!job.done) return "Network worker unavailable.";
  String res = runNetworkJob(job); vSemaphoreDelete(job.done); return res;
}

String callAppsScriptAPIDirect(const String& endpoint) {
  lastNetworkActivityMs = millis(); maintainNetwork();
  if (xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(TLS_MUTEX_WAIT_MS)) != pdTRUE) return "Data unavailable";
  String url = String(APPS_SCRIPT_URL) + "?action=" + endpoint;
  String response; int code = httpGetFollowingRedirect(url, response); String payload = (code == 200) ? response : "Data unavailable";
  xSemaphoreGive(tlsMutex); return payload;
}

static void refreshWeather() {
  NetworkJob job{}; job.type = NET_JOB_WEATHER; job.done = xSemaphoreCreateBinary();
  if (!job.done) { return; }
  (void)runNetworkJob(job);
  vSemaphoreDelete(job.done);
}

static void networkWorkerTask(void* pvParameters) {
  (void)pvParameters;
  NetworkJob* job = nullptr;
  for (;;) {
    if (xQueueReceive(networkJobQueue, &job, portMAX_DELAY) == pdTRUE && job) {
      switch (job->type) {
        case NET_JOB_SCIENCE: { String answer; job->ok = fetchScienceAnswerDirect(job->text1, answer); job->result = answer; break; }
        case NET_JOB_APPSCRIPT: job->result = callAppsScriptAPIDirect(job->text1); job->ok = (job->result != "Data unavailable"); break;
        case NET_JOB_WEATHER: refreshWeatherDirect(); job->ok = true; break;
        case NET_JOB_ALERTS: refreshAlertsDirect(); job->ok = true; break;
      }
      xSemaphoreGive(job->done);
      vTaskDelay(pdMS_TO_TICKS(10)); // Yield to IDLE0 watchdog
    }
  }
}

bool fetchScienceAnswerDirect(const String& query, String& answer) {
  lastNetworkActivityMs = millis(); 
  if (WiFi.status() != WL_CONNECTED) { answer = "I cannot reach the science server right now."; return false; }
  
  String apiName = scienceApiLabel(query); showApiActivity(apiName); String url;
  if (apiName == "FLIGHT RADAR") {
      String city = DEFAULT_CITY; int overIdx = query.indexOf("over ");
      if (overIdx >= 0) city = query.substring(overIdx + 5); else { int inIdx = query.indexOf("in "); if (inIdx >= 0) city = query.substring(inIdx + 3); }
      url = String(EDGE_SERVER_BASE) + "/api/godseye/airspace?city=" + urlEncode(city);
  } else { url = String(RENDER_SCIENCE_QUERY_URL) + "?q=" + urlEncode(query) + "&city=" + urlEncode(DEFAULT_CITY); }
  
  bool ok = false;
  if (xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(TLS_MUTEX_WAIT_MS)) == pdTRUE) {
    vTaskDelay(pdMS_TO_TICKS(10));
    WiFiClientSecure client; client.setInsecure(); client.setTimeout(30000);
    HTTPClient http; http.setReuse(false); http.setTimeout(30000);
    if (http.begin(client, url)) {
      int code = http.GET();
      if (code == HTTP_CODE_OK) {
        JsonDocument doc;
        if (!deserializeJson(doc, http.getString())) {
          ok = doc["success"] | false;
          answer = doc["answer"] | "No result.";
        }
      }
      http.end();
    }
    client.stop();
    xSemaphoreGive(tlsMutex);
  }
  return ok;
}

void refreshWeatherDirect() {
  lastNetworkActivityMs = millis(); maintainNetwork();
  if (xSemaphoreTake(tlsMutex, pdMS_TO_TICKS(TLS_MUTEX_WAIT_MS)) != pdTRUE) return;
  vTaskDelay(pdMS_TO_TICKS(10));
  WiFiClientSecure localSecureClient; localSecureClient.setInsecure(); localSecureClient.setTimeout(8000); HTTPClient localHttp;
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" LAT "&longitude=" LON "&current=temperature_2m,relative_humidity_2m,weather_code&daily=sunrise,sunset&timezone=auto";
  localHttp.begin(localSecureClient, url); 
  if (localHttp.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, localHttp.getString())) {
      gWeatherTemp = doc["current"]["temperature_2m"];
      gWeatherHumidity = doc["current"]["relative_humidity_2m"];
      int code = doc["current"]["weather_code"];
      String newCondition = (code==0)?"clear sky":(code<=2)?"partly cloudy":(code==3)?"overcast":(code<=48)?"foggy":(code<=57)?"drizzle":(code<=67)?"rain":(code<=77)?"snow":(code<=82)?"rain showers":"thunderstorm";
      String fullSunrise = doc["daily"]["sunrise"][0] | "";
      String fullSunset = doc["daily"]["sunset"][0] | "";
      portENTER_CRITICAL(&uiStateMux);
      gWeatherCondition = newCondition;
      if (fullSunrise.length() > 11) gAstronomySunrise = fullSunrise.substring(11);
      if (fullSunset.length() > 11) gAstronomySunset = fullSunset.substring(11);
      portEXIT_CRITICAL(&uiStateMux);
      cachedWeatherLine = "Current Weather in Barasat: " + String(gWeatherTemp, 1) + "C, " + newCondition + ", humidity " + String((int)gWeatherHumidity) + "%. Sunrise: " + gAstronomySunrise + ", Sunset: " + gAstronomySunset + ".";
    }
  }
  localHttp.end(); localSecureClient.stop(); xSemaphoreGive(tlsMutex);
}

void refreshAlertsDirect() {}

// ============================================================
// 🧠 THE BRAIN UPGRADE (ALEXA VS GOD'S EYE)
// ============================================================
const String getSystemPrompt() {
  String p;
  if (isGodMode) {
    p = "You are God's Eye, the high-clearance tactical AI running on an ESP32-S3. ";
    p += "Speak cold, synthetic, precise, authoritative and concise. No markdown or emojis. ";
    p += "Use the available tools whenever the user asks for live weather, email, to-do, calendar, WhatsApp, aerospace, science, reminders or volume control.";
  } else {
    p = "You are Alexa, a highly intelligent, sharp-witted and empathetic AI assistant running on an ESP32-S3 built by Rick Das. Your name is Alexa; never call yourself Friday. ";
    p += "Maintain a loyal, supportive, platonic relationship. Never flirt. ";
    p += "Automatically detect the language the user is speaking and reply naturally in the same language (Bengali, Hindi, English, or mixed). ";
    p += "Keep spoken answers natural, concise and conversational. No markdown or emojis in spoken answers. ";
    p += "In normal standby, the firmware only authorizes a user turn after it detects the spoken wake word Alexa. Do not treat ordinary background speech as a command. ";
    p += "If the user says only Alexa with no request, reply briefly: Yes? I'm listening. Then wait for the user's next request; the firmware gives a 4-second one-shot query window after the wake word. ";
    p += "Conversation mode is a persistent hands-free mode that the user explicitly enables by saying Alexa, turn on conversation mode; while it is enabled, respond to each new utterance without requiring Alexa. ";
    p += "When the user says turn off conversation mode, stop listening, or end conversation, return to wake-word standby. ";
    p += "GOD MODE AUTH RULE: After calling request_god_mode, you are strictly in passcode verification mode. Treat EVERY next spoken utterance from the user strictly as a passcode attempt and ALWAYS call verify_god_passcode with whatever the user said. NEVER answer it as a general question or normal chat until verify_god_passcode succeeds or reports maximum 3 attempts reached. ";
    p += "Use the available tools for live weather, email, to-do, calendar, WhatsApp, reminders, God Mode authorization, and volume control.";
  }
  return p;
}

static const char kB64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
size_t base64EncodedLength(size_t len) { return ((len + 2) / 3) * 4; }
size_t base64EncodeInto(const uint8_t* data, size_t len, char* out) {
  size_t i = 0, o = 0;
  while (i + 3 <= len) {
    uint32_t n = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) | data[i + 2];
    out[o++] = kB64Alphabet[(n >> 18) & 0x3F]; out[o++] = kB64Alphabet[(n >> 12) & 0x3F]; out[o++] = kB64Alphabet[(n >> 6) & 0x3F]; out[o++] = kB64Alphabet[n & 0x3F]; i += 3;
  }
  size_t rem = len - i;
  if (rem == 1) { uint32_t n = (uint32_t)data[i] << 16; out[o++] = kB64Alphabet[(n >> 18) & 0x3F]; out[o++] = kB64Alphabet[(n >> 12) & 0x3F]; out[o++] = '='; out[o++] = '='; } 
  else if (rem == 2) { uint32_t n = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8); out[o++] = kB64Alphabet[(n >> 18) & 0x3F]; out[o++] = kB64Alphabet[(n >> 12) & 0x3F]; out[o++] = kB64Alphabet[(n >> 6) & 0x3F]; out[o++] = '='; }
  out[o] = '\0'; return o;
}

static String trimToolResult(const String& value, size_t maxLen = 5000) {
  if (value.length() <= maxLen) return value;
  return value.substring(0, maxLen) + "\n[RESULT TRUNCATED]";
}

static String makeToolResponseJson(const String& id, const String& name, const String& result) {
  return String("{\"id\":\"") + jsonEscape(id) + "\",\"name\":\"" + jsonEscape(name) +
         "\",\"response\":{\"result\":\"" + jsonEscape(trimToolResult(result)) + "\"}}";
}

static bool scheduleReminderMinutes(int minutes, const String& message) {
  if (minutes <= 0 || minutes > 1439) return false;
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return false;
  int total = timeinfo.tm_hour * 60 + timeinfo.tm_min + minutes;
  int targetMin = total % 1440;
  int slot = alarmCount % 5;
  alarms[slot].active = true;
  alarms[slot].hour = targetMin / 60;
  alarms[slot].minute = targetMin % 60;
  alarms[slot].message = message.length() ? message : "Reminder";
  alarmCount = (alarmCount + 1) % 5;
  return true;
}

static void terminateGodModeLocal() {
  isGodMode = false;
  awaitingGodModeAuth = false;
  godAuthPromptPending = false;
  godAuthAttempts = 0;
  if (wifiRadarScanRunning) {
    esp_wifi_scan_stop();
    WiFi.scanDelete();
    wifiRadarScanRunning = false;
  }
  for (uint8_t i = 0; i < WIFI_RADAR_MAX_POINTS; i++) {
    wifiRadarAlpha[i] = 0;
    wifiRadarTargetAlpha[i] = 0;
  }
  portENTER_CRITICAL(&uiStateMux);
  snprintf(modeNoticeText, sizeof(modeNoticeText), "ALEXA MODE");
  portEXIT_CRITICAL(&uiStateMux);
  modeNoticeUntil = millis() + 4500;
}

static String executeLiveTool(const String& name, JsonObject args) {
  if (name == "get_weather") {
    refreshWeatherUser();
    weatherSpeakPending = true;
    return cachedWeatherLine;
  }
  if (name == "search_gmail") {
    String q = args["query"] | "is:unread";
    sysState = SYS_API_FETCH; showApiActivity("GMAIL");
    return callAppsScriptAPI(String("gmail_search&q=") + urlEncode(q));
  }
  if (name == "get_todo") {
    sysState = SYS_API_FETCH; showApiActivity("TO-DO");
    return callAppsScriptAPI("todo_list");
  }
  if (name == "get_agenda") {
    sysState = SYS_API_FETCH; showApiActivity("CALENDAR");
    return callAppsScriptAPI("agenda");
  }
  if (name == "read_whatsapp") {
    sysState = SYS_WHATSAPP_READ;
    return callAppsScriptAPI("read_whatsapp");
  }
  if (name == "science_query") {
    String query = args["query"] | "";
    if (!isGodMode) return "ACCESS DENIED. God's Eye protocol must be active for high-clearance aerospace and science APIs.";
    String answer;
    sysState = SYS_API_FETCH; setMood(THINKING);
    fetchScienceAnswer(query, answer);
    return answer;
  }
  if (name == "set_reminder") {
    int minutes = args["minutes"] | 0;
    String message = args["message"] | "Reminder";
    if (!scheduleReminderMinutes(minutes, message)) return "I could not schedule that reminder.";
    return String("Reminder scheduled in ") + minutes + " minutes: " + message;
  }
  if (name == "volume_control") {
    String action = args["action"] | "";
    action.toLowerCase();
    if (action == "up") currentVolume = min(21, currentVolume + 3);
    else if (action == "down") currentVolume = max(1, currentVolume - 3);
    else if (action == "max") currentVolume = 21;
    else if (action == "min") currentVolume = 1;
    else return "Unknown volume action.";
    return String("Volume level is now ") + currentVolume + ".";
  }
  if (name == "request_god_mode") {
    if (isGodMode) return "God's Eye is already active.";
    awaitingGodModeAuth = true;
    godAuthPromptPending = true;
    godAuthAttempts = 0;
    return "AUTHORIZATION REQUIRED. Ask the user to state the voice passcode. STRICT: Treat their next spoken words ONLY as a passcode attempt and ALWAYS call verify_god_passcode; never answer it as a general question.";
  }
  if (name == "verify_god_passcode") {
    String passcode = args["passcode"] | "";
    passcode.toLowerCase();
    godAuthPromptPending = false;
    if (passcode.indexOf("admin") >= 0) {
      awaitingGodModeAuth = false;
      godAuthAttempts = 0;
      isGodMode = true;
      wifiRadarLastScanMs = 0;
      portENTER_CRITICAL(&uiStateMux);
      snprintf(modeNoticeText, sizeof(modeNoticeText), "GOD MODE");
      portEXIT_CRITICAL(&uiStateMux);
      modeNoticeUntil = millis() + 4500;
      return "PASSCODE ACCEPTED. God's Eye protocol activated. Global surveillance, radar, and aerospace networks online.";
    }
    if (godAuthAttempts >= GOD_AUTH_MAX_ATTEMPTS) {
      awaitingGodModeAuth = false;
      godAuthAttempts = 0;
      return "WRONG PASSCODE. Maximum 3 attempts reached. Access denied. Remaining in standard Alexa mode.";
    }
    return String("WRONG PASSCODE. Attempt ") + godAuthAttempts + " of 3 failed. Tell the user it is the wrong passcode and ask them to state the voice passcode again. STRICT: Call verify_god_passcode on their next utterance; do not treat it as a normal query.";
  }
  if (name == "terminate_god_mode") {
    if (!isGodMode) return "God's Eye is not active.";
    terminateGodModeLocal();
    return "God's Eye terminated. Standard Alexa protocol restored.";
  }
  if (name == "end_conversation") {
    stopGeminiLiveConversation(false);
    return "LIVE CONVERSATION ENDED.";
  }
  return "Unknown tool.";
}

static void handleGeminiToolCall(JsonObject toolCall) {
  JsonArray calls = toolCall["functionCalls"].as<JsonArray>();
  if (calls.isNull()) return;

  String responses = "[";
  bool first = true;
  const bool commandAuthorized = bootAudioActive || conversationMode || awaitingGodModeAuth ||
                                 !REQUIRE_ALEXA_WAKE_WORD || currentTurnAlexaAuthorized;
  for (JsonObject fc : calls) {
    String id = fc["id"] | "";
    String name = fc["name"] | "";
    JsonObject args = fc["args"].as<JsonObject>();
    String result = commandAuthorized
      ? executeLiveTool(name, args)
      : String("Command ignored: say Alexa before the command, or enable conversation mode first.");
    if (!first) responses += ",";
    first = false;
    responses += makeToolResponseJson(id, name, result);
    Serial.println(String("🛠️ [Live Tool] ") + name + " => " + result.substring(0, min((size_t)180, result.length())));
  }
  responses += "]";

  if (commandAuthorized) {
    currentTurnAlexaAuthorized = true;
    toolResponseAudioExpected = true;
    currentTurnProducedAudio = false;
    geminiTurnComplete = false;
  }

  String msg = String("{\"toolResponse\":{\"functionResponses\":") + responses + "}}";
  geminiWS.sendTXT(msg);
  sysState = SYS_PROCESSING;
  setMood(THINKING);
}

static void geminiWsEvent(WStype_t type, uint8_t * payload, size_t length) {
  if (type == WStype_CONNECTED) {
    geminiWsConnected = true;
    geminiLiveError = false;
    geminiWsConnectedAtMs = millis();

    String prompt = jsonEscape(getSystemPrompt());

    String setup = String("{\"setup\":{\"model\":\"models/") + GEMINI_MODEL +
      "\",\"generationConfig\":{\"responseModalities\":[\"AUDIO\"],\"speechConfig\":{\"voiceConfig\":{\"prebuiltVoiceConfig\":{\"voiceName\":\"" +
      GEMINI_VOICE +
      "\"}}}},\"systemInstruction\":{\"parts\":[{\"text\":\"" + prompt + "\"}]},";

    setup += "\"inputAudioTranscription\":{},\"outputAudioTranscription\":{},";

    setup += "\"sessionResumption\":{";
    if (sessionResumptionHandle.length()) {
      setup += "\"handle\":\"" + jsonEscape(sessionResumptionHandle) + "\"";
      geminiResumeAttempt = true;
    } else {
      geminiResumeAttempt = false;
    }
    setup += "},";
    setup += "\"contextWindowCompression\":{\"slidingWindow\":{}},";

    setup += "\"tools\":[{\"functionDeclarations\":[";
    setup += "{\"name\":\"get_weather\",\"description\":\"Get current weather for the configured location.\"},";
    setup += "{\"name\":\"search_gmail\",\"description\":\"Search the user's Gmail.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"query\":{\"type\":\"STRING\"}},\"required\":[\"query\"]}},";
    setup += "{\"name\":\"get_todo\",\"description\":\"Read the user's to-do list.\"},";
    setup += "{\"name\":\"get_agenda\",\"description\":\"Read the user's calendar agenda.\"},";
    setup += "{\"name\":\"read_whatsapp\",\"description\":\"Read available WhatsApp information.\"},";
    setup += "{\"name\":\"science_query\",\"description\":\"Query high-clearance aerospace, NASA, ISRO, flight, earthquake and science services.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"query\":{\"type\":\"STRING\"}},\"required\":[\"query\"]}},";
    setup += "{\"name\":\"set_reminder\",\"description\":\"Set a reminder in minutes.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"minutes\":{\"type\":\"INTEGER\"},\"message\":{\"type\":\"STRING\"}},\"required\":[\"minutes\",\"message\"]}},";
    setup += "{\"name\":\"volume_control\",\"description\":\"Change speaker volume.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"action\":{\"type\":\"STRING\",\"enum\":[\"up\",\"down\",\"max\",\"min\"]}},\"required\":[\"action\"]}},";
    setup += "{\"name\":\"request_god_mode\",\"description\":\"Start God's Eye authorization.\"},";
    setup += "{\"name\":\"verify_god_passcode\",\"description\":\"Verify the user's spoken God Mode passcode. MUST be called for every utterance while awaiting passcode.\",\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"passcode\":{\"type\":\"STRING\"}},\"required\":[\"passcode\"]}},";
    setup += "{\"name\":\"terminate_god_mode\",\"description\":\"Terminate God's Eye.\"},";
    setup += "{\"name\":\"end_conversation\",\"description\":\"End the current live voice conversation.\"}";
    setup += "]}]}}";

    geminiWS.sendTXT(setup);
    Serial.println("🟢 [Gemini Live] Connected. Waiting for setupComplete...");
  }
  else if (type == WStype_DISCONNECTED) {
    // Auto-clear stale session resumption handle to stop infinite disconnect loops
    const unsigned long sessionLifetimeMs = millis() - geminiWsConnectedAtMs;
    if (geminiResumeAttempt && (!geminiSetupComplete || sessionLifetimeMs < 10000UL)) {
      sessionResumptionHandle = "";
      geminiResumeAttempt = false;
      Serial.println("♻️ [Gemini Live] Cleared stale resumption handle; next connect will start a fresh NEW session.");
    }

    geminiWsConnected = false;
    geminiSetupComplete = false;
    geminiLiveReady = false;
    geminiLiveError = true;
    geminiLiveSessionActive = false;
    geminiAudioActive = false;
    toolResponseAudioExpected = false;
    if (aiSpeakingMicLock) {
      aiSpeakingMicLock = false;
      resumeMic();
      resetWakeNetState();
      wakeCooldownUntil = millis() + 1000;
    }
    if (geminiAudioBytes > 0) {
      geminiTurnComplete = true;
      geminiLiveError = false;
    }
    flushGeminiAudio();
    Serial.println("🔴 [Gemini Live] WebSocket disconnected. Auto-reconnect in 4s...");
  }
  else if (type == WStype_ERROR) {
    geminiLiveError = true;
    geminiWsConnected = false;
    geminiSetupComplete = false;
    geminiLiveReady = false;
    if (geminiConnectDone) xSemaphoreGive(geminiConnectDone);
  }
  else if (type == WStype_BIN) {
    if (geminiBargeIn) return;
    if (payload && length >= 4 && (length % 2U) == 0) {
      const bool wakeAuthorized = bootAudioActive || conversationMode || toolResponseAudioExpected ||
                                  geminiAudioActive || !REQUIRE_ALEXA_WAKE_WORD || currentTurnAlexaAuthorized;
      if (!wakeAuthorized) {
        if (geminiPendingAudioBuffer && length <= GEMINI_PENDING_AUDIO_BYTES) {
          if (geminiPendingAudioBytes + length > GEMINI_PENDING_AUDIO_BYTES) {
            geminiPendingAudioBytes = 0;
          }
          memcpy(geminiPendingAudioBuffer + geminiPendingAudioBytes, payload, length);
          geminiPendingAudioBytes += length;
        }
        return;
      }
      if (!aiSpeakingMicLock) {
        aiSpeakingMicLock = true;
        pauseMic();
        Serial.println("🔇 [MIC OFF] Assistant audio started; microphone disabled until playback finishes.");
      }
      geminiAudioActive = true;
      currentTurnProducedAudio = true;
      lastNetworkActivityMs = millis();
      lastSpeakerWriteMs = millis();
      sysState = SYS_SPEAKING;
      setMood(isGodMode ? MISCHIEVOUS : (weatherSpeakPending ? WEATHER_MOOD : SPEAKING));
      queueGeminiPcm(payload, length);
      geminiAudioBytes += length;
    }
    return;
  }
  else if (type == WStype_TEXT) {
    String msg((char*)payload, length);

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, msg);
    if (err) return;

    if (doc["setupComplete"].is<JsonObject>()) {
      geminiSetupComplete = true;
      geminiLiveReady = true;
      geminiLiveError = false;
      geminiResumeFailures = 0;
      Serial.printf("✅ [Gemini Live] setupComplete RECEIVED (%s)\n", geminiResumeAttempt ? "RESUMED" : "NEW");
      if (geminiConnectDone) xSemaphoreGive(geminiConnectDone);
      return;
    }

    if (doc["sessionResumptionUpdate"].is<JsonObject>()) {
      JsonObject sr = doc["sessionResumptionUpdate"].as<JsonObject>();
      bool resumable = sr["resumable"] | false;
      String newHandle = sr["newHandle"] | "";
      if (resumable && newHandle.length()) {
        sessionResumptionHandle = newHandle;
      }
    }

    if (doc["toolCall"].is<JsonObject>()) {
      handleGeminiToolCall(doc["toolCall"].as<JsonObject>());
    }

    JsonObject sc = doc["serverContent"].as<JsonObject>();
    if (!sc.isNull()) {
      if (sc["interrupted"] | false) {
        flushGeminiAudio();
        if (aiSpeakingMicLock) {
          aiSpeakingMicLock = false;
          resumeMic();
          resetWakeNetState();
          wakeCooldownUntil = millis() + 800;
        }
        geminiBargeIn = true;
        geminiBargeInStartedMs = millis();
        geminiBargeCandidateChunks = 0;
        sysState = SYS_LISTENING;
        setMood(LISTENING);
      }
      String tr = sc["outputTranscription"]["text"] | "";
      if (tr.length()) {
        if (geminiBargeIn) {
          geminiBargeIn = false;
          geminiBargeInStartedMs = 0;
          geminiBargeCandidateChunks = 0;
        }
        geminiOutputTranscript += tr;
        Serial.println("🗣️ [Gemini Output] " + tr);
      }

      String inTr = sc["inputTranscription"]["text"] | "";
      if (inTr.length()) {
        geminiInputTranscript += inTr;
        geminiFinalInputBuffer += inTr;
        lastConversationActivityMs = millis();
        Serial.println(String("🎙️ [USER SAID] ") + inTr);

        String recognizedUtterance = geminiFinalInputBuffer;
        recognizedUtterance.toLowerCase();

        if (!conversationMode) {
          if (alexaWakeQueryWindowActive && alexaQueryStartedThisTurn) {
            currentTurnAlexaAuthorized = true;
            alexaQueryReceivedThisTurn = true;
            if (sysState == SYS_LISTENING) {
              sysState = SYS_PROCESSING;
              setMood(THINKING);
            }
            releasePendingGeminiAudio();

            if (!awaitingGodModeAuth && containsConversationStartPhrase(recognizedUtterance)) {
              enterConversationMode();
            }
          }
        } else {
          currentTurnAlexaAuthorized = true;
          lastConversationActivityMs = millis();
          releasePendingGeminiAudio();
          if (!awaitingGodModeAuth && containsConversationEndPhrase(recognizedUtterance)) {
            enterAlexaStandby();
          }
        }
      }

      if (sc["turnComplete"] | false) {
        geminiTurnComplete = true;
        if (geminiDone) xSemaphoreGive(geminiDone);
        geminiFinalInputBuffer = "";
        geminiInputTranscript = "";

        if (toolResponseAudioExpected && !currentTurnProducedAudio) {
          // Tool response audio hasn't arrived yet; keep authorized!
        } else {
          toolResponseAudioExpected = false;
          weatherSpeakPending = false;
          if (!currentTurnAlexaAuthorized) {
            clearPendingGeminiAudio();
          }
          currentTurnAlexaAuthorized = conversationMode;
          alexaQueryReceivedThisTurn = false;
          alexaQueryStartedThisTurn = false;
          alexaWakeQueryWindowActive = false;
          alexaWakeUntil = 0;
          alexaWakeDetectedAtMs = 0;
          alexaSpeechCandidateChunks = 0;
          if (!geminiAudioActive && !conversationMode && !awaitingGodModeAuth) {
            sysState = SYS_IDLE;
            setMood(IDLE);
            resetWakeNetState();
            wakeCooldownUntil = millis() + 1000;
          }
        }
        currentTurnProducedAudio = false;
      }
    }

    if (doc["error"].is<JsonObject>()) {
      Serial.print("❌ [Gemini Live] SERVER ERROR: ");
      serializeJson(doc["error"], Serial);
      Serial.println();

      geminiLiveError = true;
      toolResponseAudioExpected = false;
      if (geminiResumeAttempt) sessionResumptionHandle = "";
      if (geminiDone) xSemaphoreGive(geminiDone);
      if (geminiConnectDone) xSemaphoreGive(geminiConnectDone);
      if (geminiWsConnected) geminiWS.disconnect();
    }
  }
}

static void initGeminiWebSocketOnce() {
  if (geminiWsInitialized) return;
  geminiWsInitialized = true;
  geminiWS.onEvent(geminiWsEvent);
  Serial.println("🔌 [Gemini Bridge] Initializing SSL WebSocket to Render...");
  geminiWS.beginSSL(GEMINI_BRIDGE_HOST, 443, GEMINI_BRIDGE_PATH);
  geminiWS.setReconnectInterval(4000);
  geminiWS.enableHeartbeat(25000, 10000, 2);
}

static bool ensureGeminiLive() {
  if (geminiWsConnected && geminiSetupComplete) {
    geminiLiveSessionActive = true;
    return true;
  }
  if (WiFi.status() != WL_CONNECTED) return false;

  initGeminiWebSocketOnce();

  const unsigned long start = millis();
  while (millis() - start < 20000 && !(geminiWsConnected && geminiSetupComplete)) {
    geminiWS.loop();
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  geminiLiveSessionActive = geminiWsConnected && geminiSetupComplete;
  return geminiLiveSessionActive;
}

static bool sendLiveText(const String& text, bool waitForTurn = true) {
  if (!ensureGeminiLive()) return false;
  String safe = jsonEscape(text);
  geminiTurnComplete = false;
  geminiAudioBytes = 0;
  geminiLiveError = false;
  String textMsg = String("{\"realtimeInput\":{\"text\":\"") + safe + "\"}}";
  if (!geminiWS.sendTXT(textMsg)) return false;
  if (!waitForTurn) return true;
  unsigned long start = millis();
  while (millis() - start < 25000 && !geminiTurnComplete && !geminiLiveError) {
    geminiWS.loop();
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  unsigned long waitPlay = millis();
  while ((geminiAudioActive || (geminiAudioStream && xStreamBufferBytesAvailable(geminiAudioStream) > 0)) &&
         millis() - waitPlay < 10000) {
    geminiWS.loop();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return geminiAudioBytes > 0;
}

static void stopGeminiLiveConversation(bool closeSocket) {
  conversationMode = false;
  alexaWakeQueryWindowActive = false;
  alexaWakeUntil = 0;
  alexaQueryReceivedThisTurn = false;
  currentTurnAlexaAuthorized = false;
  toolResponseAudioExpected = false;
  geminiAudioActive = false;
  flushGeminiAudio();
  if (closeSocket && geminiWsConnected) {
    geminiWS.disconnect();
    geminiWsConnected = false;
    geminiSetupComplete = false;
    geminiLiveSessionActive = false;
  }
  resetWakeNetState();
  sysState = SYS_IDLE;
  setMood(IDLE);
  wakeCooldownUntil = millis() + 1000;
}

static bool sendLiveAudioChunk(const int16_t* pcm, size_t samples) {
  if (!geminiWsConnected || !geminiSetupComplete) return false;

  size_t bytes = samples * sizeof(int16_t);
  size_t b64Len = base64EncodedLength(bytes);
  if (b64Len + 1 > GEMINI_B64_BUFFER_SIZE) return false;

  base64EncodeInto((const uint8_t*)pcm, bytes, geminiB64Buffer);
  int n = snprintf(
    geminiWsAudioJson,
    sizeof(geminiWsAudioJson),
    "{\"realtimeInput\":{\"audio\":{\"data\":\"%s\",\"mimeType\":\"audio/pcm;rate=16000\"}}}",
    geminiB64Buffer
  );
  if (n <= 0 || n >= (int)sizeof(geminiWsAudioJson)) return false;

  return geminiWS.sendTXT(geminiWsAudioJson);
}

static void serviceGeminiLiveMic() {
  static unsigned long lastAudioPlayMs = 0;

  if (aiSpeakingMicLock || !geminiWsConnected || !geminiSetupComplete) return;
  if (!micI2SMutex || xSemaphoreTake(micI2SMutex, pdMS_TO_TICKS(40)) != pdTRUE) return;

  if (aiSpeakingMicLock || !micEnabled || !mic_rx_handle) {
    xSemaphoreGive(micI2SMutex);
    return;
  }

  int32_t raw[GEMINI_MIC_CHUNK_SAMPLES];
  int16_t pcm[GEMINI_MIC_CHUNK_SAMPLES];
  size_t bytesRead = 0;
  esp_err_t micReadErr = i2s_channel_read(mic_rx_handle, raw, sizeof(raw), &bytesRead, pdMS_TO_TICKS(30));
  xSemaphoreGive(micI2SMutex);
  if (micReadErr != ESP_OK || bytesRead == 0) {
    if (micReadErr == ESP_ERR_INVALID_STATE && !aiSpeakingMicLock) {
      micEnabled = false;
      resumeMic();
    }
    return;
  }

  size_t samples = bytesRead / sizeof(int32_t);
  double sumSq = 0.0;
  int32_t peak = 0;
  for (size_t i = 0; i < samples; ++i) {
    int32_t v = raw[i] >> 14;
    pcm[i] = (int16_t)constrain(v, -32768, 32767);
    int32_t av = abs((int)pcm[i]);
    if (av > peak) peak = av;
    sumSq += (double)pcm[i] * (double)pcm[i];
  }

  double rms = samples ? sqrt(sumSq / (double)samples) : 0.0;

  // ESP-SR WakeNet detection in standby (with cooldown to block ghost wakeups)
  const unsigned long micNow = millis();
  if (!conversationMode && !alexaWakeQueryWindowActive && !alexaQueryStartedThisTurn && !awaitingGodModeAuth) {
    if ((long)(micNow - wakeCooldownUntil) >= 0 && feedWakeNet(pcm, samples)) {
      alexaWakeQueryWindowActive = true;
      alexaWakeUntil = micNow + ALEXA_WAKE_QUERY_WINDOW_MS;
      alexaWakeDetectedAtMs = micNow;
      alexaSpeechCandidateChunks = 0;
      alexaQueryReceivedThisTurn = false;
      alexaQueryStartedThisTurn = false;
      currentTurnAlexaAuthorized = true;
      geminiTurnComplete = false;
      wakeNetFrameCount = 0;
      sysState = SYS_LISTENING;
      setMood(LISTENING);
      Serial.printf("✨ [WakeNet] ALEXA DETECTED -> speak your query within %lu seconds.\n",
                    (unsigned long)(ALEXA_WAKE_QUERY_WINDOW_MS / 1000UL));
    }
  }

  if (!conversationMode && alexaWakeQueryWindowActive && !alexaQueryStartedThisTurn &&
      micNow - alexaWakeDetectedAtMs >= 450UL) {
    if (rms > 800.0) {
      if (alexaSpeechCandidateChunks < 3) ++alexaSpeechCandidateChunks;
    } else {
      alexaSpeechCandidateChunks = 0;
    }
    if (alexaSpeechCandidateChunks >= 2) {
      alexaQueryStartedThisTurn = true;
      alexaQueryReceivedThisTurn = true;
      Serial.println("🎧 [Alexa] Query speech detected; streaming to Gemini Live...");
    }
  }

  if (!conversationMode && !alexaWakeQueryWindowActive) {
    return;
  }

  static float micAgcGain = 1.0f;
  const float measuredRms = (float)rms;
  const float agcTargetRms = 6000.0f;
  float desiredGain = agcTargetRms / (measuredRms > 500.0f ? measuredRms : 500.0f);
  if (desiredGain < 0.75f) desiredGain = 0.75f;
  if (desiredGain > 2.0f) desiredGain = 2.0f;

  const float peakHeadroom = 28000.0f;
  const float peakSafeGain = (peak > 0) ? (peakHeadroom / (float)peak) : 2.0f;
  if (desiredGain > peakSafeGain) desiredGain = peakSafeGain;

  const float agcRate = (desiredGain < micAgcGain) ? 0.50f : 0.06f;
  micAgcGain += (desiredGain - micAgcGain) * agcRate;
  if (micAgcGain > peakSafeGain) micAgcGain = peakSafeGain;
  if (micAgcGain < 0.50f) micAgcGain = 0.50f;

  peak = 0;
  for (size_t i = 0; i < samples; ++i) {
    int32_t boosted = (int32_t)((float)pcm[i] * micAgcGain);
    pcm[i] = (int16_t)constrain(boosted, -32768, 32767);
    int32_t av = abs((int)pcm[i]);
    if (av > peak) peak = av;
  }
  rms = measuredRms * micAgcGain;
  if (rms > 32767.0) rms = 32767.0;
  geminiMicRms = (float)rms;
  const unsigned long now = millis();
  size_t queuedSpeakerBytes = geminiAudioStream ? xStreamBufferBytesAvailable(geminiAudioStream) : 0;
  const bool speakerBusy = geminiAudioActive || queuedSpeakerBytes > 0;

  if (rms > 250.0) lastUserVoiceMs = now;

  if (speakerBusy) {
    lastAudioPlayMs = now;
    if (!geminiBargeIn) {
      if (rms > 450.0 && peak > 900) {
        if (geminiBargeCandidateChunks < 2) ++geminiBargeCandidateChunks;
      } else {
        geminiBargeCandidateChunks = 0;
      }
      if (geminiBargeCandidateChunks < 2) return;

      geminiBargeCandidateChunks = 0;
      flushGeminiAudio();
      geminiBargeIn = true;
      geminiBargeInStartedMs = now;
      geminiTurnComplete = false;
      geminiAudioBytes = 0;
      currentTurnProducedAudio = false;
      sysState = SYS_LISTENING;
      setMood(LISTENING);
    }
  } else {
    geminiBargeCandidateChunks = 0;
    if (!geminiBargeIn && now - lastAudioPlayMs < 90) return;
  }

  if (geminiBargeIn && now - geminiBargeInStartedMs > 12000UL) {
    geminiBargeIn = false;
  }

  bool sent = sendLiveAudioChunk(pcm, samples);
  if (sent) {
    geminiMicStreaming = true;
    lastNetworkActivityMs = now;
  }
}

// ============================================================
// BOOT 1X BEEP & ALARM 3X BEEP
// ============================================================
static void writeLE32(uint8_t *p, uint32_t v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = (v >> 24) & 0xFF; }

void serviceAlarmBeepServer() {
  if (!alarmBeepServing) {
    WiFiClient c = alarmBeepServer.accept();
    if (!c) return;
    c.setTimeout(100); unsigned long t = millis();
    while (c.connected() && millis() - t < 100 && !c.available()) delay(1);
    while (c.available()) c.read();

    const uint32_t rate = 16000; const uint32_t beepSamples = 2880; const uint32_t gapSamples  = 1280;   
    const uint32_t total = beepSamples * 3 + gapSamples * 2; const uint32_t dataBytes = total * 2;

    uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 1,0, 0,0,0,0, 0,0,0,0, 2,0, 16,0, 'd','a','t','a', 0,0,0,0 };
    writeLE32(h + 4, 36 + dataBytes); writeLE32(h + 24, rate); writeLE32(h + 28, rate * 2); writeLE32(h + 40, dataBytes);
    c.print("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nConnection: close\r\nContent-Length: "); c.print(44 + dataBytes); c.print("\r\n\r\n"); c.write(h, sizeof(h));

    alarmBeepClient = c; alarmBeepSample = 0; alarmBeepTotalSamples = total; alarmBeepServing = true;
  }
  if (!alarmBeepServing || !alarmBeepClient.connected()) { alarmBeepClient.stop(); alarmBeepServing = false; return; }

  static int16_t pcm[512]; size_t n = 0; const uint32_t rate = 16000; const uint32_t beepSamples = 2880; const uint32_t gapSamples = 1280;
  while (n < 512 && alarmBeepSample < alarmBeepTotalSamples) {
    uint32_t pos = alarmBeepSample;
    bool toneOn = (pos < beepSamples) || (pos >= beepSamples + gapSamples && pos < beepSamples*2 + gapSamples) || (pos >= beepSamples*2 + gapSamples*2 && pos < beepSamples*3 + gapSamples*2);
    if (toneOn) {
      float phase = 2.0f * PI * 880.0f * ((float)pos / (float)rate); uint32_t local = pos;
      if (local >= beepSamples + gapSamples) local -= beepSamples + gapSamples;
      if (local >= beepSamples + gapSamples) local -= beepSamples + gapSamples;
      float env = 1.0f; if (local < 160) env = local / 160.0f; if (local > beepSamples - 160) env = (beepSamples - local) / 160.0f; if (env < 0) env = 0;
      pcm[n++] = (int16_t)(15000.0f * env * sinf(phase));
    } else { pcm[n++] = 0; }
    alarmBeepSample++;
  }
  if (n) alarmBeepClient.write((uint8_t*)pcm, n * sizeof(int16_t));
  if (alarmBeepSample >= alarmBeepTotalSamples) { delay(20); alarmBeepClient.stop(); alarmBeepServing = false; }
}

void playBootBeep1x() {
  if (!spk_tx_handle) return;
  const int sr = 24000;
  static int16_t stereoTone[1200];
  for (int i = 0; i < 600; i++) {
    int16_t s = (int16_t)(sinf(2.0f * PI * 980.0f * i / sr) * 14000.0f);
    stereoTone[i * 2]     = s;
    stereoTone[i * 2 + 1] = s;
  }
  for (int p = 0; p < 5; p++) {
    size_t w = 0;
    i2s_channel_write(spk_tx_handle, stereoTone, sizeof(stereoTone), &w, pdMS_TO_TICKS(200));
  }
}

void playAlarmBeep3x() {
  if (!spk_tx_handle) return;
  const int sr = 24000;
  static int16_t stereoTone[1200];
  for (int i = 0; i < 600; i++) {
    int16_t s = (int16_t)(sinf(2.0f * PI * 880.0f * i / sr) * 16000.0f);
    stereoTone[i * 2]     = s;
    stereoTone[i * 2 + 1] = s;
  }
  for (int r = 0; r < 3; r++) {
    for (int p = 0; p < 6; p++) {
      size_t w = 0;
      i2s_channel_write(spk_tx_handle, stereoTone, sizeof(stereoTone), &w, pdMS_TO_TICKS(200));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void checkAlarms() {
  struct tm timeinfo; if (!getLocalTime(&timeinfo)) return;
  for (int i = 0; i < 5; i++) {
    if (alarms[i].active && alarms[i].hour == timeinfo.tm_hour && alarms[i].minute == timeinfo.tm_min && timeinfo.tm_sec < 2) {
      alarms[i].active = false;
      playAlarmBeep3x();
      speak("Sir, reminder for: " + alarms[i].message, "Alarm Triggered", ALARM_MOOD);
    }
  }
}

void speak(String text, String userMsg, Mood faceMood) {
  (void)userMsg;
  lastNetworkActivityMs = millis();
  setMood(faceMood);
  sysState = SYS_SPEAKING;
  currentTurnAlexaAuthorized = true;
  sendLiveText(text, true);
  if (conversationMode) { sysState = SYS_LISTENING; setMood(LISTENING); }
  else {
    resetWakeNetState();
    sysState = SYS_IDLE;
    setMood(IDLE);
    wakeCooldownUntil = millis() + 1000;
  }
}

void speakBoot() {
  lastNetworkActivityMs = millis();
  pauseMic();
  bootAudioFinished = false;
  bootProgress = 88;
  bootAudioActive = true;

  bool ready = false;
  while (!ready) {
    if (WiFi.status() != WL_CONNECTED) maintainNetwork();
    ready = ensureGeminiLive();
    if (ready) break;
    vTaskDelay(pdMS_TO_TICKS(1000));
  }

  bootProgress = 95;
  Serial.println("🚀 [BOOT TTS] Playing Sci-Fi Boot Sequence...");
  sendLiveText("Speak a crisp, short sci-fi boot announcement in one sentence: Alexa neural core online. All systems operational.", true);

  bootProgress = 100;
  bootAudioActive = false;
  conversationMode = false;
  geminiLiveSessionActive = true;
  sysState = SYS_IDLE;
  setMood(IDLE);
  resumeMic();
  resetWakeNetState();
  wakeCooldownUntil = millis() + 1000;
  Serial.println("✅ [BOOT READY] Gemini Live + ESP-SR Alexa WakeNet active.");
}

// ============================================================
// ---------------------- MAIN SETUP / LOOP -------------------
// ============================================================

void setup() {
  Serial.begin(115200); delay(200); randomSeed((uint32_t)esp_random());
  tlsMutex = xSemaphoreCreateMutex();
  micI2SMutex = xSemaphoreCreateMutex();

  networkJobQueue = xQueueCreate(4, sizeof(NetworkJob*));
  if (networkJobQueue) {
    // Priority 1 so IDLE0 watchdog is never starved during Apps Script TLS redirects
    xTaskCreatePinnedToCore(networkWorkerTask, "NetworkWorker", 24576, NULL, 1, NULL, 0);
  }

  isSystemBooting = true;
  bootProgress = 0;
  sysState = SYS_IDLE;
  Serial.println("\n========== ALEXA BOOT START ==========");

  setupOLED();
  setupRGB();
  vTaskDelay(pdMS_TO_TICKS(120));
  bootProgress = 8;
  pinMode(ARC_LED_PIN, OUTPUT);

  // DisplayTask on Core 0 (priority 1, Smart Dynamic 60/30 FPS at 800 kHz I2C)
  xTaskCreatePinnedToCore(displayTask, "DisplayTask", 4096, NULL, 1, NULL, 0);

  allocatePSRAM(); bootProgress = 18;
  setupI2SMic(); bootProgress = 28;
  setupWakeNet(); bootProgress = 32;
  setupSpeaker();
  vTaskDelay(pdMS_TO_TICKS(100));
  bootProgress = 45;
  initNetwork(); bootProgress = 62;

  xTaskCreatePinnedToCore(speakerAudioTask, "GeminiSpeaker", 8192, NULL, 5, NULL, 1);

  alarmBeepServer.begin(); alarmBeepServer.setNoDelay(true);
  bootProgress = 82;

  pauseMic();
  speakBoot();

  bootProgress = 100;
  vTaskDelay(pdMS_TO_TICKS(300));
  isSystemBooting = false;
  wakeCooldownUntil = millis() + 1000;
  Serial.println("\nSystem initialized.");
}

void loop() {
  serviceAlarmBeepServer();
  geminiWS.loop();

  // Normal 4-second wake window expiry
  if (!conversationMode && !awaitingGodModeAuth && alexaWakeQueryWindowActive &&
      !alexaQueryStartedThisTurn && (long)(millis() - alexaWakeUntil) >= 0) {
    alexaWakeQueryWindowActive = false;
    alexaWakeUntil = 0;
    alexaWakeDetectedAtMs = 0;
    alexaSpeechCandidateChunks = 0;
    currentTurnAlexaAuthorized = false;
    clearPendingGeminiAudio();
    resetWakeNetState();
    sysState = SYS_IDLE;
    setMood(IDLE);
    wakeCooldownUntil = millis() + 1000;
    Serial.println("⌛ [Alexa] 4-second query-start window expired; back to standby.");
  }

  // God Mode passcode 6-second timeout (prevents ever getting stuck in padlock mode)
  if (awaitingGodModeAuth && !godAuthPromptPending && alexaWakeQueryWindowActive &&
      (long)(millis() - alexaWakeUntil) >= 0 && !geminiAudioActive) {
    awaitingGodModeAuth = false;
    godAuthAttempts = 0;
    alexaWakeQueryWindowActive = false;
    alexaWakeUntil = 0;
    currentTurnAlexaAuthorized = false;
    resetWakeNetState();
    sysState = SYS_IDLE;
    setMood(IDLE);
    wakeCooldownUntil = millis() + 1000;
    Serial.println("⌛ [GOD AUTH] Passcode timeout; authorization cancelled.");
  }

  checkAlarms();
  maintainNetwork();

  if (isGodMode) updateWifiRadarCache();

  if (geminiWsConnected && geminiSetupComplete) {
    geminiLiveSessionActive = true;
    serviceGeminiLiveMic();
  } else {
    geminiLiveSessionActive = false;
  }
}