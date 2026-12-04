#pragma once
// Vorlage fuer die Zugangsdaten.
// Kopieren nach include/secrets.h und dort die echten Werte eintragen.
// secrets.h steht in .gitignore und landet nicht im Repository.

// WLAN
#define SECRET_WIFI_SSID          "MGI-Router"
#define SECRET_WIFI_PASSWORD      "wlan-passwort"

// Login fuer die Webseite auf Port 80 (Rabenschreck, Bluetti, Uebersicht)
#define SECRET_HTTP_USER          "admin"
#define SECRET_HTTP_PASS          "web-passwort"

// OTA-Update (muss zu --auth in platformio.ini passen)
#define SECRET_OTA_PASSWORD       "ota-passwort"

// Wettermonster (upload.wettermonster.de)
#define SECRET_WETTERMONSTER_ID   "1234567"
#define SECRET_WETTERMONSTER_KEY  "schluessel"

// ThingSpeak (Bluetti-Werte)
#define SECRET_THINGSPEAK_API_KEY "API-KEY"

// Bluetooth-Adresse der Bluetti AC200MAX
#define SECRET_BLUETTI_MAC        "04:7F:0E:AD:81:13"
