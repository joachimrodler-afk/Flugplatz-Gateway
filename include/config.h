#pragma once
#include <Arduino.h>

// ======================== ALLGEMEIN ========================
#define DEVICE_HOSTNAME       "flugplatz-gateway"   // WLAN-, mDNS- und OTA-Name
#define SERIAL_BAUD           115200
#define WDT_TIMEOUT_S         30       // Task-Watchdog (loop + Wetter-Task)
#define WIFI_BOOT_TIMEOUT_MS  15000    // Warten auf WLAN beim Start, danach offline weiter
#define WIFI_LOST_RESTART_MS  (15UL * 60UL * 1000UL) // WLAN so lange weg -> Neustart

// ======================== WETTERSTATION ========================
#define READ_INTERVALL        30       // Sekunden zwischen zwei Messungen
#define SENT_INTERVALL        10       // Minuten zwischen zwei Uploads an Wettermonster
#define RESTART_INTERVALL     1000     // Anzahl Uploads bis zum geplanten Neustart (~7 Tage), 0 = nie

// Pin-Definitionen & ADC-Parameter (nur ADC1-Pins: funktionieren auch bei aktivem WLAN)
#define speed_Pin             34
#define direction_Pin         35
#define voltage_Pin           36
#define RABENSCHRECK_PIN      14
#define BME280_ADDR           0x76
#define RES                   4095
#define R                     120
#define Volt_DIV              5.4      // Spannungsteilerfaktor
#define SPEED_VOLTAGE_OFFSET  0.4      // Spannungs-Offset (V)
#define SPEED_FACTOR          0.67     // 20mA : 30m/s = 0.67

// Weiterleitungen der Fernsteuerungsseite
#define URL_FERTIG            "http://mgi-ism.ddns.net:80"
#define URL_INTERN            "https://www.mgi-ismaning.de/intern"

// ======================== BLUETTI ========================
const uint32_t THINGSPEAK_INTERVAL    = 300000; // Alle 5 Minuten senden
const bool     ENABLE_DUMMY_MODE      = false;  // Produktivmodus: reale Werte der Bluetti
const uint32_t POLL_INTERVAL_MS       = 3000;   // Modbus-Abfrage alle 3 Sekunden
const uint32_t BLE_RECONNECT_INTERVAL = 5000;   // Pause zwischen Reconnect-Versuchen
const uint32_t DATA_TIMEOUT_MS        = 25000;  // Watchdog (verbunden, aber keine neuen Daten)
const uint32_t FIRST_DATA_TIMEOUT_MS  = 30000;  // Verbunden, aber noch gar keine Daten empfangen
const float    TOTAL_CAPACITY_WH      = 8192.0; // AC200MAX 2.048 Wh + 2x B300 je 3.072 Wh

// ======================== WEB ========================
#define WEB_PORT              80       // Uebersicht, Bluetti offen; Rabenschreck mit Login
#define WEATHER_PUBLIC_PORT   81       // oeffentliche Wetter-Tabelle (ohne Login, wie Wetterstation 5.0)
const bool ENABLE_AUTH = true;         // Login fuer den Rabenschreck (Fernsteuerung + Schalten)

// Wird beim OTA-Start gesetzt: stoppt BLE, Modbus, Uploads und Webserver
extern volatile bool isOtaUpdating;
