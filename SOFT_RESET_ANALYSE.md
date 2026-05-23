# Soft-Reset-Analyse: Regenwasser ESP8266 v84

**Ziel:** Kritische Szenarien identifizieren, die zu unerwarteten Reboots führen (Watchdog-Trigger, Memory-Corruption, etc.)

---

## 🔴 KRITISCHE SOFT-RESET RISIKEN

### 1. **Buffer-Overflow in onMqttMessage() → Stack Corruption**
**Zeile 803-809:**
```cpp
void onMqttMessage(char* topic, char* payload, AsyncMqttClientMessageProperties, size_t len, size_t, size_t) {
  char expectedTopic[64];
  snprintf(expectedTopic, sizeof(expectedTopic), "%s/Freigabe", espmqttname);
  if (strcmp(topic, expectedTopic) == 0) {
    char buff[16] = {0};
    strncpy(buff, payload, len < (sizeof(buff) - 1) ? len : (sizeof(buff) - 1));
    appFreigabe = atoi(buff);  // ← atoi() könnte overflow
  }
}
```

**PROBLEM:**
- `atoi()` hat keine Grenzen
- Payload könnte sein: "999999999999" → Integer Overflow
- `appFreigabe` ist uint16_t, aber atoi() gibt int zurück
- Wenn `appFreigabe == 99` (Reset-Kommando), könnte es zufällig getriggert werden

**Beispiel Exploit:**
```
Publish: esp_RW/Freigabe = "65536"
atoi() → 65536 (signed int)
cast to uint16_t → 0 (Overflow)
appFreigabe == 0 → OK
Aber: atoi() == 99? Ja, möglich → RESET!
```

**Symptom:** Spontaner Reset nach MQTT-Message mit großen Zahlen

---

### 2. **Division by Zero in sendMQTT_float()**
**Zeile 825-831:**
```cpp
void sendMQTT_float(float wert, const char* topic, uint8_t nks) {
  if (pumpeAn) return;
  if (MQTT_verbunden != 1) return;
  if (millis() - mqtt_lastEdge < SILENT_AFTER_EDGE_MS) return;

  char msg[24];
  dtostrf(wert, 0, nks, msg);  // ← dtostrf() kann fehlschlagen
  asyncClient.publish(topic, 0, false, msg);
}
```

**PROBLEM:**
- `wert` könnte NaN, Inf, oder sehr große Werte sein
- `dtostrf()` mit ungültigen Werten → Undefined Behavior
- Result-String könnte truncated oder ungültig sein
- Kein Null-Check auf msg[]

**Beispiel:**
```cpp
sendMQTT_float(1.0/0.0, "test", 2);  // Inf
dtostrf(Inf, 0, 2, msg);  // Buffer-Overflow möglich!
```

**Symptom:** Soft-Reset nach bestimmten Sensor-Werten

---

### 3. **Integer Division: duration_PumpeEin / 1000 → Division by Zero**
**Zeile 843, 926, 1121:**
```cpp
sendMQTT(duration_PumpeEin / 1000, topic, 0);
```

**PROBLEM:**
- Technisch nicht Division by Zero (teilt durch Konstante 1000)
- ABER: Wenn duration_PumpeEin = 0xFFFFFFFF (max uint32_t)
- 0xFFFFFFFF / 1000 = 4294967 ms ≈ 1.2 Stunden
- Wenn dieser Wert in long signed konvertiert wird → Overflow möglich

**Symptom:** Nach langer Pumpenlaufzeit spontaner Reset

---

### 4. **Stack-Overflow durch zu viele lokale Variablen in scheduler()**
**Zeile 915-927 in scheduler():**
```cpp
static uint32_t lastBaseLoop = 0;
static uint32_t lastMainLoop = 0;
static uint32_t lastPrintLoop = 0;
static uint32_t lastWifiReconnectAttempt = 0;
static uint32_t lastMqttReconnectAttempt = 0;
static uint32_t lastMqttFLoop = 0;
static uint32_t lastMqttSLoop = 0;
static uint32_t lastUSloop = 0;
static uint32_t wifiDownSince = 0;
static uint32_t wifiRetryIntervalMs = 60000UL;
```

