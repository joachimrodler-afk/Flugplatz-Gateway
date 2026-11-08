#pragma once
#include <Arduino.h>

// Momentaufnahme der Wetterwerte (gleitende Mittelwerte) fuer Webseite und Serial
struct WeatherSnapshot {
  float temperature;
  float humidity;
  float pressure;
  float windSpeed;          // km/h
  const char* windDirection;
  float voltage;            // Batteriespannung
  bool  bmeOk;              // letzte Messung lieferte gueltige BME280-Werte
  bool  valid;              // erste Messung erfolgt
  int   tempFailure;
  int   humFailure;
  int   presFailure;
  uint32_t lastUploadAgeS;  // Sekunden seit letztem erfolgreichen Upload (UINT32_MAX = noch keiner)
  uint32_t uploadOk;
  uint32_t uploadFail;
};

void weatherSetup();        // NVS laden, Pins, BME280, Wetter-Task starten
WeatherSnapshot getWeatherSnapshot();

// Kalibrierung Windgeschwindigkeit (in % , 100 = unveraendert), im NVS gespeichert
int  weatherGetSpeedCal();
void weatherSetSpeedCal(int cal);

// Werte bei jeder Messung auf Serial ausgeben (Serial-Befehl 'p')
void weatherSetPeriodicPrint(bool on);

// Rabenschreck an GPIO 14, Zustand im NVS gespeichert
bool rabenschreckGet();
void rabenschreckSet(bool on);
