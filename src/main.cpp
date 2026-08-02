// ===== Regenwasser ESP8266 =====
// PlatformIO-Migration: #include <Arduino.h> ist hier Pflicht (Arduino IDE macht das automatisch)
// Änderungen v94:
// 1) diag/boot: RTC-Trace-Codes zeigen jetzt where:+deltaMs statt nur where
//    (Soft-Reset-Diagnose: zeitliche Auflösung der letzten Marken vor dem Reset,
//    z.B. um Prellen am Magnetschalter von normalen Vorgängen zu unterscheiden)
// Änderungen v93:
// 1) US_QUIET_AFTER_PUMP_MS: Ultraschall-Sperre 3s nach Pumpen-Stopp (WDT-Reset-Prävention)
// Änderungen v92:
// 1) diag/boot: Reset-Grund + kompakter RTC-Trace als retained MQTT-Topic
// 2) diag/exception: vollständiger ESP.getResetInfo() bei Exception-Reset (retained)
// 3) diag/us_err: Ultraschall-Timeout-Zähler per MQTT
// Änderungen v88:
// 1) LWIP LOW_MEMORY → HIGHER_BANDWIDTH (stabilere TCP-Puffer)
// 2) Toter Code entfernt: Ticker, lastSendTime, wifiDownSince
// 3) Nachlauf-Timing fix: Ticks à 2s → Nachlauf_kurz=300=10min, Nachlauf_lang=1800=60min
// 4) millis()-Overflow-Fix in Pumpenlogik (Zeile startTime_Pumpe)
// 5) MQTT Keepalive 45s → 15s (schnellere Erkennung toter Verbindungen)
// 6) Heap-Monitoring via MQTT diag/heap
// Änderungen v87:
// 1) OTA-Test (keine funktionalen Änderungen)
// Änderungen v86:
// 1) OTA-Fix: RTC-Trace von Offset 0 auf Offset 32 verschoben (eboot_command bei 0..31)
// 2) rtcTraceAdd() aus onEnd entfernt (nach Update.end() darf Offset 0 nicht überschrieben werden)
// 3) Slot-Anzeige-Bug in onMqttConnect korrigiert (0x1000 = Slot 0, nicht 0x0)
// Änderungen v80:
// 1) MQTT-Step-Bug gefixt (contiguous steps auch bei ULTRASCHALL=0 / MAX_DATA=1)
// 2) Credentials auf Platzhalter umgestellt (bitte echte Credentials neu setzen/rotieren)
// 3) RTC-Trace-Auslese korrigiert
// 4) DEBUG-Compile-Fallen beseitigt
// 5) WLAN-Reconnect auf Variante A: kein ESP.restart() bei WLAN-Verlust,
//    stattdessen reconnect mit Backoff, niemals während Pumpenlauf

const char* SwVersion = "v95-" __DATE__ " " __TIME__;

#define OTA 1
#define MQTT 1
#define MAX_DATA 1
#define ULTRASCHALL 1
#define SERIAL_DATA 0
#define DEBUG 0
#define DEBUG_MQTT 0
#define DIAG_MQTT 0

// Latenzen & Optionen
#define MQTT_FAST_ACTIVE   1
#define BASE_LOOP_MS       50
#define EDGE_LOG_MIN_MS    80
#define DEBOUNCE_MS        0
#define US_QUIET_AFTER_PUMP_MS 3000

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESP8266mDNS.h>
#include <ESP8266WiFi.h>
#include <AsyncMqttClient.h>
#include <SecretZugang.h>

const char* mqttServer = "192.168.178.100";
const uint16_t mqttPort = 1883;
const char* espname = "ESP_Regenwasser";
const char* espmqttname = "esp_RW";

// ===== Credentials v81 =====
const char* ssid = SECRET_SSID;
const char* password = SECRET_PASS;
const char* mqttUser = SECRET_MQTT_USER;
const char* mqttPassword = SECRET_MQTT_PASS;

AsyncMqttClient asyncClient;
volatile uint16_t MQTT_verbunden = 0;

// --- WLAN TX-Power Management ---
const float WIFI_TX_DBM_NORMAL = 17.0f;
const float WIFI_TX_DBM_LOW    = 10.0f;
static bool wifiLowActive = false;

volatile bool otaAktiv = false;
volatile uint16_t loopLock = 0;

// --- Publish-Takt & Silent-Window ---
const uint16_t PUB_INTERVAL_MS = 3000;
const uint16_t SILENT_AFTER_EDGE_MS = 10000;

// --- interner Zustandsautomat fürs gestaffelte Senden ---
static uint8_t  mqtt_pubStep = 255;
static uint32_t mqtt_lastPub = 0;
static uint32_t mqtt_lastEdge = 0;
static bool     mqtt_lastHahn = false;

const uint16_t ADPin = A0;
const uint16_t builtInLedPIN = LED_BUILTIN;
const uint16_t LedWasserhahnPIN = D5;
const uint16_t WasserhahnEinPIN = D6;
const uint16_t PumpenansteuerungPIN = D7;

uint32_t Nachlauf_kurz = 10UL * 60 / 2; // 300 Ticks à 2s = 600s = 10 min
uint32_t Nachlauf_lang = 60UL * 60 / 2; // 1800 Ticks à 2s = 3600s = 60 min
uint32_t startTime_Pumpe = 0;

uint32_t adWert = 0;
uint32_t secCount = 0;
uint32_t count_Pumpe = 0;
uint32_t duration_PumpeEin = 0;
int32_t startVolumen = 0;
int32_t EntnahmeVolumen = 0;

volatile uint16_t appFreigabe = 0;
volatile uint16_t WasserhahnAuf = LOW;
volatile bool pumpeAn = false;
volatile uint16_t Nachlauf = 0;
volatile int32_t volumenAD = 0;
volatile int32_t volumenADfil100 = 0;
volatile bool mqtt_flag_connected = 0;
volatile bool mqtt_flag_disconnected = 0;

const uint16_t sensorObenEchoPin = D1;
const uint16_t sensorUntenEchoPin = D2;
const uint16_t sensorObenTriggerPin = D3;
const uint16_t sensorUntenTriggerPin = D4;
uint32_t distanceUnten = 0;
uint32_t distanceOben = 0;
int32_t volumenUS = 0;
int32_t volumenUSfil100 = 0;
uint32_t g_usTimeouts = 0;
uint32_t lastPumpOffMs = 0;

