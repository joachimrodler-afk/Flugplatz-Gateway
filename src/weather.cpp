// Wetterstation: BME280, Windgeschwindigkeit/-richtung, Batteriespannung, Upload an Wettermonster,
// Rabenschreck. Uebernommen aus Wetterstation-5.0. Messung und Upload laufen jetzt in einem
// eigenen Task, damit die Bluetooth-Abfrage der Bluetti nicht blockiert wird.

#include <WiFi.h>
#include <Wire.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_BME280.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include "config.h"
#include "secrets.h"
#include "weather.h"

static Adafruit_BME280 bme;
static Preferences prefs;

// Gleitende Mittelwerte, geschrieben nur im Wetter-Task, gelesen per Snapshot
static float temperature = 0.0;
static float humidity = 0.0;
static float pressure = 0.0;
static float voltage = 0.0;
static float windSpeed = 0.0;
static const char* windDirection = "N";
static float luminosity = 0.0;
static bool  bme_ok = true;        // Sensor antwortet (fuer die Selbstheilung)
static bool  bmeHasData = false;   // mindestens eine gueltige BME280-Messung erfolgt
static bool  bmeFresh = false;     // letzte Messung lieferte gueltige BME280-Werte
static bool  weatherValid = false;

static int temp_failure = 0;
static int hum_failure = 0;
static int pres_failure = 0;

static uint32_t lastUploadMs = 0;
static bool     uploadedOnce = false;
static uint32_t uploadOk = 0;
static uint32_t uploadFail = 0;
static int      reset_counter = 0;

static volatile int  speed_cal = 100;
static volatile bool periodical_send = false;
static volatile bool rabenschreckOn = false;

static portMUX_TYPE weatherMux = portMUX_INITIALIZER_UNLOCKED;

// Rauschunterdrueckung ueber Multisampling am ADC
static int analogReadAveraged(uint8_t pin, int samples = 16) {
  uint32_t sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(pin);
    delayMicroseconds(50);
  }
  return sum / samples;
}

// BME-Selbstheilung bei Bus-Haengern
static void checkAndRecoverBME() {
  Wire.begin();
  bme_ok = bme.begin(BME280_ADDR, &Wire);
}

static float readVoltage() {
  int voltageValue = analogReadAveraged(voltage_Pin);
  return (float)voltageValue * 3.3f / RES * Volt_DIV;
}

static float readBME_temperature() {
  float temp = 0.0;
  if (bme_ok) {
    temp = bme.readTemperature();
  }
  if (isnan(temp) || !bme_ok) {
    temp_failure++;
    checkAndRecoverBME();
    if (bme_ok) {
      temp = bme.readTemperature();
    }
    if (isnan(temp) || !bme_ok) {
      return NAN; // kein gueltiger Wert
    }
  }
  return temp;
}

static float readBME_humidity() {
  float hum = 0.0;
  if (bme_ok) {
    hum = bme.readHumidity();
  }
  if (isnan(hum) || !bme_ok) {
    hum_failure++;
    checkAndRecoverBME();
    if (bme_ok) {
      hum = bme.readHumidity();
    }
    if (isnan(hum) || !bme_ok) {
      return NAN; // kein gueltiger Wert
    }
  }
  return hum;
}

static float readBME_pressure() {
  float pres = 0.0;
  if (bme_ok) {
    pres = bme.readPressure() / 100.0F;
  }
  if (isnan(pres) || !bme_ok) {
    pres_failure++;
    checkAndRecoverBME();
    if (bme_ok) {
      pres = bme.readPressure() / 100.0F;
    }
    if (isnan(pres) || !bme_ok) {
      return NAN; // kein gueltiger Wert
    }
  }
  return pres;
}

static float readWindspeed() {
  int speedValue = analogReadAveraged(speed_Pin);
  float volt_speed = (float)speedValue * 3.3f / RES;

  if (volt_speed < SPEED_VOLTAGE_OFFSET) {
    return 0.0f;
  }

  float speed = (volt_speed - SPEED_VOLTAGE_OFFSET) / R / SPEED_FACTOR * ((float)speed_cal / 100.0f) * 1000.0f;
  speed = speed * 3.6f;

  return (speed < 0.5f) ? 0.0f : speed;
}

static const char* readWinddirection() {
  int directionValue = analogReadAveraged(direction_Pin);
  float volt = (float)directionValue * 3.3f / RES;

  if (volt >= 0.0 && volt < 0.5) return "S";
  if (volt < 0.8) return "SW";
  if (volt < 1.1) return "W";
  if (volt < 1.3) return "NW";
  if (volt < 1.6) return "N";
  if (volt < 1.8) return "NE";
  if (volt < 2.1) return "E";
  return "SE";
}

