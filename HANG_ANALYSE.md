# Hard-Hang-Analyse: Regenwasser ESP8266

**Ziel:** Kritische Szenarien identifizieren, wo ESP hart aufhängt und stromlos gemacht werden muss.

---

## 🔴 KRITISCHE HANG-RISIKEN

### 1. **setup() WiFi-Wait: 10s Blocking ohne WDT**
**Zeile 1007-1010:**
```cpp
uint32_t startAttemptTime = millis();
while (WiFi.status() != WL_CONNECTED && millis() - startAttemptTime < 10000) {
  delay(500);
  Serial.print(".");
}
```

**PROBLEM:** 
- ESP8266 Watchdog-Timeout: ~8 Sekunden
- setup() wartet 10 Sekunden **ohne yield()/ESP.wdtFeed()**
- Wenn WiFi-Verbindung fehlschlägt → **HARD HANG nach ~8s**
- Keine Möglichkeit, Reboot auszulösen

**Symptom:** ESP bleibt beim Starten hängen, LED an, stromlos-Reset notwendig

**Fix erforderlich:** WDT füttern in der Schleife

---

### 2. **setup() MQTT Delay(1000) ohne WDT**
**Zeile 1024:**
```cpp
setupMQTT();
delay(1000);
```

**PROBLEM:**
- Nach MQTT-Setup 1s blocking Delay ohne WDT-Feed
- Falls MQTT-Initialisierung problematisch → Hardlock möglich
- Auch Zeile 1026, 1029 haben ähnliche Delays

**Fix:** Wenigstens einen yield() rein

---

### 3. **WiFi.disconnect() in scheduler() kann blockieren**
**Zeile 932-934:**
```cpp
WiFi.disconnect(false);
delay(50);
WiFi.begin(ssid, password);
```

**PROBLEM:**
- `WiFi.disconnect(false)` kann bei aktiver Verbindung 100-500ms blockieren
- Wenn das in einem kritischen Moment passiert → WDT könnte timeout
- `delay(50)` ist absolute Sperre, kein WDT-Feed

**Symptom:** Plötzlicher Hang bei WiFi-Reconnect, speziell nach Netzwerkausfall

---

### 4. **Keine Timeout auf asyncClient.connect()**
**Zeile 944:**
```cpp
if (!asyncClient.connected()) {
  Serial.println("[MQTT] Starte Verbindungsaufbau...");
  rtcTraceAdd(3);
  asyncClient.connect();  // ← Kann unbounded blockieren
}
```

**PROBLEM:**
- `asyncClient.connect()` hat keine Timeout
- Wenn MQTT-Broker nicht antwortet → Unbegrenztes Warten
- TCP 3-way-Handshake kann bis 30-60s dauern ohne Antwort
- **Watchdog wird überschritten**

**Symptom:** Hang, wenn MQTT-Broker offline ist

---

### 5. **onMqttConnect() Callback unkontrolliert**
**Zeile 783-795:**
```cpp
void onMqttConnect(bool sessionPresent) {
  Serial.println("==> MQTT erfolgreich verbunden!");
  mqtt_flag_connected = 1;
  rtcTraceAdd(RTC_W_ONMQTTCONNECT_IN);

  char topic[64];
  snprintf(topic, sizeof(topic), "%s/Freigabe", espmqttname);
  asyncClient.subscribe(topic, 0);  // ← Blocking?
  rtcTraceAdd(RTC_W_ONMQTTCONNECT_SUBDONE);
  // ...
}
```

**PROBLEM:**
- Callbacks laufen im MQTT-Event-Context
- subscribe() könnte blockieren
- RTC-Schreiben in Callback kann zu Race Conditions führen

---

### 6. **rtcTraceAdd() bei jedem WiFi-Reconnect aufgerufen**
**Zeile 936 in scheduler():**
```cpp
rtcTraceAdd(5);  // ← RTC-Memory-Schreib-I/O
```

**PROBLEM:**
- RTC-Memory-Zugriff ist I/O-Operation (~10-100µs)
- Wenn sehr häufig aufgerufen: Akkumuliert zu längeren Hangs
- Speziell: `ESP.rtcUserMemoryWrite()` ist nicht-trivial