// ===== DEBUG-/Timing-Metriken =====
#if DEBUG || DEBUG_MQTT
volatile uint32_t criticalOTATime = 0;
volatile uint32_t criticalLoopTime = 0;
volatile uint32_t criticalFunctionTime = 0;
volatile uint16_t criticalFunction = 0;
#endif

// ===== RTC-Trace: Ringpuffer für die letzten 16 Marks =====
struct RtcMark {
  uint32_t magic;
  uint32_t ms;
  uint8_t  where;
  uint8_t  pubStep;
  uint16_t flags;
};

struct RtcTrace {
  uint32_t magic;
  uint8_t  idx;
  uint8_t  count;
  uint16_t reserved;
  RtcMark  items[16];
};

static const uint32_t RTC_MAGIC  = 0xABCDCAFE;
static const uint32_t RTC_MMAGIC = 0xABCD4321;
// eboot_command (ESP8266 bootloader OTA) belegt RTC-Memory Offset 0..31 (128 Bytes).
// Unser Trace muss DAHINTER liegen, sonst wird der eboot-Command nach OTA zerstört.
static const uint8_t  RTC_TRACE_OFFSET = 32;

// RTC-Daily: Tageswerte überleben Soft-Reset, werden bei bewusstem Reset (Freigabe=99) gelöscht
struct RtcDaily {
  uint32_t magic;
  int32_t  entnahme;
  uint32_t durationMs;
  uint32_t countPumpe;
};
static const uint8_t  RTC_DAILY_OFFSET = 82;
static const uint32_t RTC_DAILY_MAGIC  = 0xDA117A6E;

static char g_diagBoot[200] = "";
static char g_diagException[192] = "";

#define RTC_W_ONMQTTCONNECT_IN       10
#define RTC_W_ONMQTTCONNECT_SUBDONE  11

void rtcTraceAdd(uint8_t whereCode){
  RtcTrace t;
  ESP.rtcUserMemoryRead(RTC_TRACE_OFFSET,(uint32_t*)&t,sizeof(t));
  if (t.magic != RTC_MAGIC) { memset(&t,0,sizeof(t)); t.magic = RTC_MAGIC; }

  RtcMark m;
  m.magic   = RTC_MMAGIC;
  m.ms      = millis();
  m.where   = whereCode;
  m.pubStep = mqtt_pubStep;
  m.flags   = (pumpeAn?1:0) | ((Nachlauf>0)?2:0) | (WiFi.isConnected()?4:0) | (MQTT_verbunden?8:0);

  t.items[t.idx] = m;
  t.idx = (t.idx + 1) & 0x0F;
  if (t.count < 16) t.count++;

  ESP.rtcUserMemoryWrite(RTC_TRACE_OFFSET,(uint32_t*)&t,sizeof(t));
}

void rtcDailySave() {
  RtcDaily d;
  d.magic      = RTC_DAILY_MAGIC;
  d.entnahme   = EntnahmeVolumen;
  d.durationMs = duration_PumpeEin;
  d.countPumpe = count_Pumpe;
  ESP.rtcUserMemoryWrite(RTC_DAILY_OFFSET, (uint32_t*)&d, sizeof(d));
}

void rtcDailyLoad() {
  RtcDaily d;
  ESP.rtcUserMemoryRead(RTC_DAILY_OFFSET, (uint32_t*)&d, sizeof(d));
  if (d.magic == RTC_DAILY_MAGIC) {
    EntnahmeVolumen   = d.entnahme;
    duration_PumpeEin = d.durationMs;
    count_Pumpe       = d.countPumpe;
    Serial.println("[RTC] Tageswerte wiederhergestellt.");
  }
}

void rtcDailyClear() {
  RtcDaily d;
  memset(&d, 0, sizeof(d));
  ESP.rtcUserMemoryWrite(RTC_DAILY_OFFSET, (uint32_t*)&d, sizeof(d));
}

void printRtcAfterBoot() {
  RtcTrace t;
  ESP.rtcUserMemoryRead(RTC_TRACE_OFFSET,(uint32_t*)&t,sizeof(t));
  if (t.magic != RTC_MAGIC || t.count == 0) {
    Serial.println("[RTC] kein Trace gefunden");
    return;
  }

  Serial.printf("[RTC] letzte %u Marks (ältester zuerst):\n", t.count);

  uint8_t start = (t.idx + 16 - t.count) & 0x0F;
  for (uint8_t i = 0; i < t.count; i++) {
    uint8_t pos = (start + i) & 0x0F;
    RtcMark &m = t.items[pos];
    Serial.printf("  t=%ums where=%u pubStep=%u flags=0x%X\n", m.ms, m.where, m.pubStep, m.flags);
  }
}

void captureBootDiag() {
  RtcTrace t;
  ESP.rtcUserMemoryRead(RTC_TRACE_OFFSET, (uint32_t*)&t, sizeof(t));

  // v94: rtcCodes enthält jetzt where:deltaMs je Marke (statt nur where),
  // um Soft-Reset-Ursachen zeitlich auflösen zu können (z.B. Prellen vs. normaler Vorgang).
  char rtcCodes[110] = "-";
  uint32_t lastMs = 0;
  uint16_t lastFlags = 0;

  if (t.magic == RTC_MAGIC && t.count > 0) {
    uint8_t n = t.count < 8 ? t.count : 8;
    uint8_t start = (t.idx + 16 - t.count) & 0x0F;
    uint8_t offset = t.count - n;
    rtcCodes[0] = 0;
    uint32_t prevMs = 0;
    for (uint8_t i = 0; i < n; i++) {
      uint8_t pos = (start + offset + i) & 0x0F;
      if (i > 0) {
        size_t len = strlen(rtcCodes);
        if (len < sizeof(rtcCodes) - 2) { rtcCodes[len] = ','; rtcCodes[len+1] = 0; }
      }
      uint32_t curMs = t.items[pos].ms;
      char tmp[16];
      if (i == 0) {
        snprintf(tmp, sizeof(tmp), "%u", t.items[pos].where);
      } else {
        snprintf(tmp, sizeof(tmp), "%u:+%lu", t.items[pos].where, (unsigned long)(curMs - prevMs));
      }
      strncat(rtcCodes, tmp, sizeof(rtcCodes) - strlen(rtcCodes) - 1);
      prevMs = curMs;
      lastMs = curMs;
      lastFlags = t.items[pos].flags;
    }
  }

  String reason = ESP.getResetReason();
  snprintf(g_diagBoot, sizeof(g_diagBoot), "rst=%s ms=%lu fl=0x%X rtc=[%s]",
           reason.c_str(), (unsigned long)lastMs, (unsigned)lastFlags, rtcCodes);

  if (reason.indexOf("Exception") >= 0) {
    String info = ESP.getResetInfo();
    snprintf(g_diagException, sizeof(g_diagException), "%s", info.c_str());
  }
}

