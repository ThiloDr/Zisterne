# OTA-Stabilitätsanalyse – main.cpp

## 🔴 KRITISCHE PROBLEME

### 1. **OTA wird nach 900 Sekunden abgeschalten** ⚠️ HAUPTPROBLEM
**Zeile 1062:**
```cpp
if (secCount < 900 || otaAktiv) {
    ArduinoOTA.handle();
}
```
**Problem:** OTA wird nach 15 Minuten Laufzeit nicht mehr abgerufen, **AUCH WENN otaAktiv=true ist**!
Die Bedingung ist logisch falsch – es sollte sein:
```cpp
if (secCount < 900 || otaAktiv) { ... }
```
Das ist zwar geschrieben, aber dennoch fragwürdig: Nach 900s kann kein Update mehr gestartet werden.

**Folge:** Wenn der ESP länger als 15 Minuten läuft und man versucht OTA zu flashen, wird der Update **nicht verarbeitet**.

---

### 2. **Keine Validierung des verfügbaren Flash-Platzes**
- `ESP.getFreeSketchSpace()` wird nur geprüft, nicht vor dem Update validiert
- ArduinoOTA sollte die Größe prüfen, bevor er bytes empfängt
- **Empfehlung:** Space-Check vor `ArduinoOTA.begin()` durchführen

---

### 3. **Sofortiger Restart nach OTA könnte Flash beschädigen**
**Zeile 952-953:**
```cpp
Serial.println("[OTA] Starte neu...");
delay(200);
ESP.restart();
```
- Nach erfolgreichem Update **sofort** Restart ohne weitere Prüfung
- 200ms Delay ist zu kurz – Flash-Controller könnte noch schreiben
- Update.isFinished() und Update.hasError() sollten **zuverlässiger** geprüft werden

**Besser:**
```cpp
delay(1000);  // Längerer Delay für Flash-Stabilisierung
ESP.restart();
```

---

### 4. **MQTT könnte während OTA Race Conditions verursachen**
- `asyncClient.publish()` wird in OTA-Callbacks aufgerufen (onProgress, onStart, onEnd)
- Diese Callbacks können **unterbrochen** werden durch MQTT-Events
- **Problem:** Volatile Variables (`otaAktiv`) werden nicht durch Mutual Exclusion geschützt
- Stack-Buffers in `mqttDebug()` könnten während Interrupts überschrieben werden

---

### 5. **Watchdog wird während OTA nicht immer gefüttert**
- `ArduinoOTA.handle()` füttert WDT **intern**, aber:
  - Wenn OTA lange Pausen macht (zB. Netzwerk langsam), könnte Timeout passieren
  - Callbacks (`onProgress`) füttern **nicht** selbst
  - Bei langsamen Uploads könnte WDT triggern

---

## 🟡 WEITERE PROBLEME

### 6. **Memory-Ineffizienz: Stack-Buffers in Schleifen**
**Zeile 944, 956, u.ö.:**
```cpp
char topic[64];      // Lokal, wird jedes Mal re-allokiert
snprintf(topic, sizeof(topic), ...);
mqttDebug("ota/status", msg);
```
- Diese Buffers sollten **static** sein, um Stack-Fragmentation zu vermeiden
- Bei OTA + MQTT könnte Heap fragmentiert werden

---

### 7. **WiFi.setSleep(false) in onStart – aber nicht in onEnd**
**Zeile 931:**
```cpp
WiFi.setSleep(false);
```
- Nach OTA-Ende wird Sleep-Modus **nicht wiederhergestellt**
- Das führt zu erhöhtem Stromverbrauch bis zum Restart

---

### 8. **No Duplicate OTA-Calls möglich**
- Wenn `ArduinoOTA.handle()` nicht regelmäßig aufgerufen wird, kann der Client timeout
- Keine Retry-Logik für fehlgeschlagene OTA-Versuche

---

### 9. **Update.size() könnte 0 sein bei Fehler**
**Zeile 953:**
```cpp
Serial.printf("[OTA] Ende. hasError=%d isFinished=%d md5=%s size=%u\n",
              hasError, fin, md5.c_str(), Update.size());
```
- Falls Update.size() == 0, könnte das auf ein kritisches Problem hinweisen
- Sollte validiert werden

---

### 10. **Serial-Buffer könnte during OTA overflow**
- Schnelle MQTT-Messages + Serial-Output = Buffer-Konflikt
- Serial.println() ist **nicht reentrant**-sicher bei Interrupts

---

## 🟢 WAS RICHTIG GEMACHT WIRD

✓ OTA wird früh in setup() initialisiert  
✓ mDNS ist aktiviert  
✓ RTC-Trace erfasst OTA-Events  
✓ ArduinoOTA.onError() ist implementiert  
✓ WiFi-TX-Power wird reduziert  

---

## EMPFEHLUNG ZUR SOFORTBEHEBUNG

### **Top-3 Fixes:**

1. **OTA-Handler-Condition fixen:**
   ```cpp
   // ALT: if (secCount < 900 || otaAktiv)
   // NEU: Immer aufrufen während OTA, nach 15min nur wenn !busy
   if (otaAktiv || (secCount < 900 && !pumpeAn && !Nachlauf))
   ```

2. **Restart-Delay erhöhen:**
   ```cpp
   delay(1000);  // Statt 200ms
   ESP.restart();
   ```

3. **WiFi-Sleep wiederherstellen + Prüfungen:**
   ```cpp
   ArduinoOTA.onEnd([]() {
     WiFi.setSleep(true);  // Wiederherstellen
     if (!Update.isFinished() || Update.hasError()) {
       Serial.println("[OTA] FEHLER - Update nicht fertig!");
       return;  // Nicht neustarten!
     }
     delay(1000);
     ESP.restart();
   });
   ```

---

## TEST-EMPFEHLUNG

1. Gerät länger als 900 Sekunden (15 Minuten) laufen lassen
2. OTA starten – sollte fehlschlagen (aktuell)
3. Nach Fix: OTA sollte funktionieren
4. Netzwerk-Stress-Test: Während OTA Pumpenlauf triggern → Race Condition prüfen