**Symptom:** Mehrfache kurze Stalls, die sich summieren

---

### 7. **loopLock nicht thread-safe bei OTA**
**Zeile 1099-1108:**
```cpp
#if OTA
  if (secCount < 900 || otaAktiv) {
    ArduinoOTA.handle();
    // ...
  }
#endif

if (otaAktiv) {
  // LED blinken, aber scheduler() läuft NICHT
} else {
  scheduler();
  ledAnsteuerung();
}
```

**PROBLEM:**
- Wenn `otaAktiv == true`, läuft `scheduler()` nicht
- `loopLock` bleibt möglicherweise in Zustand > 0
- Am Ende loop(): `loopLock = 0;` (Zeile 1149)
- **Race Condition:** OTA + loopLock + volatile ohne Synchronisation

**Symptom:** Unvorhersehbare Behavior während OTA-Update

---

### 8. **Heap-Fragmentation durch String-Concatenation**
**Zeile 1030:**
```cpp
Serial.println("[mDNS] Dienst gestartet als: " + String(espname) + ".local");
```

**PROBLEM:**
- `String()` Operator allokiert dynamisch Heap
- Bei häufigen Aufrufen: Heap-Fragmentation
- Nach Stunden: `ESP.getFreeHeap()` fällt auf kritische Werte
- Weitere Heap-Allokationen fail → Unpredictable behavior

**Symptom:** Nach Stunden Laufzeit: Sporadische Hangs/Reboots

---

### 9. **Keine Bounds-Checks bei volatile appFreigabe**
**Zeile 1133:**
```cpp
if (appFreigabe == 99) {
  Serial.println("Reset-Signal empfangen. Führe Neustart durch...");
  delay(100);
  ESP.restart();
}
```

**PROBLEM:**
- `appFreigabe` ist global volatile
- Nur Wert 99 triggert Restart
- Aber: MQTT-Message könnte beliebig fehlinterpretiert werden
- Wenn `appFreigabe` zufällig 99 ist (durch Overflow oder Fehler) → Unerwarteter Restart

**Nicht kritisch für Hang, aber Sicherheitsproblem**

---

### 10. **analogRead() blockiert periodisch**
**Zeile 423 in periodic2sec():**
```cpp
adWert = analogRead(A0);
yield();
```

**PROBLEM:**
- `analogRead()` kann bis zu 300µs dauern
- Wenn zu viele andere Operationen gleichzeitig: Sum of blocking calls
- Sollte OK sein, aber mehrfach: 
  - yield() nach analogRead
  - aber vorher? Nein!

**Symptom:** Jitter, aber kein Hard-Hang normalerweise

---

## 🟡 RACE CONDITIONS

### 11. **Volatile Variables ohne Mutual Exclusion**
- `mqtt_flag_connected`, `mqtt_flag_disconnected` (Zeile 110)
- `otaAktiv` (Zeile 61)
- `loopLock` (Zeile 62)
- `mqtt_pubStep` (Zeile 74)

**PROBLEM:**
- Asynchrone Callbacks schreiben diese
- loop() / scheduler() lesen diese
- Kein Lock-Mechanismus
- Bei Race: Inconsistent state möglich

**Beispiel:**
```
[MQTT-Event-Handler]                [main loop]
asyncClient.onConnect() aufgerufen
  mqtt_flag_connected = 1  
  scheduler() liest: mqtt_flag_connected = 0 (nicht gesetzt noch)
    MQTT_verbunden = 0
  ...
  mqtt_flag_connected = 0 (gelesen)
```

---

## 🟢 WAS RICHTIG GEMACHT WIRD

✓ **Soft-Hang-Detektor** (Zeile 1114+): Erkennt >1.5s ohne Fortschritt
✓ **WDT-Feeding regelmäßig**: ESP.wdtFeed() in vielen Funktionen
✓ **yield() Calls**: Verhindert Starvation
✓ **loopLock Mechanismus**: Verhindert Gleichzeitigkeit
✓ **RTC-Trace**: Gute Diagnostik nach Hang
✓ **BaseLoop 50ms**: Nicht zu aggresiv