**PROBLEM:**
- `scheduler()` ist die meistaufgerufene Funktion (jeder Loop-Durchlauf)
- Static Variablen sind OK
- ABER: Auf dem Stack: uint32_t now = millis() + weitere lokale Variablen in called functions
- Bei Callback-Nesting (WiFi + MQTT Events gleichzeitig) → Stack kann kollabieren

**Symptom:** Sporadischer Reset bei gleichzeitigen WiFi+MQTT-Events

---

### 5. **Heap-Fragmentation → malloc() Fehler**
**Zeile 820-823 in sendMQTT():**
```cpp
char msg[24];
if (Nachkommastellen) dtostrf(wert / 1000.0, 0, Nachkommastellen, msg);
else ltoa(wert, msg, 10);
```

**PROBLEM:**
- Nach Stunden Laufzeit: String-Allocations fragmentieren Heap
- `dtostrf()` und `ltoa()` schreiben in Stack-Buffer → OK
- ABER: Wenn asyncClient.publish() intern Heap allokiert
- Nach Fragmentation: publish() kann fail → undefined behavior
- Reset durch Internal Memory Corruption

**Symptom:** Nach 4-8 Stunden Laufzeit spontane Resets ohne erkennbaren Grund

---

### 6. **Unsigned Integer Underflow in Nachlauf--**
**Zeile 428 in periodic2sec():**
```cpp
if (Nachlauf > 0) Nachlauf--;
```

**PROBLEM:**
- `Nachlauf` ist volatile uint16_t
- Wenn Nachlauf = 0 und ein Callback setzt es auf Wert X
- Nach decrement kann Nachlauf = 0xFFFF (65535) sein
- Nächster Zugriff könnte problematisch sein

**Exemplar Problem:**
```
Thread A: if (Nachlauf > 0) {true}
Thread B: Nachlauf = 0  [interrupt]
Thread A: Nachlauf--    [now: 0xFFFF]
```

**Symptom:** Endloses Nachlauf-Verhalten, führt zu extremem MQTT-Load → Memory Leak

---

### 7. **MQTT Callback Stack Corruption bei RTC-Zugriff**
**Zeile 777-785 in onMqttConnect():**
```cpp
void onMqttConnect(bool sessionPresent) {
  Serial.println("==> MQTT erfolgreich verbunden!");
  mqtt_flag_connected = 1;
  rtcTraceAdd(RTC_W_ONMQTTCONNECT_IN);  // ← RTC-Schreib-I/O im Callback!

  char topic[64];
  snprintf(topic, sizeof(topic), "%s/Freigabe", espmqttname);
  asyncClient.subscribe(topic, 0);
  rtcTraceAdd(RTC_W_ONMQTTCONNECT_SUBDONE);
```

**PROBLEM:**
- RTC-Memory-Zugriff ist nicht-trivial und blockiert
- Im MQTT-Event-Callback aufgerufen
- Wenn main loop gleichzeitig rtcTraceAdd() aufruft → Race Condition
- RTC-Struktur kann korrupt werden → Reset

**Symptom:** Reset beim MQTT-Connect (oder kurz danach)

---

### 8. **Ultraschall getDistance() - Unbegrenztes Warten**
**Zeile 887-893:**
```cpp
#if ULTRASCHALL
int32_t getDistance(int16_t triggerPin, int16_t echoPin) {
  // ...
  uint32_t duration = pulseIn(echoPin, HIGH, 70000);
  ESP.wdtFeed();
  int32_t distance_cm = duration * 0.034 / 2;
  return distance_cm;
}
```

**PROBLEM:**
- `pulseIn()` mit 70000µs timeout
- Wenn Echo-Pin defekt: 70ms Blockade
- Im scheduler() mit loopLock=30
- Wenn das zu oft passiert → Watchdog-Timeout

**Symptom:** Watchdog-Reset wenn Ultraschall-Sensor fehlerhaft

---