// Eine Messung; die erste setzt die Werte direkt, danach gleitender Mittelwert (3:1).
// BME280-Werte fliessen nur ein, wenn alle drei gueltig gelesen wurden.
static void measure() {
  float t = readBME_temperature();
  float h = readBME_humidity();
  float p = readBME_pressure();
  float v = readVoltage();
  float w = readWindspeed();
  const char* d = readWinddirection();
  bool bmeRead = !isnan(t) && !isnan(h) && !isnan(p);

  portENTER_CRITICAL(&weatherMux);
  if (bmeRead) {
    if (!bmeHasData) {
      temperature = t; humidity = h; pressure = p;
      bmeHasData = true;
    } else {
      temperature = (3 * temperature + t) / 4.0;
      humidity = (3 * humidity + h) / 4.0;
      pressure = (3 * pressure + p) / 4.0;
    }
  }
  bmeFresh = bmeRead;
  if (!weatherValid) {
    voltage = v; windSpeed = w;
  } else {
    voltage = (3 * voltage + v) / 4.0;
    windSpeed = (3 * windSpeed + w) / 4.0;
  }
  windDirection = d;
  weatherValid = true;
  portEXIT_CRITICAL(&weatherMux);

  if (periodical_send) {
    WeatherSnapshot s = getWeatherSnapshot();
    Serial.printf("[WETTER] %.1f C, %.1f %%, %.1f hPa, %.2f V, %.1f km/h %s\n",
                  s.temperature, s.humidity, s.pressure, s.voltage, s.windSpeed, s.windDirection);
  }
}

// Upload an Wettermonster. Kein eigener Reconnect: WLAN verbindet sich automatisch neu,
// bei fehlendem WLAN wird dieser Upload ausgelassen.
static bool sendToWettermonster() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WETTER] Kein WLAN - Upload ausgelassen");
    return false;
  }

  WeatherSnapshot s = getWeatherSnapshot();

  WiFiClient uploadClient;
  uploadClient.setTimeout(4); // 4 Sekunden TCP-Timeout

  if (!uploadClient.connect("upload.wettermonster.de", 80)) {
    Serial.println("[WETTER] Verbindung zu upload.wettermonster.de fehlgeschlagen");
    return false;
  }

  // Direktes Streaming des HTTP-GET-Requests schont das Heap-RAM
  uploadClient.print("GET /speichern.php?id=");
  uploadClient.print(SECRET_WETTERMONSTER_ID);
  uploadClient.print("&schluessel=");
  uploadClient.print(SECRET_WETTERMONSTER_KEY);
  // BME280-Werte nur senden, wenn die letzte Messung gueltig war (sonst 0 oder veraltet)
  if (s.bmeOk) {
    uploadClient.print("&temperatur=");
    uploadClient.print(s.temperature, 1);
    uploadClient.print("&luftfeuchtigkeit=");
    uploadClient.print(s.humidity, 1);
    uploadClient.print("&luftdruck=");
    uploadClient.print(s.pressure, 1);
  } else {
    Serial.println("[WETTER] BME280 ohne gueltige Messung - Temperatur/Feuchte/Druck nicht gesendet");
  }
  uploadClient.print("&niederschlag=");
  uploadClient.print(s.voltage, 2); // Gewollt mit Batteriespannung belegt
  uploadClient.print("&windgeschwindigkeit=");
  uploadClient.print(s.windSpeed, 1);
  uploadClient.print("&windrichtung=");
  uploadClient.print(s.windDirection);
  uploadClient.print("&helligkeit=");
  uploadClient.print(luminosity, 1);
  uploadClient.print(" HTTP/1.1\r\n");
  uploadClient.print("Host: upload.wettermonster.de\r\n");
  uploadClient.print("User-Agent: Wettermonster\r\n");
  uploadClient.print("Connection: close\r\n\r\n");

  unsigned long timeout = millis();
  while (uploadClient.available() == 0) {
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(10));
    if (millis() - timeout > 5000) {
      Serial.println("[WETTER] Timeout beim Warten auf Serverantwort!");
      uploadClient.stop();
      return false;
    }
  }

  // Statuszeile pruefen ("HTTP/1.1 200 OK"): nur 2xx gilt als erfolgreich,
  // damit z. B. ein falscher Schluessel (4xx) nicht als Upload gezaehlt wird
  String status = uploadClient.readStringUntil('\n');
  status.trim();
  uploadClient.stop();

  int sp = status.indexOf(' ');
  int code = (status.startsWith("HTTP/") && sp > 0) ? status.substring(sp + 1).toInt() : 0;
  if (code < 200 || code > 299) {
    Serial.printf("[WETTER] Wettermonster-Antwort: \"%s\" - Upload fehlgeschlagen\n", status.c_str());
    return false;
  }

  Serial.println("[WETTER] Daten erfolgreich an Wettermonster gesendet");
  return true;
}