// --- MQTT-Debug-Helfer ---
static void mqttDebug(const char* subtopic, const char* msg) {
#if MQTT
  if (!WiFi.isConnected() || !MQTT_verbunden) return;
  char topic[128];
  snprintf(topic, sizeof(topic), "%s/%s", espmqttname, subtopic);
  asyncClient.publish(topic, 0, false, msg);
#endif
}

// --- Soft-Hang-Detektor ---
volatile uint32_t lastAliveMs = 0;
volatile uint32_t lastHangReport = 0;
volatile uint8_t  lastLoopLockSeen = 0;

inline void setWifiPower(bool low) {
  if (low != wifiLowActive) {
    WiFi.setOutputPower(low ? WIFI_TX_DBM_LOW : WIFI_TX_DBM_NORMAL);
    wifiLowActive = low;
#if DEBUG
    Serial.printf("[WiFi] TX-Power -> %s (%.1f dBm)\n",
                  low ? "LOW" : "NORMAL",
                  low ? WIFI_TX_DBM_LOW : WIFI_TX_DBM_NORMAL);
#endif
  }
}

void ledAnsteuerung() {
  uint16_t onDurationIn = 200;
  uint16_t onDurationInBase = 3000;
  static uint16_t LedStateBuiltIn = LOW;
  static uint32_t previousMillisLedIn = 0;
  uint16_t onDurationHahn = 40;
  uint16_t onDurationHahnBase = 5000;
  static uint16_t LedStateHahn = LOW;
  static uint32_t previousMillisLedHahn = 0;

  uint32_t now = millis();
  lastAliveMs = now;

#if MQTT
  if (MQTT_verbunden == 1) {
    onDurationIn = 200;
    onDurationHahn = 40;
  } else {
    onDurationIn = 1500;
    onDurationHahn = 1500;
  }
#endif

  if (LedStateBuiltIn == LOW && now - previousMillisLedIn >= onDurationInBase) {
      previousMillisLedIn = now;
      LedStateBuiltIn = HIGH;
  } else if (LedStateBuiltIn == HIGH && now - previousMillisLedIn >= onDurationIn) {
      previousMillisLedIn = now;
      LedStateBuiltIn = LOW;
  }

  digitalWrite(builtInLedPIN, LedStateBuiltIn);
  yield();
  ESP.wdtFeed();

  if (LedStateHahn == LOW && now - previousMillisLedHahn >= onDurationHahnBase) {
      previousMillisLedHahn = now;
      LedStateHahn = HIGH;
  } else if (LedStateHahn == HIGH && now - previousMillisLedHahn >= onDurationHahn) {
      previousMillisLedHahn = now;
      LedStateHahn = LOW;
  }

  if ((WasserhahnAuf == HIGH && appFreigabe != 5) || appFreigabe == 1) {
      digitalWrite(LedWasserhahnPIN, (now / 200) % 2);
  } else if (WasserhahnAuf == HIGH) {
      digitalWrite(LedWasserhahnPIN, (now / 100) % 2);
  } else if (appFreigabe == 20) {
      digitalWrite(LedWasserhahnPIN, HIGH);
  } else if (Nachlauf) {
    uint32_t blinkInterval = 6 * 350;
    int32_t cappedVolumen = constrain(volumenAD, 10, 340);
    uint32_t onTime = 6 * cappedVolumen;
    uint32_t offTime = blinkInterval - onTime;
    uint32_t elapsedTime = now % blinkInterval;
    if (elapsedTime < onTime) {
        digitalWrite(LedWasserhahnPIN, HIGH);
    } else if (elapsedTime < onTime + offTime) {
        digitalWrite(LedWasserhahnPIN, LOW);
    }
  } else {
      digitalWrite(LedWasserhahnPIN, LedStateHahn);
  }
}

void wasserhahnControl() {
  static bool     lastStable = LOW;
  static bool     lastRaw = LOW;
  static uint32_t lastChange = 0;
  static uint32_t lastRtcWriteMs = 0;

  uint32_t now = millis();
  lastAliveMs = now;
  bool raw = digitalRead(WasserhahnEinPIN);

  if (raw != lastRaw) {
    lastRaw = raw;
    lastChange = now;
  }

  if (DEBOUNCE_MS == 0) {
    lastStable = raw;
  } else if ((now - lastChange) >= DEBOUNCE_MS) {
    lastStable = raw;
  }

  WasserhahnAuf = lastStable ? HIGH : LOW;

  static bool wasHighLastTime = false;
  bool pumpeAktiv = (
    (WasserhahnAuf == HIGH && appFreigabe != 5 &&
    (!wasHighLastTime || volumenAD >= 0 || now - startTime_Pumpe < 10000UL))
    || appFreigabe == 1
  );

  if (pumpeAktiv) {
    digitalWrite(PumpenansteuerungPIN, HIGH);
    pumpeAn = HIGH;
    Nachlauf = Nachlauf_kurz;

    if (!wasHighLastTime) {
#if MAX_DATA
      count_Pumpe++;
      startTime_Pumpe = now;
#endif
      startVolumen = volumenAD;
      wasHighLastTime = true;
      rtcDailySave();
    }
  } else {
    digitalWrite(PumpenansteuerungPIN, LOW);
    pumpeAn = LOW;
    if (wasHighLastTime) {
      if (volumenAD <= startVolumen && volumenAD >= 0 && startVolumen <= 500) {
        EntnahmeVolumen += (startVolumen - volumenAD);
      }
#if MAX_DATA
      if (startTime_Pumpe > 0) {
        uint32_t delta = now - startTime_Pumpe;
        if (delta < 60 * 60 * 1000UL) {
          duration_PumpeEin += delta;
        }
      }
#endif
      rtcDailySave();
      lastPumpOffMs = now;
    }
    wasHighLastTime = false;
  }

  bool currHahn = (WasserhahnAuf == HIGH);
  if (currHahn != mqtt_lastHahn) {
    if (now - lastRtcWriteMs >= EDGE_LOG_MIN_MS) {
      rtcTraceAdd(1);
      lastRtcWriteMs = now;
    }
    mqtt_lastEdge = now;

    // v79/v80: Keine direkte TX-Power-Absenkung hier.
    // Die TX-Power-Steuerung erfolgt ausschließlich zentral im scheduler().
  }
  mqtt_lastHahn = currHahn;

  yield();
  ESP.wdtFeed();
}