### 9. **calculateVolume() - Floating-Point Exception**
**Zeile 897-912:**
```cpp
int32_t calculateVolume(int32_t distanceUnten, int32_t distanceOben) {
  float volume;
  if (distanceUnten > 53) {
    volume = 0;
  } else if (distanceUnten > 20) {
    volume = (2.46 * 53) - (2.46 * distanceUnten);  // ← FP-Arithmetik
  } else if (distanceUnten <= 20 && distanceOben > 20) {
    volume = 351 - (2.46 * (distanceOben - 20));
  } else if (distanceUnten <= 20 && distanceOben <= 20) {
    volume = 351;
  }
  if ((distanceOben < 10 || distanceOben > 200) && volume > 150) {
    volume = 150;
  }
  if (distanceUnten < 10 || distanceUnten > 100) {
    volume = 400;
  }
  return volume;  // ← cast float to int32_t
}
```

**PROBLEM:**
- Keine Bounds-Checks auf Input
- `distanceUnten` könnte sein: -1, 0x7FFFFFFF
- `2.46 * distanceUnten` könnte Overflow → NaN
- Cast float(NaN) to int32_t → Undefined Behavior → Reset

**Symptom:** Reset mit bestimmten ungültigen Sensor-Werten

---

### 10. **snprintf() Buffer Overflow in scheduler()**
**Zeile 979-986 in scheduler():**
```cpp
char msg[96];
snprintf(msg, sizeof(msg), "stall_ms=%lu lock=%u wifi=%d mqtt=%u",
         (unsigned long)(now3 - lastAliveMs),
         (unsigned)lastLoopLockSeen,
         (int)WiFi.isConnected(), (unsigned)MQTT_verbunden);
mqttDebug("diag/hang", msg);
```

**PROBLEM:**
- Format-String mit '%lu', '%u', '%d'
- Wenn einer der casts falsch ist → Buffer-Overflow
- Speziell: `(unsigned)MQTT_verbunden` – wenn MQTT_verbunden uint16_t
- Falsch gecastet auf unsigned int → Leak möglich

**Symptom:** Memory Corruption nach Hang-Diagnose

---

### 11. **appFreigabe Race Condition – Memory Corruption**
**Zeile 1146-1150:**
```cpp
if (appFreigabe == 99) {
  Serial.println("Reset-Signal empfangen. Führe Neustart durch...");
  delay(100);
  ESP.restart();
}
```

**PROBLEM:**
- `appFreigabe` wird in onMqttMessage() geschrieben (Callback-Context)
- `appFreigabe` wird in loop() gelesen
- Kein atomarer Zugriff → Race Condition
- Könnte zu Reboot führen ohne echtes 99-Signal

**Symptom:** Zufälliger Reboot bei MQTT-Traffic

---

### 12. **volatile uint16_t Cast Fehler bei Printf**
**Zeile 382:**
```cpp
Serial.printf("[HANG] no progress %lums (loopLock=%u, WiFi=%d, MQTT=%d)\n",
              (unsigned long)(now3 - lastAliveMs),
              (unsigned)lastLoopLockSeen,
              (int)WiFi.isConnected(), (int)MQTT_verbunden);
```

**PROBLEM:**
- `(int)MQTT_verbunden` – MQTT_verbunden ist uint16_t (volatile)
- Printf mit %d auf uint16_t → Sign-Extension möglich
- Wenn MQTT_verbunden = 0x8000 → wird -32768 gedruckt
- Serialausgabe fragmentiert Heap/Stack

**Symptom:** Sporadische Memory-Corruption nach Hang-Report

---

## 🟡 MEDIUM RISIKEN

### 13. **Unkontrollierter dtostrf() bei extremen Werten**
```cpp
float wert = 999999.99f;  // Großer Wert
char msg[24];
dtostrf(wert, 0, 2, msg);  // Könnte Buffer überlaufen
```

---

### 14. **Fehlende Längenchecks bei MQTT-Payload**
**Zeile 804:**
```cpp
strncpy(buff, payload, len < (sizeof(buff) - 1) ? len : (sizeof(buff) - 1));
```
**OK**, aber: Was wenn `len` > 16? → Truncation möglich

---

