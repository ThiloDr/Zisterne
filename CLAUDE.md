# Regenwasser Zisternensteuerung – Projektkontext für Claude Code

## Was dieses Projekt macht
ESP8266-basierte Steuerung einer Regenwasser-Zisterne.
- Pumpensteuerung mit Nachlauf (kurz/lang)
- Füllstandsmessung via ADC (Drucksensor) + optional Ultraschall
- MQTT-Telemetrie an lokalen Broker (192.168.178.100:1883)
- OTA-Update über ArduinoOTA / mDNS
- WLAN-Reconnect mit exponentiellem Backoff (kein ESP.restart())
- RTC-Ringpuffer für Crash-Trace (16 Einträge)
- Soft-Hang-Detektor mit MQTT-Diagnose

## Hardware
- **Board:** LOLIN(WEMOS) D1 R2 & mini (ESP8266, 80 MHz, 4MB Flash)
- **Pins:**
  - D5: LED Wasserhahn
  - D6: Wasserhahn-Eingang (digital)
  - D7: Pumpenansteuerung
  - A0: ADC Drucksensor (112..1000 → 0..350 Liter)
  - D1/D2/D3/D4: Ultraschall (optional, aktuell deaktiviert)

## Wichtige Compile-Flags (in main.cpp)
```cpp
#define OTA 1           // OTA aktiv
#define MQTT 1          // MQTT aktiv
#define MAX_DATA 1      // Erweiterte Statistiken
#define ULTRASCHALL 0   // Ultraschall deaktiviert
#define DEBUG 0         // Kein Debug-Output
```

## Bekannte Probleme / Offene Punkte
- OTA flasht manchmal nicht stabil → Ursache noch unklar
- `SecretZugang.h` enthält echte Credentials → NIE committen!

## Projektstruktur
```
src/
  main.cpp          ← Hauptsketch (aus .ino migriert)
  SecretZugang.h    ← Credentials (in .gitignore!)
  SecretZugang.h.example ← Vorlage für neue Entwickler
platformio.ini      ← Board + Library Konfiguration
CLAUDE.md           ← Diese Datei (Kontext für KI)
.gitignore
```

## Libraries
- `AsyncMqttClient` (ottowinter/esphome-Variante)
- `ArduinoOTA`, `ESP8266mDNS`, `ESP8266WiFi`, `Ticker` → im ESP8266-Core

## MQTT Topics (Prefix: `esp_RW/`)
- `secCount` – Laufzeit in Sekunden
- `VolumenAD_Liter` – Füllstand (gefiltert)
- `Entnahme_Liter` – Gesamtentnahme
- `Anzahl_Pumpe_Ein` – Pumpen-Einschaltzähler
- `Dauer_Pumpe_Ein_sec` – Gesamtlaufzeit Pumpe
- `Freigabe` ← Subscribe (0=normal, 1=Pumpe forcieren, 5=Pumpe sperren, 10=Nachlauf-lang, 20=LED, 99=Restart)
- `diag/sw` – SW-Version
- `diag/hang` – Hang-Meldungen
- `ota/status`, `ota/progress` – OTA-Feedback