void periodic2sec() {
  secCount += 2;

  if (Nachlauf > 0) Nachlauf--;
  if (appFreigabe == 10) Nachlauf = Nachlauf_lang;

  adWert = analogRead(A0);
  yield();

  if (adWert < 80) adWert = 80;
  if (adWert > 1200) adWert = 1200;
  volumenAD = map(adWert, 112, 1000, 0, 350);
  volumenADfil100 = volumenADfil100 + (volumenAD * 100 - volumenADfil100) / 5;

  yield();
  ESP.wdtFeed();
}

void sendToSerial(int32_t wert, const char* Name, const char* Einheit, const int16_t Nachkommastellen) {
  Serial.print(Name);
  if (Nachkommastellen) {
    float floatWert = wert / 1000.0;
    Serial.print(floatWert, Nachkommastellen);
  } else {
    Serial.print(wert);
  }
  Serial.println(Einheit);
}

void serialDatenSenden() {
#if !DEBUG && !SERIAL_DATA
  return;
#endif

  Serial.println(" ");
  Serial.print("Reset-Grund: ");
  Serial.println(ESP.getResetReason());
  Serial.printf("SW-Version: %s\n", SwVersion);

  sendToSerial(secCount, "Sec Count: ", " ", 0);
  sendToSerial(MQTT_verbunden, "MQTT Status verbunden: ", " ", 0);
  yield();
  ESP.wdtFeed();

#if DEBUG
  Serial.print("Reset-Info: ");
  Serial.println(ESP.getResetInfo());
  Serial.print("Free heap: ");
  Serial.println(ESP.getFreeHeap());
  Serial.print("WiFi Status: ");
  if (WiFi.isConnected()) {
    Serial.print("Verbunden, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("Nicht verbunden");
  }

  sendToSerial(appFreigabe, "Freigabe: ", " ", 0);
  sendToSerial(volumenAD, "VolumenAD: ", " Liter", 0);
  yield();
  ESP.wdtFeed();

  sendToSerial(criticalOTATime, "kritische OTA Laufzeit: ", " msec", 0);
  sendToSerial(criticalLoopTime, "kritische Laufzeit der leeren Loop: ", " msec", 0);
  sendToSerial(criticalFunction, "kritische Funktion: ", " ", 0);
  sendToSerial(criticalFunctionTime, "kritische Laufzeit der längsten Task: ", " msec", 0);
  yield();
  ESP.wdtFeed();
#endif

#if SERIAL_DATA
  sendToSerial(secCount * 2000 / 60 / 60, "Laufzeit: ", " h", 2);
  sendToSerial(distanceUnten, "Distanz Unten: ", " cm", 0);
  sendToSerial(distanceOben, "Distanz Oben: ", " cm", 0);
  sendToSerial(volumenUS, "VolumenUS: ", " Liter", 0);
  sendToSerial(volumenUSfil100*10, "VolumenUSfil: ", " Liter", 2);
  sendToSerial(EntnahmeVolumen, "Entnahme: ", " Liter", 0);
  yield();
  ESP.wdtFeed();
  sendToSerial(adWert * 3300 / 1023, "ADSpannung: ", " mV", 0);
  sendToSerial(adWert, "AD-Wert: ", " ", 0);
  sendToSerial(volumenADfil100*10, "VolumenADfil: ", " Liter", 2);
  sendToSerial(WasserhahnAuf, "Wasserhahn: ", " ", 0);
  sendToSerial(Nachlauf, "Nachlauf Counter: ", " ", 0);
  sendToSerial(count_Pumpe, "Anzahl Pumpe Ein: ", " ", 0);
  sendToSerial(duration_PumpeEin / 1000, "Dauer Pumpe Ein: ", " Sec", 0);
#endif
}

#if MQTT

void onMqttConnect(bool sessionPresent) {
  Serial.println("==> MQTT erfolgreich verbunden!");
  mqtt_flag_connected = 1;

  char topic[64];
  snprintf(topic, sizeof(topic), "%s/Freigabe", espmqttname);
  asyncClient.subscribe(topic, 0);

  char topic2[64];
  snprintf(topic2, sizeof(topic2), "%s/diag/sw", espmqttname);
  asyncClient.publish(topic2, 0, false, SwVersion);

  uint32_t rom0 = system_get_userbin_addr();
  char slotInfo[96];
  // Slot 0 (User1) = 0x01000, Slot 1 (User2) = abhängig vom Layout (~0x81000).
  // 0x00000 wäre der Bootloader – User-Code startet nie dort.
  snprintf(slotInfo, sizeof(slotInfo), "SLOT %u (0x%08X)",
           (rom0 < 0x80000 ? 0 : 1), rom0);
  char topic3[64];
  snprintf(topic3, sizeof(topic3), "%s/diag/ota_slot", espmqttname);
  asyncClient.publish(topic3, 0, false, slotInfo);

  char topic4[64];
  snprintf(topic4, sizeof(topic4), "%s/diag/sketch_md5", espmqttname);
  asyncClient.publish(topic4, 0, false, ESP.getSketchMD5().c_str());

  char topic5[64];
  snprintf(topic5, sizeof(topic5), "%s/diag/boot", espmqttname);
  asyncClient.publish(topic5, 0, true, g_diagBoot);

  if (g_diagException[0] != 0) {
    char topic6[64];
    snprintf(topic6, sizeof(topic6), "%s/diag/exception", espmqttname);
    asyncClient.publish(topic6, 0, true, g_diagException);
  }

#if DEBUG_MQTT
  Serial.printf("[MQTT] → %s = %s (SW-Version)\n", topic2, SwVersion);
  Serial.printf("[MQTT] → %s = %s (OTA slot)\n", topic3, slotInfo);
  Serial.printf("[MQTT] → %s = %s (Sketch MD5)\n", topic4, ESP.getSketchMD5().c_str());
  Serial.printf("[MQTT] → %s = %s (boot diag)\n", topic5, g_diagBoot);
#endif
}

void onMqttDisconnect(AsyncMqttClientDisconnectReason reason) {
  mqtt_flag_disconnected = 1;
  mqtt_pubStep = 255;
  Serial.print("[MQTT] Verbindung verloren. Grund: ");
  Serial.println((int)reason);
}

void onMqttMessage(char* topic, char* payload, AsyncMqttClientMessageProperties, size_t len, size_t, size_t) {
  char expectedTopic[64];
  snprintf(expectedTopic, sizeof(expectedTopic), "%s/Freigabe", espmqttname);
  if (strcmp(topic, expectedTopic) == 0) {
    char buff[16] = {0};
    strncpy(buff, payload, len < (sizeof(buff) - 1) ? len : (sizeof(buff) - 1));
    appFreigabe = atoi(buff);
  }
}

void setupMQTT() {
  asyncClient.onConnect(onMqttConnect);
  asyncClient.onDisconnect(onMqttDisconnect);
  asyncClient.onMessage(onMqttMessage);

  asyncClient.setServer(mqttServer, mqttPort);
  asyncClient.setCredentials(mqttUser, mqttPassword);
  asyncClient.setClientId(espmqttname);
  asyncClient.setKeepAlive(15);
  asyncClient.setCleanSession(true);
}

void sendMQTT(long wert, const char* topic, const int16_t Nachkommastellen) {
  if (pumpeAn) return;
  if (MQTT_verbunden != 1) return;
  if (millis() - mqtt_lastEdge < SILENT_AFTER_EDGE_MS) return;

  char msg[24];
  if (Nachkommastellen) dtostrf(wert / 1000.0, 0, Nachkommastellen, msg);
  else ltoa(wert, msg, 10);

#if DEBUG_MQTT
  Serial.printf("[MQTT] → %s = %s\n", topic, msg);
#endif

  asyncClient.publish(topic, 0, false, msg);
}

void sendMQTT_float(float wert, const char* topic, uint8_t nks) {
  if (pumpeAn) return;
  if (MQTT_verbunden != 1) return;
  if (millis() - mqtt_lastEdge < SILENT_AFTER_EDGE_MS) return;

  char msg[24];
  dtostrf(wert, 0, nks, msg);
  asyncClient.publish(topic, 0, false, msg);
}

void mqttDatenSenden() {
  if (pumpeAn) return;

  char topic[64];
  snprintf(topic, sizeof(topic), "%s/secCount", espmqttname);
  sendMQTT(secCount, topic, 0);
  snprintf(topic, sizeof(topic), "%s/VolumenAD_Liter", espmqttname);
  sendMQTT(volumenADfil100 / 100, topic, 0);
  yield();
  ESP.wdtFeed();

#if ULTRASCHALL
  snprintf(topic, sizeof(topic), "%s/Distanz_unten_cm", espmqttname);
  sendMQTT(distanceUnten, topic, 0);
  snprintf(topic, sizeof(topic), "%s/Distanz_oben_cm", espmqttname);
  sendMQTT(distanceOben, topic, 0);
  snprintf(topic, sizeof(topic), "%s/VolumenUS_Liter", espmqttname);
  sendMQTT(volumenUSfil100 / 100, topic, 0);
  yield();
  ESP.wdtFeed();
#endif

#if MAX_DATA
  snprintf(topic, sizeof(topic), "%s/Entnahme_Liter", espmqttname);
  sendMQTT(EntnahmeVolumen, topic, 0);
  snprintf(topic, sizeof(topic), "%s/Anzahl_Pumpe_Ein", espmqttname);
  sendMQTT(count_Pumpe, topic, 0);
  yield();
  ESP.wdtFeed();
  snprintf(topic, sizeof(topic), "%s/Dauer_Pumpe_Ein_sec", espmqttname);
  sendMQTT(duration_PumpeEin / 1000, topic, 0);
#endif
}

void mqttDatenSenden_start() {
  if (millis() - mqtt_lastEdge < SILENT_AFTER_EDGE_MS) return;
  mqtt_pubStep = 0;
  mqtt_lastPub = 0;
  rtcTraceAdd(2);
}

// contiguous steps, unabhängig von den Compile-Flags
enum MqttPubStep : uint8_t {
  MQTT_STEP_SECCOUNT = 0,
  MQTT_STEP_VOL_AD,
#if ULTRASCHALL
  MQTT_STEP_DIST_UNTEN,
  MQTT_STEP_DIST_OBEN,
  MQTT_STEP_VOL_US,
  MQTT_STEP_US_ERR,
#endif
#if MAX_DATA
  MQTT_STEP_ENTNAHME,
  MQTT_STEP_PUMPE_COUNT,
  MQTT_STEP_PUMPE_DAUER,
#endif
  MQTT_STEP_HEAP,
  MQTT_STEP_DONE
};

void mqttDatenSenden_tick() {
  if (pumpeAn) return;
  if (!MQTT_verbunden || !WiFi.isConnected()) return;
  if (mqtt_pubStep == 255) return;
  if (millis() - mqtt_lastEdge < SILENT_AFTER_EDGE_MS) return;
  if (millis() - mqtt_lastPub < PUB_INTERVAL_MS) return;

  char topic[64];
  char msg[24];

  switch ((MqttPubStep)mqtt_pubStep) {
    case MQTT_STEP_SECCOUNT:
      snprintf(topic, sizeof(topic), "%s/secCount", espmqttname);
      snprintf(msg, sizeof(msg), "%lu", (unsigned long)secCount);
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_VOL_AD:
      snprintf(topic, sizeof(topic), "%s/VolumenAD_Liter", espmqttname);
      snprintf(msg, sizeof(msg), "%d", volumenADfil100 / 100);
      asyncClient.publish(topic, 0, false, msg);
      break;

#if ULTRASCHALL
    case MQTT_STEP_DIST_UNTEN:
      snprintf(topic, sizeof(topic), "%s/Distanz_unten_cm", espmqttname);
      snprintf(msg, sizeof(msg), "%lu", (unsigned long)distanceUnten);
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_DIST_OBEN:
      snprintf(topic, sizeof(topic), "%s/Distanz_oben_cm", espmqttname);
      snprintf(msg, sizeof(msg), "%lu", (unsigned long)distanceOben);
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_VOL_US:
      snprintf(topic, sizeof(topic), "%s/VolumenUS_Liter", espmqttname);
      snprintf(msg, sizeof(msg), "%d", volumenUSfil100 / 100);
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_US_ERR:
      snprintf(topic, sizeof(topic), "%s/diag/us_err", espmqttname);
      snprintf(msg, sizeof(msg), "%lu", (unsigned long)g_usTimeouts);
      asyncClient.publish(topic, 0, false, msg);
      break;
#endif

#if MAX_DATA
    case MQTT_STEP_ENTNAHME:
      snprintf(topic, sizeof(topic), "%s/Entnahme_Liter", espmqttname);
      snprintf(msg, sizeof(msg), "%d", EntnahmeVolumen);
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_PUMPE_COUNT:
      snprintf(topic, sizeof(topic), "%s/Anzahl_Pumpe_Ein", espmqttname);
      snprintf(msg, sizeof(msg), "%lu", (unsigned long)count_Pumpe);
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_PUMPE_DAUER:
      snprintf(topic, sizeof(topic), "%s/Dauer_Pumpe_Ein_sec", espmqttname);
      snprintf(msg, sizeof(msg), "%lu", (unsigned long)(duration_PumpeEin / 1000));
      asyncClient.publish(topic, 0, false, msg);
      break;
#endif

    case MQTT_STEP_HEAP:
      snprintf(topic, sizeof(topic), "%s/diag/heap", espmqttname);
      snprintf(msg, sizeof(msg), "%u", ESP.getFreeHeap());
      asyncClient.publish(topic, 0, false, msg);
      break;

    case MQTT_STEP_DONE:
    default:
      mqtt_pubStep = 255;
      return;
  }

  mqtt_pubStep++;
  if (mqtt_pubStep >= MQTT_STEP_DONE) {
    mqtt_pubStep = 255;
  }
  mqtt_lastPub = millis();
}
#endif

#if ULTRASCHALL
int32_t getDistance(int16_t triggerPin, int16_t echoPin) {
  digitalWrite(triggerPin, LOW);
  delayMicroseconds(2);
  digitalWrite(triggerPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(triggerPin, LOW);

  uint32_t duration = pulseIn(echoPin, HIGH, 70000);
  ESP.wdtFeed();
  if (duration == 0) g_usTimeouts++;
  int32_t distance_cm = duration * 0.034 / 2;
  return distance_cm;
}

int32_t calculateVolume(int32_t distanceUnten, int32_t distanceOben) {
  float volume = 0.0f;
  if (distanceUnten > 53) {
    volume = 0.0f;
  } else if (distanceUnten > 20) {
    volume = (2.46f * 53.0f) - (2.46f * (float)distanceUnten);
  } else if (distanceUnten <= 20 && distanceOben > 20) {
    volume = 351.0f - (2.46f * (float)(distanceOben - 20));
  } else if (distanceUnten <= 20 && distanceOben <= 20) {
    volume = 351.0f;
  }
  if ((distanceOben < 10 || distanceOben > 200) && volume > 150.0f) {
    volume = 150.0f;
  }
  if (distanceUnten < 10 || distanceUnten > 100) {
    volume = 400.0f;
  }
  if (isnan(volume) || isinf(volume)) {
    volume = 0.0f;
  }
  return (int32_t)volume;
}

void ultraschall() {
  static bool lastRunOben = true;
  uint32_t distanceRoh = 0;
  if (lastRunOben) {
     lastRunOben = false;
     distanceRoh = getDistance(sensorUntenTriggerPin, sensorUntenEchoPin);
     if (distanceRoh > distanceUnten+1) {
         distanceUnten += 1;
      } else {
        if (distanceRoh < distanceUnten-1) {
           distanceUnten -= 1;
        } else {
           distanceUnten = distanceRoh;
        }
     }
   } else {
     lastRunOben = true;
     distanceRoh = getDistance(sensorObenTriggerPin, sensorObenEchoPin);
     if (distanceRoh > distanceOben+1) {
         distanceOben += 1;
      } else {
        if (distanceRoh < distanceOben-1) {
         distanceOben -= 1;
        } else {
           distanceOben = distanceRoh;
        }
     }
  }
  volumenUS = calculateVolume(distanceUnten, distanceOben);
  volumenUSfil100 = volumenUSfil100 +(volumenUS*100-volumenUSfil100)/5;
}
#endif

void scheduler() {
  static uint32_t lastBaseLoop = 0;
  static uint32_t lastMainLoop = 0;
  static uint32_t lastPrintLoop = 0;
  static uint32_t lastWifiReconnectAttempt = 0;
  static uint32_t lastMqttReconnectAttempt = 0;
  static uint32_t lastMqttFLoop = 0;
  static uint32_t lastMqttSLoop = 0;
  static uint32_t lastUSloop = 0;
  static uint32_t wifiRetryIntervalMs = 60000UL;

  if (mqtt_flag_connected) { MQTT_verbunden = 1; mqtt_flag_connected = 0; }
  if (mqtt_flag_disconnected) { MQTT_verbunden = 0; mqtt_flag_disconnected = 0; }

  uint32_t now = millis();
  lastAliveMs = now;

  if (WiFi.isConnected()) {
    wifiRetryIntervalMs = 60000UL;
  }

  if (!loopLock && (now - lastBaseLoop > BASE_LOOP_MS)) {
    loopLock=1;
    lastBaseLoop = now;
    wasserhahnControl();
  }
  else if (!loopLock && (now - lastMainLoop > 2000)) {
    loopLock=2;
    lastMainLoop = now;
    periodic2sec();
  }
  else if (!loopLock && (now - lastPrintLoop > 5000)) {
    loopLock=3;
    lastPrintLoop = now;
    serialDatenSenden();
  }
#if MQTT
#if MQTT_FAST_ACTIVE
  else if (!loopLock && MQTT_verbunden && WiFi.isConnected() && Nachlauf != 0 && !pumpeAn
           && (now - lastMqttFLoop > 30000)
           && (millis() - mqtt_lastEdge > SILENT_AFTER_EDGE_MS)) {
    loopLock=10;
    lastMqttFLoop = now;
    mqttDatenSenden_start();
    yield();
  }
#endif
  else if (!loopLock && MQTT_verbunden && WiFi.isConnected() && Nachlauf == 0 && !pumpeAn
           && (now - lastMqttSLoop > 300000)
           && (millis() - mqtt_lastEdge > SILENT_AFTER_EDGE_MS)) {
    loopLock=11;
    lastMqttSLoop = now;
    mqttDatenSenden_start();
    yield();
  }

  // v80: Variante A - robuster WLAN-Reconnect mit Backoff, ohne ESP.restart()
  else if (!loopLock && !WiFi.isConnected() && !pumpeAn && (now - lastWifiReconnectAttempt >= wifiRetryIntervalMs)) {
      loopLock=20;
      lastWifiReconnectAttempt = now;
      Serial.printf("[WiFi] Nicht verbunden – Reconnect-Versuch (Intervall=%lu ms)\n",
                    (unsigned long)wifiRetryIntervalMs);
      rtcTraceAdd(5);

      WiFi.disconnect(false);
      for (int i = 0; i < 5; i++) {
        delay(10);
        ESP.wdtFeed();
      }
      WiFi.begin(ssid, password);

      if (wifiRetryIntervalMs < 10UL * 60UL * 1000UL) {
        wifiRetryIntervalMs *= 2UL;
        if (wifiRetryIntervalMs > 10UL * 60UL * 1000UL) {
          wifiRetryIntervalMs = 10UL * 60UL * 1000UL;
        }
      }
  }
#endif
  else if (!loopLock && WiFi.isConnected() && !MQTT_verbunden && !pumpeAn && (now - lastMqttReconnectAttempt > 15000)) {
    loopLock=21;
    lastMqttReconnectAttempt = millis();
    if (!asyncClient.connected()) {
      Serial.println("[MQTT] Starte Verbindungsaufbau...");
      rtcTraceAdd(3);
      asyncClient.connect();
      ESP.wdtFeed();
    }
  }
#if ULTRASCHALL
  else if (!loopLock && !pumpeAn && (now - lastPumpOffMs > US_QUIET_AFTER_PUMP_MS)
           && (now - lastUSloop > 10000)) {
    loopLock=30;
    lastUSloop = now;
    ultraschall();
  }
#endif

#if MQTT
  uint32_t now2 = millis();
  static uint32_t lastMqttTick = 0;
  if (now2 - lastMqttTick > 10) {
    lastMqttTick = now2;
    mqttDatenSenden_tick();
  }

  // TX-Power während echtem Pumpenlauf NICHT reduzieren
  {
    bool wantLow = (!pumpeAn && Nachlauf > 0);
    setWifiPower(wantLow);
  }
#endif

  {
    uint32_t now3 = millis();
    if (now3 - lastAliveMs > 1500) {
      if (now3 - lastHangReport > 10000) {
        lastHangReport = now3;
        lastLoopLockSeen = loopLock;
        Serial.printf("[HANG] no progress %lums (loopLock=%u, WiFi=%d, MQTT=%d)\n",
                      (unsigned long)(now3 - lastAliveMs),
                      (unsigned)lastLoopLockSeen,
                      (int)WiFi.isConnected(), (int)MQTT_verbunden);
        char msg[96];
        snprintf(msg, sizeof(msg), "stall_ms=%lu lock=%u wifi=%d mqtt=%u",
                 (unsigned long)(now3 - lastAliveMs),
                 (unsigned)lastLoopLockSeen,
                 (int)WiFi.isConnected(), (unsigned)MQTT_verbunden);
        mqttDebug("diag/hang", msg);
        rtcTraceAdd(99);
      }
    }
  }
}

extern "C" {
  #include "user_interface.h"
}

#if DEBUG
void printOtaSlotInfo() {
  uint32_t rom0 = system_get_userbin_addr();
  Serial.printf("\n=== OTA SLOT INFO ===\n");
  Serial.printf("system_get_userbin_addr() = 0x%08X\n", rom0);
  Serial.printf("Currently booting from: %s\n", (rom0 < 0x80000 ? "SLOT 0" : "SLOT 1"));
  Serial.printf("ESP.getSketchSize() = %u\n", ESP.getSketchSize());
  Serial.printf("ESP.getFreeSketchSpace() = %u\n", ESP.getFreeSketchSpace());
  Serial.printf("=====================\n\n");
}
#endif

void setup() {
  delay(200);

  pinMode(builtInLedPIN, OUTPUT);
#if ULTRASCHALL
  pinMode(sensorObenTriggerPin, OUTPUT);
  pinMode(sensorUntenTriggerPin, OUTPUT);
  pinMode(sensorObenEchoPin, INPUT);
  pinMode(sensorUntenEchoPin, INPUT);
#endif
  pinMode(WasserhahnEinPIN, INPUT);
  pinMode(PumpenansteuerungPIN, OUTPUT);
  pinMode(LedWasserhahnPIN, OUTPUT);
  pinMode(ADPin, INPUT);

  digitalWrite(builtInLedPIN, LOW);

  Serial.begin(115200);
  printRtcAfterBoot();
  captureBootDiag();
  rtcDailyLoad();

  WiFi.begin(ssid, password);

  // OTA/mDNS-Fix + WLAN-Stabilisierung
  WiFi.setSleep(false);

  uint32_t startAttemptTime = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttemptTime < 10000) {
    delay(500);
    Serial.print(".");
    ESP.wdtFeed();
    yield();
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[WiFi] Verbunden!");
    Serial.print("[WiFi] IP: "); Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n[WiFi] Verbindung fehlgeschlagen.");
  }

#if MQTT
  digitalWrite(builtInLedPIN, HIGH);
  setupMQTT();
  for (int i = 0; i < 10; i++) {
    delay(100);
    ESP.wdtFeed();
    yield();
  }
  digitalWrite(builtInLedPIN, LOW);
#endif

#if OTA
  digitalWrite(builtInLedPIN, HIGH);
  if (MDNS.begin(espname)) {
    char mdnsBuf[96];
    snprintf(mdnsBuf, sizeof(mdnsBuf), "[mDNS] Dienst gestartet als: %s.local", espname);
    Serial.println(mdnsBuf);
  } else {
    Serial.println("[mDNS] Fehler beim Start.");
  }

  ArduinoOTA.onStart([]() {
    otaAktiv = true;
    rtcTraceAdd(4);

    WiFi.setSleep(false);
    setWifiPower(false);

    IPAddress ip = WiFi.localIP();
    char ipstr[32];
    snprintf(ipstr, sizeof(ipstr), "%u.%u.%u.%u", ip[0],ip[1],ip[2],ip[3]);
    Serial.println("[OTA] Update gestartet...");
    Serial.printf("[OTA] Target IP: %s, Sketch size=%u, Free OTA space=%u\n",
                  ipstr, ESP.getSketchSize(), ESP.getFreeSketchSpace());
    char msg[96];
    snprintf(msg, sizeof(msg), "start ip=%s cur=%u free=%u",
             ipstr, ESP.getSketchSize(), ESP.getFreeSketchSpace());
    mqttDebug("ota/status", msg);
    mqttDebug("ota/target_ip", ipstr);
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    unsigned int pct = total ? (progress * 100u) / total : 0u;
    static unsigned int lastSent = 200;
    if (pct >= lastSent + 20 || pct == 0 || pct >= 100) {
      lastSent = (pct/20)*20;
      Serial.printf("[OTA] Fortschritt: %u%%\n", pct);
      char b[16];
      snprintf(b, sizeof(b), "%u%%", pct);
      mqttDebug("ota/progress", b);
    }
    ESP.wdtFeed();
  });

  ArduinoOTA.onEnd([]() {
    otaAktiv = false;
    // kein rtcTraceAdd hier: eboot_command liegt bei RTC-Offset 0, onEnd wird
    // NACH Update.end() aufgerufen – jeder RTC-Write bei Offset 0 würde ihn zerstören.
    // Mit RTC_TRACE_OFFSET=32 wäre es technisch sicher, aber unnötig kurz vor restart().
    bool hasErr = Update.hasError();
    bool fin    = Update.isFinished();
    String md5  = Update.md5String();
    Serial.printf("[OTA] Ende. hasError=%d isFinished=%d md5=%s size=%u\n",
                  hasErr, fin, md5.c_str(), Update.size());
    if (!hasErr && fin) {
      mqttDebug("ota/status", "end-ok");
      mqttDebug("ota/md5", md5.c_str());
    } else {
      char b[48];
      snprintf(b, sizeof(b), "end-bad err=%d fin=%d", (int)hasErr, (int)fin);
      mqttDebug("ota/status", b);
    }
    Serial.println("[OTA] Starte neu...");
    WiFi.setSleep(true);
    for (int i = 0; i < 20; i++) {
      ESP.wdtFeed();
      delay(100);
    }
    ESP.restart();
  });

  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("[OTA] Fehler [%u] code=%u free=%u size=%u\n",
                  error, Update.getError(), ESP.getFreeSketchSpace(), Update.size());
    char b[32];
    snprintf(b, sizeof(b), "err=%u code=%u", (unsigned)error, Update.getError());
    mqttDebug("ota/status", b);
  });

  ArduinoOTA.setHostname(espname);
  ArduinoOTA.begin();
  Serial.println("[OTA] Initialisierung abgeschlossen");
  digitalWrite(builtInLedPIN, LOW);