static void upload() {
  if (isOtaUpdating) return;
  bool ok = sendToWettermonster();
  portENTER_CRITICAL(&weatherMux);
  if (ok) { uploadOk++; lastUploadMs = millis(); uploadedOnce = true; }
  else    { uploadFail++; }
  portEXIT_CRITICAL(&weatherMux);

  reset_counter++;
  if (RESTART_INTERVALL > 0 && reset_counter >= RESTART_INTERVALL) {
    Serial.println("[WETTER] Geplanter Neustart via ESP.restart()...");
    ESP.restart();
  }
}

static void weatherTask(void* pvParameters) {
  esp_task_wdt_add(NULL);

  // Initialer Messdurchlauf; Upload, sobald das WLAN steht (max. 20 s warten)
  measure();
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  upload();

  uint32_t lastRead = millis();
  int counter = 0;
  for (;;) {
    esp_task_wdt_reset();
    vTaskDelay(pdMS_TO_TICKS(200));
    if (isOtaUpdating) continue;

    if (millis() - lastRead >= (READ_INTERVALL * 1000UL)) {
      lastRead = millis();
      measure();
      counter++;

      // Sendeintervall an Wettermonster (alle 10 Minuten)
      if (counter >= ((SENT_INTERVALL * 60) / READ_INTERVALL)) {
        counter = 0;
        upload();
      }
    }
  }
}

void weatherSetup() {
  analogReadResolution(12);

  // Gespeicherte Einstellungen aus dem NVS laden (gleicher Namensraum wie Wetterstation 5.0)
  prefs.begin("weather", false);
  speed_cal = prefs.getInt("speed_cal", 100);
  rabenschreckOn = prefs.getInt("raben_stat", 0) == 1;
  Serial.printf("[WETTER] Kalibrierwert: %d, Rabenschreck: %s\n", speed_cal, rabenschreckOn ? "an" : "aus");

  pinMode(RABENSCHRECK_PIN, OUTPUT);
  digitalWrite(RABENSCHRECK_PIN, rabenschreckOn ? HIGH : LOW);

  // BME280 Sensor ueber I2C starten
  Wire.begin();
  if (!bme.begin(BME280_ADDR, &Wire)) {
    bme_ok = false;
    Serial.println("[WETTER] BME280 nicht gefunden, Verkabelung pruefen!");
  }

  xTaskCreatePinnedToCore(weatherTask, "WeatherTask", 6144, NULL, 1, NULL, 1);
}

WeatherSnapshot getWeatherSnapshot() {
  WeatherSnapshot s;
  portENTER_CRITICAL(&weatherMux);
  s.temperature   = temperature;
  s.humidity      = humidity;
  s.pressure      = pressure;
  s.windSpeed     = windSpeed;
  s.windDirection = windDirection;
  s.voltage       = voltage;
  s.bmeOk         = bmeFresh;
  s.valid         = weatherValid;
  s.tempFailure   = temp_failure;
  s.humFailure    = hum_failure;
  s.presFailure   = pres_failure;
  s.lastUploadAgeS = uploadedOnce ? (millis() - lastUploadMs) / 1000 : UINT32_MAX;
  s.uploadOk      = uploadOk;
  s.uploadFail    = uploadFail;
  portEXIT_CRITICAL(&weatherMux);
  return s;
}

int weatherGetSpeedCal() {
  return speed_cal;
}

void weatherSetSpeedCal(int cal) {
  speed_cal = cal;
  prefs.putInt("speed_cal", cal);
}

void weatherSetPeriodicPrint(bool on) {
  periodical_send = on;
}

bool rabenschreckGet() {
  return rabenschreckOn;
}

void rabenschreckSet(bool on) {
  rabenschreckOn = on;
  prefs.putInt("raben_stat", on ? 1 : 0);
  digitalWrite(RABENSCHRECK_PIN, on ? HIGH : LOW);
  Serial.printf("GPIO%d: %s\n", RABENSCHRECK_PIN, on ? "ON" : "OFF");
}