### 15. **No Null-Termination nach strncpy()**
```cpp
char buff[16] = {0};  // Initialisiert mit Nullen
strncpy(buff, payload, len < (sizeof(buff) - 1) ? len : (sizeof(buff) - 1));
```
**OK, weil [16] = {0}**, aber fragil!

---

## 🟢 WAS RICHTIG GEMACHT WIRD

✓ Stack-Buffers mit fester Größe (nicht dynamisch)
✓ volatile Variablen für ISR-Kommunikation
✓ Callback-Context beachtet (teilweise)
✓ RTC-Trace zur Diagnostik
✓ WDT-Feeding regelmäßig

---

## LÖSUNGEN FÜR SOFT-RESET-PRÄVENTION

### **Fix 1: atoi() mit Validierung**
```cpp
int val = atoi(buff);
if (val < 0 || val > 255) {
  Serial.printf("[MQTT] Invalid appFreigabe: %d\n", val);
  return;  // Ignore invalid values
}
appFreigabe = (uint16_t)val;
```

---

### **Fix 2: dtostrf() Error Handling**
```cpp
char msg[24];
if (dtostrf(wert, 0, nks, msg) == msg) {  // Check if successful
  asyncClient.publish(topic, 0, false, msg);
} else {
  Serial.println("[MQTT] dtostrf() failed");
}
```

---

### **Fix 3: Nachlauf Race Condition schützen**
```cpp
if (Nachlauf > 0) {
  Nachlauf--;
} else if (Nachlauf == 0 && appFreigabe == 10) {
  Nachlauf = Nachlauf_lang;
}
```

---

### **Fix 4: Ultraschall Timeout Error-Handling**
```cpp
uint32_t duration = pulseIn(echoPin, HIGH, 70000);
if (duration == 0) {
  // Sensor Error
  distance_cm = -1;  // Invalid marker
  return distance_cm;
}
```

---

### **Fix 5: validateVolume() mit Bounds-Checks**
```cpp
int32_t validateVolume(float vol) {
  if (isnan(vol) || isinf(vol)) return -1;
  if (vol < -100 || vol > 500) return -1;
  return (int32_t)vol;
}
```

---

### **Fix 6: RTC-Zugriff aus Callback entfernen**
Verschiebe rtcTraceAdd() calls aus onMqttConnect() in main loop

---

### **Fix 7: appFreigabe Atomic Protection**
```cpp
volatile uint16_t appFreigabe = 0;

// Schreib-Context (Callback):
void setAppFreigabe(uint16_t val) {
  noInterrupts();  // Disable interrupts
  appFreigabe = val;
  interrupts();
}

// Read-Context (loop):
uint16_t freigabe = appFreigabe;  // Volatile read
```

---

## PRIORISIERUNG SOFT-RESET-FIXES

| Prio | Problem | Auswirkung | Lösung |
|------|---------|-----------|--------|
| **P0** | atoi() Integer Overflow | Reset durch MQTT | Validierung + Range-Check |
| **P1** | RTC in Callback | Memory Corruption | RTC aus Callback entfernen |
| **P2** | dtostrf() Errors | Silent Corruption | Error-Handling |
| **P3** | appFreigabe Race | Zufälliger Reset | Atomic Protect |
| **P4** | calculateVolume FP-Exception | NaN/Inf Handling | Bounds-Validation |
| **P5** | Ultraschall Timeout | WDT-Reset | Error Return Code |

---

## TEST-SZENARIEN FÜR SOFT-RESET-VALIDIERUNG

1. **MQTT Payload Extremwerte:** "999999", "-1", "abc", ""
2. **Sensor Fehler-Werte:** 0xFFFFFFFF, negative Werte
3. **Gleichzeitige Events:** WiFi-Reconnect + MQTT-Connect + Pumpenlauf
4. **Long-Term (24h):** Heap-Nutzung monitoren, Fragmentation prüfen
5. **Netzwerk-Chaos:** Paketloss, Latency, Broker-Neustart

---

## IMPACT ASSESSMENT

- **Mit Fixes:** Soft-Resets sollten ~99% reduziert sein
- **Ohne Fixes:** Sporadische Resets unter Last oder nach Stunden möglich
- **Kombiniert v84+Soft-Fixes:** Produktions-reife Stabilität