#endif

  Serial.printf("SW-Version: %s\n", SwVersion);
#if DEBUG
  Serial.printf("Flash real=%u, ide=%u\n", ESP.getFlashChipRealSize(), ESP.getFlashChipSize());
  Serial.printf("Sketch size=%u, Free OTA space=%u\n", ESP.getSketchSize(), ESP.getFreeSketchSpace());
  Serial.printf("Sketch MD5=%s\n", ESP.getSketchMD5().c_str());
  printOtaSlotInfo();
#endif

  Serial.println("Setup abgeschlossen");
  Serial.println(" ");
}

void loop() {
  uint32_t loopStart = micros();
#if DEBUG
  sendToSerial(loopStart,"                                    Laufzeit: ", " µs Loop Start",0);
#endif

#if OTA
  ArduinoOTA.handle();
#if DEBUG_MQTT
  uint32_t otaDuration = micros() - loopStart;
  if (otaDuration > criticalOTATime && secCount > 5) {
    criticalOTATime = otaDuration;
    char topic[64];
    snprintf(topic, sizeof(topic), "%s/kritischeOTAZeit", espmqttname);
    sendMQTT(criticalOTATime, topic, 0);
  }
#endif
#endif

  if (otaAktiv) {
    uint16_t ledState = (millis() / 100) % 2;
    digitalWrite(builtInLedPIN, ledState);
    digitalWrite(LedWasserhahnPIN, ledState);
    loopLock = 0;
  } else {
    scheduler();
    ledAnsteuerung();
  }

  if (appFreigabe == 99) {
    Serial.println("Reset-Signal empfangen. Führe Neustart durch...");
    rtcDailyClear();
    delay(100);
    ESP.restart();
  }

#if DEBUG_MQTT
  static uint32_t functionTimeAcc = 0;
  static uint16_t functionLoopCount = 0;
  static uint32_t baseLoopCount = 0;
  static uint32_t lastMinute = 0;
  if (secCount > 1 ) {
    if (loopLock == 0) {
      baseLoopCount += 1;
      uint32_t loopDur = micros() - loopStart;
      if (loopDur > criticalLoopTime) {
          criticalLoopTime = loopDur;
      }
    } else {
      uint32_t loopDur = micros() - loopStart;
      functionTimeAcc += loopDur;
      functionLoopCount += 1;
      if (loopDur > criticalFunctionTime) {
          criticalFunctionTime = loopDur;
          criticalFunction = loopLock;
      }
    }
    if (millis() - lastMinute >= 60000) {
      lastMinute = millis();
      char topic[64];
      snprintf(topic, sizeof(topic), "%s/secCount", espmqttname);
      sendMQTT(secCount, topic, 0);
      snprintf(topic, sizeof(topic), "%s/kritischeLoopZeit", espmqttname);
      sendMQTT(criticalLoopTime, topic, 0);
      snprintf(topic, sizeof(topic), "%s/kritischeFunktionsZeit", espmqttname);
      sendMQTT(criticalFunctionTime, topic, 0);
      snprintf(topic, sizeof(topic), "%s/kritischeFunktion", espmqttname);
      sendMQTT(criticalFunction, topic, 0);
      snprintf(topic, sizeof(topic), "%s/FunctionCount", espmqttname);
      sendMQTT(functionLoopCount, topic, 0);
      snprintf(topic, sizeof(topic), "%s/LoopCount", espmqttname);
      sendMQTT(baseLoopCount, topic, 0);
      float loopLoad = (float)criticalLoopTime / 10000.0f * 100.0f;
      snprintf(topic, sizeof(topic), "%s/Looplast", espmqttname);
      sendMQTT_float(loopLoad, topic, 2);
      float functionLoad = (float)functionTimeAcc / 60000000.0f * 100.0f;
      snprintf(topic, sizeof(topic), "%s/Funktionslast", espmqttname);
      sendMQTT_float(functionLoad, topic, 2);

      criticalLoopTime = 0;
      criticalFunctionTime = 0;
      criticalFunction = 0;
      functionTimeAcc = 0;
      functionLoopCount = 0;
      baseLoopCount = 0;
    }
  }
#endif

  loopLock = 0;
  lastAliveMs = millis();
  yield();
  ESP.wdtFeed();

#if DEBUG
  sendToSerial(micros(),"                                    Laufzeit: ", " µs Code Ende",0);
#endif
}
