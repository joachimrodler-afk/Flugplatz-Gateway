# Flugplatz-Gateway

Ein ESP32 für **Wetterstation 5.0** und **Bluetti-Gateway v2.0**, zusammengeführt aus
[Wetterstation-5.0](https://github.com/joachimrodler-afk/Wetterstation-5.0) und
[Bluetti-v2.0](https://github.com/joachimrodler-afk/Bluetti-v2.0).

- Wetter: BME280 (Temperatur, Feuchte, Druck), Windgeschwindigkeit und -richtung, Batteriespannung,
  Upload an Wettermonster alle 10 min
- Bluetti AC200MAX per Bluetooth (Modbus): Akkustand, Leistungen, AC/DC-Ausgang, Packs, ThingSpeak alle 5 min
- Rabenschreck an GPIO 14, Zustand bleibt nach Neustart erhalten
- OTA-Update, Task-Watchdog (30 s), läuft auch ohne WLAN weiter

## Inbetriebnahme

1. `include/secrets.example.h` nach `include/secrets.h` kopieren und dort die echten Zugangsdaten eintragen.
   `secrets.h` steht in `.gitignore` und wird nie hochgeladen (das Repository ist öffentlich).
2. Erstes Flashen **per USB**: PlatformIO → `esp32dev` → **Upload**. Per OTA geht das erste Mal nicht:
   Die Firmware (1,34 MB) braucht die Partitionstabelle `min_spiffs` (1,9 MB je App). Auf einem ESP32 mit
   der Standard-Tabelle (1,25 MB, z. B. die bisherige Wetterstation) passt sie nicht, und OTA kann die
   Partitionstabelle nicht ändern.
3. Danach per WLAN: Umgebung `esp32dev_ota` (`upload_port` in `platformio.ini`, eingetragen ist
   192.168.1.101). Das OTA-Passwort steht in `secrets.h` und muss vor dem Upload zusätzlich als
   Umgebungsvariable `OTA_PASSWORD` gesetzt sein (PowerShell: `$env:OTA_PASSWORD = "..."`;
   dauerhaft: `setx OTA_PASSWORD "..."`, danach VS Code neu starten).
4. Serieller Monitor mit **115200 Baud**.

## Verdrahtung

| Funktion | Pin |
|---|---|
| BME280 SDA / SCL (I2C, Adresse 0x76) | GPIO 21 / 22 |
| Windgeschwindigkeit (4–20 mA über 120 Ω) | GPIO 34 |
| Windrichtung | GPIO 35 |
| Batteriespannung (Teiler 5,4) | GPIO 36 |
| Rabenschreck | GPIO 14 |

Alle Analogeingänge liegen am ADC1 und funktionieren auch bei aktivem WLAN.
Der ESP32 muss in Bluetooth-Reichweite der Bluetti stehen (wenige Meter).

## Weboberfläche

| Adresse | Inhalt | Login |
|---|---|---|
| `http://flugplatz-gateway.local/` | Übersicht: Wetter, Rabenschreck, Bluetti | nein (Rabenschreck-Schalter: ja) |
| `/bluetti` | Bluetti-Seite wie bisher | nein |
| `/fernsteuerung` | Rabenschreck-Fernsteuerung; geschaltet wird per Knopf (`POST /led1on`, `POST /led1off`) | ja |
| `/fertig_on` | Weiterleitung wie bisher | nein |
| `/api/weather`, `/api/status`, `/api/raw`, `/api/regstats`, `/api/switch`, `/api/packlog` | JSON, nur lesend | nein |
| `POST /api/rabenschreck?on=1` bzw. `on=0` | Rabenschreck schalten | ja |
| Port **81**, beliebige Adresse | öffentliche Wetter-Tabelle wie bisher | nein |

Portweiterleitung im Router (Gateway auf 192.168.1.101):

| Eintrag | Ziel | Bemerkung |
|---|---|---|
| Rabenschreck | 192.168.1.101:80 | unverändert; Übersicht, Fernsteuerung, `/bluetti` |
| Sensoren | 192.168.1.101:81 | unverändert; öffentliche Wetter-Tabelle |
| Bluetti | – | entfällt (bisher 192.168.1.107:8080); Bluetti jetzt unter `/bluetti` auf Port 80 |

## Serielle Befehle

| Befehl | Wirkung |
|---|---|
| `r` | Kalibrierwert Wind anzeigen |
| `w<Zahl>` | Kalibrierwert setzen (in %, 100 = unverändert), z. B. `w105` |
| `s1` / `s0` | Rabenschreck an / aus |
| `p1` / `p0` | Messwerte bei jeder Messung ausgeben an / aus |
| `f` | Sensorfehler und Upload-Statistik |

Kalibrierwert und Rabenschreck-Zustand liegen im NVS-Bereich `weather`, wie bei Wetterstation 5.0.
Wird das Gateway auf den ESP32 der alten Wetterstation geflasht, bleiben die Werte erhalten.

## Aufbau

| Datei | Inhalt |
|---|---|
| `include/config.h` | Pins, Intervalle, Ports, Bluetti-Konstanten |
| `include/secrets.example.h` | Vorlage für `secrets.h` (WLAN, Logins, API-Schlüssel); `secrets.h` selbst ist nicht im Repository |
| `src/main.cpp` | Startreihenfolge, WLAN, OTA, Watchdog, serielle Befehle |
| `src/weather.cpp` | Sensoren, Mittelwerte, Wettermonster-Upload, Rabenschreck (eigener Task) |
| `src/bluetti.cpp` | BLE, Modbus, Pack-Erkennung, ThingSpeak, Bluetti-Seite (Logik aus Bluetti-v2.0) |
| `src/web.cpp` | Webserver Port 80 und 81, Übersicht, Fernsteuerung, Wetter-API |

## Unterschiede zu den Einzelprojekten

- Ohne WLAN beim Start läuft das Gerät weiter (Bluetti-v2.0 startete neu). Neustart erst, wenn das WLAN
  15 min weg ist.
- Der Wettermonster-Upload läuft in einem eigenen Task und blockiert die Bluetooth-Abfrage nicht.
  Fehlt das WLAN, wird der Upload ausgelassen statt das Gerät neu zu starten.
- Login nur noch für den Rabenschreck; Übersicht, Bluetti-Seite und alle Lese-APIs sind offen.
- Die Startseite `/` ist die neue Übersicht; die frühere Fernsteuerungsseite liegt unter `/fernsteuerung`.
- Serieller Monitor einheitlich mit 115200 Baud (Wetterstation 5.0: 9600).
