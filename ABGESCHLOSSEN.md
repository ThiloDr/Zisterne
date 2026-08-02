# Abschlussdokumentation – Regenwasser-Zisternensteuerung

## Projektstatus
- Firmware für ESP8266 abgeschlossen und erfolgreich gebaut
- Hardware-EMV-Fix umgesetzt, keine Resets mehr
- Nachlauf-/Füllstand-Versand auf v95 stabilisiert
- PlatformIO-Build für Environment d1_mini_usb erfolgreich

## Wichtige Änderungen
- Nachlauf-Silent-Window von 30 s auf 10 s verkürzt
- Produktivmodus: serielle Datenausgabe vollständig stummgeschaltet
- Diagnose-Marker usDiagArmed entfernt
- Version auf v95 erhöht
- WLAN-Reconnect mit Backoff beibehalten, kein ESP.restart()
- Soft-Hang-Detektor, RTC-Trace, OTA, MQTT und Sendeintervalle unverändert belassen

## Verifiziert
- PlatformIO Build: erfolgreich
- Upload: erfolgreich über d1_mini_usb
- Marker-Prüfung: usDiagArmed nicht mehr vorhanden

## Hinweise für Betrieb und Weiterentwicklung
- Secrets bleiben in src/SecretZugang.h und dürfen nicht in Git committed werden
- OTA- und MQTT-Ziele sind in platformio.ini konfiguriert
- Bei weiteren Änderungen bitte die bestehende Struktur und die gesetzten Intervalle beachten