---

## LÖSUNGEN FÜR HARD-HANGS

### **Fix 1: setup() WiFi-Wait mit WDT**
```cpp
uint32_t startAttemptTime = millis();
while (WiFi.status() != WL_CONNECTED && millis() - startAttemptTime < 10000) {
  delay(100);
  Serial.print(".");
  ESP.wdtFeed();  // ← HINZUFÜGEN
  yield();        // ← HINZUFÜGEN
}
```

---

### **Fix 2: Delays in setup() schützen**
```cpp
digitalWrite(builtInLedPIN, HIGH);
setupMQTT();
for (int i = 0; i < 10; i++) {  // 1s in 100ms chunks
  delay(100);
  ESP.wdtFeed();
  yield();
}
digitalWrite(builtInLedPIN, LOW);
```

---

### **Fix 3: WiFi.disconnect() mit Safety**
```cpp
WiFi.disconnect(false);  // Async disconnect
// Nicht blockieren, sondern Flag setzen
// Reconnect später versuchen
// Oder: kleinere Delay mit WDT
for (int i = 0; i < 5; i++) {
  delay(10);
  ESP.wdtFeed();
}
WiFi.begin(ssid, password);
```

---

### **Fix 4: Timeout auf asyncClient.connect()**
```cpp
if (!asyncClient.connected()) {
  static uint32_t lastMqttConnectAttempt = 0;
  if (millis() - lastMqttConnectAttempt > 30000) {  // Max 30s Abstand
    lastMqttConnectAttempt = millis();
    Serial.println("[MQTT] Starte Verbindungsaufbau...");
    rtcTraceAdd(3);
    asyncClient.connect();
  }
}
```

---

### **Fix 5: String-Concatenation vermeiden**
```cpp
// ALT (Heap-Fragmentation):
Serial.println("[mDNS] Dienst gestartet als: " + String(espname) + ".local");

// NEU (Stack-Puffer):
char buf[128];
snprintf(buf, sizeof(buf), "[mDNS] Dienst gestartet als: %s.local", espname);
Serial.println(buf);
```

---

### **Fix 6: loopLock während OTA sichern**
```cpp
if (otaAktiv) {
  uint16_t ledState = (millis() / 100) % 2;
  digitalWrite(builtInLedPIN, ledState);
  digitalWrite(LedWasserhahnPIN, ledState);
  loopLock = 0;  // ← SICHERSTELLEN, dass loopLock gelöscht wird
} else {
  scheduler();
  ledAnsteuerung();
}
```

---

### **Fix 7: Heap-Monitor**
```cpp
// Periodisch checken
if (millis() % 10000 == 0) {
  uint32_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < 20000) {
    Serial.printf("[WARN] Low heap: %u bytes\n", freeHeap);
    // Optional: Graceful degradation oder Restart
  }
}
```

---

## TEST-SZENARIEN FÜR HANG-VALIDIERUNG

1. **WiFi offline während Setup**: Sollte nach 10s weitermachen
2. **MQTT-Broker offline**: Sollte reconnect mit Timeout versuchen
3. **MQTT-Message-Flood**: 1000 msg/sec → sollte nicht hängen
4. **OTA während Pumpenlauf**: Sollte OTA ignore oder sichern
5. **Long-term (24h)**: Heap sollte nicht fragmentieren
6. **Netzwerk-Ausfall/-Recovery**: Sollte sich selbst erholen

---

## PRIORISIERUNG DER FIXES

| Prio | Problem | Auswirkung | Lösung |
|------|---------|-----------|--------|
| **P0** | setup() 10s WiFi-Wait ohne WDT | **HARD HANG** | WDT+yield in loop |
| **P1** | WiFi.disconnect() blockiert | Hang bei reconnect | Timeout implementieren |
| **P2** | asyncClient.connect() timeout | 30s+ Hang möglich | Max-Interval setzen |
| **P3** | String-Concatenation Heap | Fragmentation nach Stunden | snprintf verwenden |
| **P4** | loopLock Race bei OTA | Unpredictable Behavior | Sichern während OTA |
| **P5** | Volatile ohne Lock | Race Conditions | Atomare Operationen |
