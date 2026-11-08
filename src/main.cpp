// Flugplatz-Gateway: Wetterstation 5.0 + Bluetti-Gateway v2.0 auf einem ESP32
//
// Tasks:  loop()          Core 1  BLE-Verbindung + Modbus-Polling der Bluetti, Serial-Befehle
//         WeatherTask     Core 1  Messung alle 30 s, Upload an Wettermonster alle 10 min
//         ThingSpeakTask  Core 1  Bluetti-Werte alle 5 min an ThingSpeak
//         WebServerTask   Core 0  Port 80 (Login) und Port 81 (Wetter oeffentlich)
//         OTATask         Core 0  ArduinoOTA

#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <esp_task_wdt.h>
#include <time.h>
#include "config.h"
#include "secrets.h"
#include "bluetti.h"
#include "weather.h"
#include "web.h"

volatile bool isOtaUpdating = false; // Priorisiert OTA und stoppt alle Störprozesse

static bool otaStarted = false;
static uint32_t wifiLostSince = 0;

static void otaTask(void* pvParameters) {
  while (true) {
    ArduinoOTA.handle();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

static void setupOTA() {
  ArduinoOTA.setHostname(DEVICE_HOSTNAME);
  ArduinoOTA.setPassword(SECRET_OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    isOtaUpdating = true; // Stoppt sofort Modbus, BLE, Uploads und Webserver
    bluettiOnOtaStart();
    Serial.println("\n[OTA] Update empfangen! Hintergrunddienste pausiert.");
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("\n[OTA] Update erfolgreich!");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    Serial.printf("[OTA] Fortschritt: %u%%\r", (total > 0) ? (progress * 100) / total : 0);
  });
  ArduinoOTA.onError([](ota_error_t error) {
    isOtaUpdating = false;
    Serial.printf("\n[OTA] Fehler [%u]\n", error);
  });

  ArduinoOTA.begin();
  xTaskCreatePinnedToCore(otaTask, "OTATask", 4096, NULL, 2, NULL, 0);
  otaStarted = true;
  Serial.println("[OTA] Bereit fuer drahtlose Updates.");
}

// WLAN-Ueberwachung: OTA nachholen, wenn das WLAN erst spaeter kommt;
// Neustart, wenn es zu lange weg ist (AutoReconnect hat dann nicht geholfen).
static void checkWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiLostSince = 0;
    if (!otaStarted) {
      Serial.println("[WiFi] Verbunden, IP-Adresse: " + WiFi.localIP().toString());
      setupOTA();
    }
    return;
  }
  if (wifiLostSince == 0) {
    wifiLostSince = millis();
  } else if (millis() - wifiLostSince > WIFI_LOST_RESTART_MS) {
    Serial.println("[WiFi] Zu lange keine Verbindung. Neustart...");
    ESP.restart();
  }
}

// Serielle Steuerbefehle (wie Wetterstation 5.0)
static void handleSerial() {
  if (Serial.available() <= 0) return;
  char serialchar = Serial.read();

  if (serialchar == 'r') {
    Serial.print("Kalibrierwert: ");
    Serial.println(weatherGetSpeedCal());
  }
  else if (serialchar == 'w') {
    int cal = Serial.parseInt(); // liefert 0 bei Tippfehler oder Zeitueberschreitung
    if (cal < 1 || cal > 500) {
      Serial.printf("Ungueltiger Kalibrierwert %d (erlaubt 1..500), bleibt bei %d\n", cal, weatherGetSpeedCal());
    } else {
      weatherSetSpeedCal(cal);
      Serial.print("Neuer Kalibrierwert: ");
      Serial.println(cal);
    }
  }
  else if (serialchar == 's') {
    int rabenschreck = Serial.parseInt();
    if (rabenschreck == 0) {
      rabenschreckSet(false);
      Serial.println("Rabenschreck aus");
    } else if (rabenschreck == 1) {
      rabenschreckSet(true);
      Serial.println("Rabenschreck an");
    }
  }
  else if (serialchar == 'p') {
    int period = Serial.parseInt();
    weatherSetPeriodicPrint(period == 1);
    Serial.println(period == 1 ? "Werte periodisch senden an" : "Werte periodisch senden aus");
  }
  else if (serialchar == 'f') {
    WeatherSnapshot w = getWeatherSnapshot();
    Serial.printf("Fehler Temperatursensor: %d\n", w.tempFailure);
    Serial.printf("Fehler Luftfeuchtigkeitssensor: %d\n", w.humFailure);
    Serial.printf("Fehler Luftdrucksensor: %d\n", w.presFailure);
    Serial.printf("Wettermonster-Uploads: %lu ok, %lu fehlgeschlagen\n",
                  (unsigned long)w.uploadOk, (unsigned long)w.uploadFail);
  }
}

void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(200);
  Serial.println("\n=== Flugplatz-Gateway startet ===");

  // Task-Watchdog: 30 s fuer loop() und den Wetter-Task
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(NULL);

  // Wetterstation zuerst: setzt den Rabenschreck-Ausgang sofort auf den gespeicherten Zustand
  weatherSetup();

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(DEVICE_HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.begin(SECRET_WIFI_SSID, SECRET_WIFI_PASSWORD);

  Serial.print("WLAN-Verbindung");
  uint32_t wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < WIFI_BOOT_TIMEOUT_MS) {
    delay(500);
    Serial.print(".");
    esp_task_wdt_reset();
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nIP-Adresse: " + WiFi.localIP().toString());
    setupOTA();
  } else {
    Serial.println("\n[WiFi] Timeout - Start ohne WLAN, Messung und Bluetti laufen weiter.");
  }

  // NTP fuer Zeitstempel im Pack-Protokoll (Mitteleuropa mit Sommerzeit)
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");

  webSetup();
  bluettiSetup();
}

void loop() {
  esp_task_wdt_reset();

  checkWiFi();
  handleSerial();
  bluettiLoop();

  delay(50);
}
