// Bluetti AC200MAX Gateway: BLE-Verbindung, Modbus-Abfrage, ThingSpeak, Diagnose-Webseiten.
// Uebernommen aus Bluetti-v2.0 (Stand 22.10.2026), Logik unveraendert.

#include <WiFi.h>
#include <NimBLEDevice.h>
#include <HTTPClient.h>
#include <atomic>
#include <time.h>
#include "config.h"
#include "secrets.h"
#include "bluetti.h"
#include "web.h"

const char* BLUETTI_MAC = SECRET_BLUETTI_MAC;

static NimBLEUUID serviceUUID("0000ff00-0000-1000-8000-00805f9b34fb");
static NimBLEUUID charWriteUUID("0000ff02-0000-1000-8000-00805f9b34fb");
static NimBLEUUID charNotifyUUID("0000ff01-0000-1000-8000-00805f9b34fb");

NimBLEClient* pClient = nullptr;
NimBLERemoteCharacteristic* pRemoteWrite = nullptr;
NimBLERemoteCharacteristic* pRemoteNotify = nullptr;

volatile bool bleConnected   = false;

// Wird true gesetzt, sobald eine Modbus-Anfrage gesendet wurde. Eine eintreffende
// Notification wird erst dann als Antwort akzeptiert (siehe notifyCallback).
volatile bool awaitingResponse = false;

uint32_t lastPollTime        = 0;
uint32_t lastBleAttempt      = 0;
volatile unsigned long lastUpdate = 0;   // volatile: BLE-Task schreibt, Loop/HTTP liest (Fix: sichtbar)
volatile unsigned long connectedSince = 0; // Zeitpunkt des Verbindungsaufbaus (für "verbunden aber taub")

SemaphoreHandle_t rxMutex    = nullptr; // Schützt rxBuffer/rxIndex (Loop-Task vs. BLE-Task)

// Telemetriewerte als std::atomic: werden im BLE-Task geschrieben und in
// Loop-/HTTP-/ThingSpeak-Task gelesen. Atomar = keine Races, kein volatile-no-op.
std::atomic<int>  socPercent{0};
std::atomic<int>  solarInputW{0};
std::atomic<int>  gridInputW{0};
std::atomic<int>  acOutputW{0};
std::atomic<int>  dcOutputW{0};

// Akku-Erkennung (Pack-Block Reg 91..99 laut bluetti_mqtt/ac200m.py):
//   Reg 91 (0x005B) = pack_num_max          -> Anzahl Packs (intern + B300)
//   Reg 96 (0x0060) = pack_num              -> aktuell gemeldeter Pack
//   Reg 99 (0x0063) = pack_battery_percent  -> SoC des Packs aus Reg 96
std::atomic<int>  packCount{0};
std::atomic<int>  packSelected{0};
std::atomic<bool> packInternalConnected{true};
std::atomic<bool> packB300_1Connected{false};
std::atomic<bool> packB300_2Connected{false};

// SoC je Pack (Reg 99). Fuer Pack 2/3 wird die Pack-Auswahl ueber das
// schreibbare Reg 3006 (pack_num) umgeschaltet; uebernommen wird ein Wert nur,
// wenn Reg 96 den angefragten Pack (requestedPack) meldet.
std::atomic<int> pack1Soc{0}; // Interner Akku
std::atomic<int> pack2Soc{0}; // B300 #1
std::atomic<int> pack3Soc{0}; // B300 #2
std::atomic<int> requestedPack{1};

// Pack-Protokoll: jede SoC-Aenderung eines Packs als Ereignis im Ringpuffer,
// damit sichtbar wird, in welcher Reihenfolge die Bluetti die Packs laedt/entlaedt.
// Nur lesend - es wird nichts an die Bluetti geschrieben.
struct PackEvent {
  uint32_t uptimeS;   // Sekunden seit Start
  uint32_t epoch;     // Unix-Zeit (0 = NTP noch nicht synchron)
  uint8_t  pack;      // 1..3
  int8_t   fromSoc;
  int8_t   toSoc;
  int16_t  netPowerW; // Eingang - Ausgang zum Zeitpunkt der Aenderung
};
const int PACK_LOG_SIZE = 128;
PackEvent gPackLog[PACK_LOG_SIZE];
int gPackLogHead = 0;   // naechster Schreibplatz
int gPackLogCount = 0;
int gPackLastSoc[4] = {-1, -1, -1, -1}; // zuletzt protokollierter SoC je Pack
portMUX_TYPE gPackLogMux = portMUX_INITIALIZER_UNLOCKED;

// Einzige Register-Adresse, die das Gateway beschreiben darf (pack_num).
// Direkt daneben liegen 3007/3008 = AC/DC-Ausgang an/aus -> NICHT erweitern!
const uint16_t REG_PACK_SELECT = 3006;

enum PollState { POLL_TELEMETRY, POLL_SWITCH, POLL_PACK_SELECT, POLL_TELEMETRY_2, POLL_PACKS };
PollState currentPoll = POLL_TELEMETRY;

// Schaltzustand der Ausgänge (echte On/Off-Register laut bluetti_mqtt/ac200m.py):
//   Reg 48 (0x0030) = ac_output_on  (0 = aus, !=0 = an)
//   Reg 49 (0x0031) = dc_output_on  (0 = aus, !=0 = an)
// ACHTUNG Reihenfolge: AC zuerst, dann DC! Liegt knapp außerhalb des
// Telemetrie-Blocks (Reg 11..45), daher eigene Abfrage.
std::atomic<bool> dcOutputOn{false};
std::atomic<bool> acOutputOn{false};

// Diagnose der Switch-Register-Antwort (Reg 48/49): Rohwerte + Metadaten,
// damit man im Web (/api/switch) sieht, was die Bluetti wirklich liefert.
std::atomic<uint16_t> gSwitchRawAC{0xFFFF};
std::atomic<uint16_t> gSwitchRawDC{0xFFFF};
std::atomic<int>      gSwitchLastByteCount{-1};
std::atomic<uint32_t> gSwitchAnswerCount{0};

uint8_t rxBuffer[128];
size_t rxIndex = 0;

// Roh-Register der letzten Telemetrie-Antwort (35 Register ab 0x000B).
// Nur zur Diagnose: hilft, den echten AC/DC-Betriebszustand zu finden.
uint16_t gRawRegs[35];
volatile bool gRawValid = false;

// Langzeit-Statistik pro Register: welche Werte wurden beobachtet?
// Damit laesst sich ohne Vor-Ort-Sein ein Statusregister (0/1-Muster) finden.
struct RegStat {
  uint16_t minVal;
  uint16_t maxVal;
  uint16_t lastVal;
  uint32_t changes;       // wie oft sich der Wert geaendert hat
  uint8_t  distinctVals;  // grobe Anzahl unterschiedlicher Werte (max 15)
  uint16_t seen[16];      // bis zu 16 unterschiedliche Werte
};
RegStat gRegStat[35];
volatile bool gRegStatInit = false;

// Schuetzt gRawRegs/gRegStat: geschrieben im BLE-Task, gelesen im Webserver-Task
portMUX_TYPE gRegMux = portMUX_INITIALIZER_UNLOCKED;

void updateRegStats() {
  for (int r = 0; r < 35; r++) {
    uint16_t v = gRawRegs[r];
    RegStat& s = gRegStat[r];
    if (!gRegStatInit) {
      s.minVal = s.maxVal = s.lastVal = v;
      s.changes = 0;
      s.distinctVals = 1;
      for (int i = 0; i < 16; i++) s.seen[i] = 0xFFFF;
      s.seen[0] = v;
      continue;
    }
    if (v != s.lastVal) {
      s.changes++;
      s.lastVal = v;
      // neuen Wert ggf. in seen[] aufnehmen
      bool found = false;
      for (int i = 0; i < s.distinctVals; i++) {
        if (s.seen[i] == v) { found = true; break; }
      }
      if (!found && s.distinctVals < 16) {
        s.seen[s.distinctVals++] = v;
      }
    }
    if (v < s.minVal) s.minVal = v;
    if (v > s.maxVal) s.maxVal = v;
  }
  gRegStatInit = true;
}

// Modbus RTU CRC-16
uint16_t calculateModbusCRC(const uint8_t* buf, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t pos = 0; pos < len; pos++) {
    crc ^= (uint16_t)buf[pos];
    for (int i = 8; i != 0; i--) {
      if ((crc & 0x0001) != 0) {
        crc >>= 1;
        crc ^= 0xA001;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc;
}

void sendModbusRead(uint16_t startReg, uint16_t regCount) {
  // Lokale Kopie: pRemoteWrite kann im BLE-Task (onDisconnect) jederzeit nullptr
  // werden. Ohne Kopie droht eine Nullpointer-Dereference zwischen Check und Aufruf.
  NimBLERemoteCharacteristic* w = pRemoteWrite;
  if (!bleConnected || w == nullptr || isOtaUpdating) return;

  uint8_t packet[8];
  packet[0] = 0x01;
  packet[1] = 0x03;
  packet[2] = (startReg >> 8) & 0xFF;
  packet[3] = startReg & 0xFF;
  packet[4] = (regCount >> 8) & 0xFF;
  packet[5] = regCount & 0xFF;

  uint16_t crc = calculateModbusCRC(packet, 6);
  packet[6] = crc & 0xFF;
  packet[7] = (crc >> 8) & 0xFF;

  // Buffer leeren *und* Anfrage als "erwartet" markieren, bevor gesendet wird,
  // damit eine verspätete Antwort des vorherigen Polls verworfen wird.
  if (xSemaphoreTake(rxMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    rxIndex = 0;
    awaitingResponse = true;
    xSemaphoreGive(rxMutex);
  }

  w->writeValue(packet, sizeof(packet), false);
}

// Waehlt den Pack, dessen Daten die Bluetti in Reg 96..99 meldet
// (Modbus 0x06 Write Single Register auf Reg 3006). Bewusst kein generischer
// Schreibbefehl: Adresse fest, Wert auf 1..3 begrenzt.
void sendPackSelect(uint16_t pack) {
  NimBLERemoteCharacteristic* w = pRemoteWrite;
  if (!bleConnected || w == nullptr || isOtaUpdating) return;
  if (pack < 1 || pack > 3) return;

  uint8_t packet[8];
  packet[0] = 0x01;
  packet[1] = 0x06;
  packet[2] = (REG_PACK_SELECT >> 8) & 0xFF;
  packet[3] = REG_PACK_SELECT & 0xFF;
  packet[4] = (pack >> 8) & 0xFF;
  packet[5] = pack & 0xFF;

  uint16_t crc = calculateModbusCRC(packet, 6);
  packet[6] = crc & 0xFF;
  packet[7] = (crc >> 8) & 0xFF;

  if (xSemaphoreTake(rxMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    rxIndex = 0;
    awaitingResponse = true;
    xSemaphoreGive(rxMutex);
  }

  w->writeValue(packet, sizeof(packet), false);
}

TelemetrySnapshot getTelemetrySnapshot() {
  TelemetrySnapshot s;
  s.socPercent   = socPercent.load();
  s.solarInputW  = solarInputW.load();
  s.gridInputW   = gridInputW.load();
  s.acOutputW    = acOutputW.load();
  s.dcOutputW    = dcOutputW.load();
  s.netPowerW    = (s.solarInputW + s.gridInputW) - (s.acOutputW + s.dcOutputW);
  s.dcState      = dcOutputOn.load();   // Schaltzustand aus On/Off-Register
  s.acState      = acOutputOn.load();   // Schaltzustand aus On/Off-Register
  s.dcPowerFlowing = s.dcOutputW > 0;
  s.acPowerFlowing = s.acOutputW > 0;
  s.packCount    = packCount.load();
  s.packSelected = packSelected.load();
  s.packInternalConnected = packInternalConnected.load();
  s.packB300_1Connected   = packB300_1Connected.load();
  s.packB300_2Connected   = packB300_2Connected.load();
  s.pack1Soc     = pack1Soc.load();
  s.pack2Soc     = pack2Soc.load();
  s.pack3Soc     = pack3Soc.load();
  s.bleConnected = bleConnected;
  return s;
}

void sendToThingSpeak() {
  if (WiFi.status() != WL_CONNECTED || isOtaUpdating) return;
  if (!ENABLE_DUMMY_MODE && (!bleConnected || lastUpdate == 0)) return;

  TelemetrySnapshot t = getTelemetrySnapshot(); // konsistenter Snapshot

  HTTPClient http;
  http.setTimeout(5000); // 5 Sekunden Timeout, verhindert Hänger

  String url = "http://api.thingspeak.com/update?api_key=" + String(SECRET_THINGSPEAK_API_KEY);
  url += "&field1=" + String(t.socPercent);
  url += "&field2=" + String(t.solarInputW);
  url += "&field3=" + String(t.gridInputW);
  url += "&field4=" + String(t.acOutputW);
  url += "&field5=" + String(t.dcOutputW);
  url += "&field6=" + String(t.pack1Soc);   // Pack 1 Basis (%)
  url += "&field7=" + String(t.pack2Soc);   // Pack 2 B300 #1 (%)
  url += "&field8=" + String(t.pack3Soc);   // Pack 3 B300 #2 (%)

  if (http.begin(url)) {
    int httpCode = http.GET();
    if (httpCode > 0) {
      Serial.printf("[ThingSpeak] Gesendet! Code: %d (Netto: %d W)\n", httpCode, t.netPowerW);
    } else {
      Serial.printf("[ThingSpeak] Fehler: %s\n", http.errorToString(httpCode).c_str());
    }
    http.end();
  }
}

class MyClientCallback : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient* pclient) override {
    bleConnected = true;
    Serial.println("[NimBLE] Physisch verbunden!");
  }

  void onDisconnect(NimBLEClient* pclient) override {
    bleConnected = false;
    pRemoteWrite = nullptr;
    pRemoteNotify = nullptr;
    connectedSince = 0;
    lastUpdate = 0;
    Serial.println("[NimBLE] Verbindung getrennt!");
  }
};

// Traegt eine SoC-Aenderung ins Pack-Protokoll ein (erster Wert je Pack nur als Basis).
void logPackSoc(int pack, int soc) {
  if (pack < 1 || pack > 3) return;
  int prev = gPackLastSoc[pack];
  gPackLastSoc[pack] = soc;
  if (prev < 0 || prev == soc) return;

  time_t now = time(nullptr);
  PackEvent e;
  e.uptimeS   = millis() / 1000;
  e.epoch     = (now > 1700000000) ? (uint32_t)now : 0;
  e.pack      = pack;
  e.fromSoc   = prev;
  e.toSoc     = soc;
  e.netPowerW = solarInputW.load() + gridInputW.load() - acOutputW.load() - dcOutputW.load();

  portENTER_CRITICAL(&gPackLogMux);
  gPackLog[gPackLogHead] = e;
  gPackLogHead = (gPackLogHead + 1) % PACK_LOG_SIZE;
  if (gPackLogCount < PACK_LOG_SIZE) gPackLogCount++;
  portEXIT_CRITICAL(&gPackLogMux);

  Serial.printf("[TREND] Pack %d: %d%% -> %d%% (%s, Netto %d W)\n",
                pack, prev, soc, soc > prev ? "laedt" : "entlaedt", e.netPowerW);
}

void notifyCallback(NimBLERemoteCharacteristic* pChar, uint8_t* pData, size_t length, bool isNotify) {
  if (isOtaUpdating) return;
  if (xSemaphoreTake(rxMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;

  // Nur Antworten akzeptieren, wenn eine Anfrage aussteht (verwirft verspätete Pakete).
  // rxIndex wurde bereits in sendModbusRead() auf 0 gesetzt.
  if (!awaitingResponse) {
    xSemaphoreGive(rxMutex);
    return;
  }

  // Antwort auf sendPackSelect(): Echo der 8-Byte-Anfrage (Funktion 0x06)
  if (rxIndex == 0 && length >= 8 && pData[0] == 0x01 && pData[1] == 0x06) {
    uint16_t crcCalc = calculateModbusCRC(pData, 6);
    uint16_t crcRecv = pData[6] | (pData[7] << 8);
    uint16_t reg = (pData[2] << 8) | pData[3];
    uint16_t val = (pData[4] << 8) | pData[5];
    Serial.printf("[WRITE] Reg %u = %u %s\n", reg, val,
                  crcCalc == crcRecv ? "bestaetigt" : "(CRC-Fehler)");
    awaitingResponse = false;
    xSemaphoreGive(rxMutex);
    return;
  }

  // Modbus-Exception (Funktionscode | 0x80), z. B. Schreiben abgelehnt
  if (rxIndex == 0 && length >= 5 && pData[0] == 0x01 && (pData[1] & 0x80)) {
    Serial.printf("[MODBUS] Exception: Funktion 0x%02X, Code %u\n", pData[1] & 0x7F, pData[2]);
    awaitingResponse = false;
    xSemaphoreGive(rxMutex);
    return;
  }

  if (length >= 3 && pData[0] == 0x01 && pData[1] == 0x03) {
    rxIndex = 0;
  }

  if (rxIndex + length <= sizeof(rxBuffer)) {
    memcpy(&rxBuffer[rxIndex], pData, length);
    rxIndex += length;
  } else {
    rxIndex = 0; // Overflow: Buffer zurücksetzen
    xSemaphoreGive(rxMutex);
    return;
  }

  if (rxIndex >= 5) {
    uint8_t byteCount = rxBuffer[2];

    // Guard gegen korrupten byteCount / Buffer-Overread (Fix #2)
    if (byteCount > sizeof(rxBuffer) - 5) {
      rxIndex = 0;
      xSemaphoreGive(rxMutex);
      return;
    }

    size_t expectedLen = 3 + byteCount + 2;

    if (rxIndex >= expectedLen) {
      uint16_t crcCalc = calculateModbusCRC(rxBuffer, expectedLen - 2);
      uint16_t crcRecv = rxBuffer[expectedLen - 2] | (rxBuffer[expectedLen - 1] << 8);

      if (crcCalc == crcRecv) {
        lastUpdate = millis();

        // Block 1: Haupttelemetrie - exakt 35 Register (70 Datenbytes) ab 0x000B.
        // Exakter Check statt >=, damit verschobene/korrupte Pakete nicht still
        // falsche Werte in die Telemetrie schreiben.
        if (byteCount == 70) {
          // Alle 35 Register roh fuer die Diagnose mitschneiden
          portENTER_CRITICAL(&gRegMux);
          for (int r = 0; r < 35; r++) {
            gRawRegs[r] = (rxBuffer[3 + r * 2] << 8) | rxBuffer[3 + r * 2 + 1];
          }
          gRawValid = true;
          updateRegStats();   // Langzeit-Beobachtung fuer Register-Analyse
          portEXIT_CRITICAL(&gRegMux);

          // Register-Offset relativ zu 0x000B: offset = register - 0x000B
          // (B300-Erkennung erfolgt ueber den Pack-Block Reg 91..99, siehe unten)

          // Reg 36 = DC_INPUT_POWER  (Solar/PV)
          int pSolar = (rxBuffer[3 + 25 * 2] << 8) | rxBuffer[3 + 25 * 2 + 1];
          // Reg 37 = AC_INPUT_POWER  (Netz)
          int pGrid  = (rxBuffer[3 + 26 * 2] << 8) | rxBuffer[3 + 26 * 2 + 1];
          // Reg 38 = AC_OUTPUT_POWER (230V-Last)
          int pAc    = (rxBuffer[3 + 27 * 2] << 8) | rxBuffer[3 + 27 * 2 + 1];
          // Reg 39 = DC_OUTPUT_POWER (12V-Last)
          int pDc    = (rxBuffer[3 + 28 * 2] << 8) | rxBuffer[3 + 28 * 2 + 1];
          // Reg 43 = BATTERY_SOC
          int pSoc   = (rxBuffer[3 + 32 * 2] << 8) | rxBuffer[3 + 32 * 2 + 1];

          solarInputW = pSolar;
          gridInputW  = pGrid;
          acOutputW   = pAc;
          dcOutputW   = pDc;
          socPercent  = pSoc;

          // WICHTIG: Der AC/DC-Schaltzustand wird NICHT aus der Leistung
          // abgeleitet. Der echte Zustand kommt aus den dedizierten On/Off-
          // Registern 48 (AC) / 49 (DC) -> siehe POLL_SWITCH unten.

          // --- Diagnose: alle 35 Register roh ausgeben (Reg 0x000B..0x002D) ---
          // Nutzung: DC-/AC-Ausgang an/aus schalten und im Serial-Log beobachten,
          // welches Register seinen Wert aendert -> das ist das echte Status-Bit.
          Serial.print("[RAW] ");
          for (int r = 0; r < 35; r++) {
            Serial.printf("R%d=%u ", 0x0B + r, gRawRegs[r]);
          }
          Serial.println();
        }
        // Block 2: Schaltzustand der Ausgänge (2 Register ab 0x0030)
        //   Reg 0x0030 (48) = ac_output_on, Reg 0x0031 (49) = dc_output_on
        // byteCount == 4 (2 Register * 2 Bytes).
        else if (byteCount == 4) {
          uint16_t acOn = (rxBuffer[3] << 8) | rxBuffer[4];  // Reg 48 = AC
          uint16_t dcOn = (rxBuffer[5] << 8) | rxBuffer[6];  // Reg 49 = DC
          dcOutputOn = (dcOn != 0);
          acOutputOn = (acOn != 0);
          gSwitchRawAC = acOn;
          gSwitchRawDC = dcOn;
          gSwitchLastByteCount = byteCount;
          gSwitchAnswerCount = gSwitchAnswerCount.load() + 1;
          Serial.printf("[SWITCH] AC_output_on(48)=%u  DC_output_on(49)=%u\n", acOn, dcOn);
        }
        // Block 3: Pack-Block, 9 Register ab 0x005B (Reg 91..99), byteCount == 18.
        // Offset relativ zu 0x005B: 0 = Reg 91, 5 = Reg 96, 8 = Reg 99.
        else if (byteCount == 18) {
          int numMax   = (rxBuffer[3 + 0 * 2] << 8) | rxBuffer[3 + 0 * 2 + 1]; // Reg 91
          int selected = (rxBuffer[3 + 5 * 2] << 8) | rxBuffer[3 + 5 * 2 + 1]; // Reg 96
          int packSoc  = (rxBuffer[3 + 8 * 2] << 8) | rxBuffer[3 + 8 * 2 + 1]; // Reg 99

          packCount    = numMax;
          packSelected = selected;
          packInternalConnected = true;
          packB300_1Connected   = numMax >= 2;
          packB300_2Connected   = numMax >= 3;

          // Reg 99 gehoert zum in Reg 96 gewaehlten Pack -> nur uebernehmen,
          // wenn das genau der angefragte Pack ist (und der Wert plausibel).
          bool accepted = (selected == requestedPack.load()) && packSoc >= 0 && packSoc <= 100;
          if (accepted) {
            if      (selected == 1) pack1Soc = packSoc;
            else if (selected == 2) pack2Soc = packSoc;
            else if (selected == 3) pack3Soc = packSoc;
            logPackSoc(selected, packSoc);
          }
          Serial.printf("[PACK] pack_num_max(91)=%d  pack_num(96)=%d  SoC(99)=%d  angefragt=%d %s\n",
                        numMax, selected, packSoc, requestedPack.load(),
                        accepted ? "-> uebernommen" : "-> verworfen");
        }

        awaitingResponse = false; // Antwort verarbeitet
      }
      rxIndex = 0;
    }
  }

  xSemaphoreGive(rxMutex);
}

bool connectToBluetti() {
  if (ENABLE_DUMMY_MODE || isOtaUpdating) return false;

  Serial.printf("[NimBLE] Verbinde mit %s ...\n", BLUETTI_MAC);

  if (pClient == nullptr) {
    pClient = NimBLEDevice::createClient();
    static MyClientCallback clientCB; // Statisch: kein Memory Leak bei Reconnects (Fix #7)
    pClient->setClientCallbacks(&clientCB, false);
    pClient->setConnectTimeout(5);
    pClient->setConnectionParams(12, 12, 0, 150);
  }

  if (pClient->isConnected()) {
    pClient->disconnect();
    delay(100);
  }

  NimBLEAddress targetAddr(BLUETTI_MAC, BLE_ADDR_PUBLIC);
  if (!pClient->connect(targetAddr)) {
    Serial.println("[NimBLE] Nicht erreichbar.");
    return false;
  }

  NimBLERemoteService* pRemoteService = pClient->getService(serviceUUID);
  if (pRemoteService == nullptr) {
    pClient->disconnect();
    return false;
  }

  pRemoteWrite  = pRemoteService->getCharacteristic(charWriteUUID);
  pRemoteNotify = pRemoteService->getCharacteristic(charNotifyUUID);

  if (pRemoteWrite == nullptr || pRemoteNotify == nullptr) {
    std::vector<NimBLERemoteCharacteristic*>* pChars = pRemoteService->getCharacteristics(true);
    for (auto* chr : *pChars) {
      if (chr->canNotify() || chr->canIndicate()) pRemoteNotify = chr;
      if (chr->canWrite() || chr->canWriteNoResponse()) pRemoteWrite = chr;
    }
  }

  if (pRemoteWrite == nullptr || pRemoteNotify == nullptr) {
    pClient->disconnect();
    return false;
  }

  if (pRemoteNotify->canNotify()) {
    if (!pRemoteNotify->subscribe(true, notifyCallback)) {
      pClient->disconnect();
      return false;
    }
  }

  connectedSince = millis();
  delay(200);
  return true;
}

void handleBluettiPage() {
  if (isOtaUpdating) return; // Bluetti-Seiten nur lesend: ohne Login

  // Alle Werte werden client-seitig per /api/status aktualisiert (siehe JS unten).
  // Das HTML wird gestreamt (sendContent) statt in einem riesigen String gepuffert.
  // Das reduziert Heap-Spitzen und Fragmentierung deutlich.
  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "text/html", "");

  webServer.sendContent("<!DOCTYPE html><html lang='de'><head><meta charset='UTF-8'>");
  webServer.sendContent("<meta name='viewport' content='width=device-width, initial-scale=1'>");
  webServer.sendContent("<title>Bluetti AC200MAX</title>");
  webServer.sendContent("<style>");
  webServer.sendContent(":root{--bg:#0d1117;--card:#161b22;--card2:#1c2530;--line:#2a3542;--txt:#e6edf3;--muted:#8b96a5;--green:#3fb950;--red:#f85149;--orange:#d29922;--blue:#58a6ff;--cyan:#39d0d8;--purple:#bc8cff;}");
  webServer.sendContent("*{box-sizing:border-box;}");
  webServer.sendContent("body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:radial-gradient(1200px 600px at 50% -10%,#18222e 0%,var(--bg) 55%);color:var(--txt);margin:0;padding:22px 16px 40px;min-height:100vh;}");
  webServer.sendContent(".container{max-width:760px;margin:0 auto;}");
  webServer.sendContent("header{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:22px;flex-wrap:wrap;}");
  webServer.sendContent(".title{display:flex;align-items:center;gap:12px;}");
  webServer.sendContent(".logo{width:42px;height:42px;border-radius:11px;background:linear-gradient(135deg,var(--green),var(--cyan));display:flex;align-items:center;justify-content:center;font-size:22px;box-shadow:0 6px 20px rgba(63,185,80,.35);}");
  webServer.sendContent("h1{font-size:1.35em;margin:0;letter-spacing:.3px;}");
  webServer.sendContent(".sub{color:var(--muted);font-size:.78em;margin-top:2px;}");
  webServer.sendContent(".pill{display:inline-flex;align-items:center;gap:7px;padding:7px 14px;border-radius:999px;font-size:.78em;font-weight:600;background:var(--card2);border:1px solid var(--line);}");
  webServer.sendContent(".dot{width:9px;height:9px;border-radius:50%;background:var(--red);box-shadow:0 0 8px var(--red);}");
  webServer.sendContent(".dot.on{background:var(--green);box-shadow:0 0 8px var(--green);animation:pulse 1.8s infinite;}");
  webServer.sendContent("@keyframes pulse{0%,100%{opacity:1;}50%{opacity:.35;}}");
  webServer.sendContent(".section-title{text-align:left;margin:26px 0 12px 2px;color:var(--muted);font-size:.76em;text-transform:uppercase;letter-spacing:1.4px;font-weight:700;}");
  webServer.sendContent(".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:14px;}");
  webServer.sendContent(".card{position:relative;background:linear-gradient(180deg,var(--card2),var(--card));border:1px solid var(--line);border-radius:16px;padding:18px 16px;overflow:hidden;transition:transform .15s ease,border-color .15s ease;}");
  webServer.sendContent(".card:hover{transform:translateY(-2px);border-color:#3a4756;}");
  webServer.sendContent(".card::before{content:'';position:absolute;left:0;top:0;bottom:0;width:4px;background:var(--accent,#2a3542);}");
  webServer.sendContent(".label{color:var(--muted);font-size:.72em;text-transform:uppercase;letter-spacing:.6px;margin-bottom:10px;font-weight:600;}");
  webServer.sendContent(".val{font-size:2.05em;font-weight:800;line-height:1;letter-spacing:-.5px;}");
  webServer.sendContent(".unit{font-size:.42em;color:var(--muted);margin-left:3px;font-weight:600;}");
  webServer.sendContent(".val.small{font-size:1.5em;}");
  webServer.sendContent(".gauge-card{display:flex;flex-direction:column;align-items:center;justify-content:center;}");
  webServer.sendContent(".gauge{position:relative;width:118px;height:118px;margin:2px auto;}");
  webServer.sendContent(".gauge svg{transform:rotate(-90deg);}");
  webServer.sendContent(".gauge .track{stroke:#243040;}");
  webServer.sendContent(".gauge .bar{stroke:url(#grad);stroke-linecap:round;transition:stroke-dashoffset .7s ease;}");
  webServer.sendContent(".gauge .pct{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;flex-direction:column;}");
  webServer.sendContent(".gauge .pct b{font-size:1.7em;font-weight:800;}");
  webServer.sendContent(".gauge .pct span{font-size:.6em;color:var(--muted);}");
  webServer.sendContent(".flowbar{height:8px;border-radius:6px;background:#243040;overflow:hidden;margin-top:12px;}");
  webServer.sendContent(".flowbar i{display:block;height:100%;width:50%;background:var(--green);transition:width .6s ease,background .3s ease;}");
  webServer.sendContent(".io{display:flex;align-items:center;justify-content:space-between;gap:10px;}");
  webServer.sendContent(".state{display:inline-flex;align-items:center;gap:8px;font-weight:700;font-size:.9em;}");
  webServer.sendContent(".led{width:12px;height:12px;border-radius:50%;background:#3a4756;transition:all .25s ease;}");
  webServer.sendContent(".led.on{background:var(--green);box-shadow:0 0 10px var(--green);}");
  webServer.sendContent(".pack{display:flex;align-items:center;gap:12px;}");
  webServer.sendContent(".battery{position:relative;width:34px;height:16px;border:2px solid var(--muted);border-radius:3px;padding:1px;}");
  webServer.sendContent(".battery::after{content:'';position:absolute;right:-5px;top:50%;transform:translateY(-50%);width:3px;height:7px;background:var(--muted);border-radius:0 2px 2px 0;}");
  webServer.sendContent(".battery b{display:block;height:100%;border-radius:1px;background:var(--green);}");
  webServer.sendContent(".badge{display:inline-flex;align-items:center;gap:6px;padding:5px 12px;border-radius:8px;font-size:.72em;font-weight:700;letter-spacing:.4px;}");
  webServer.sendContent(".badge.ok{background:rgba(63,185,80,.15);color:var(--green);border:1px solid rgba(63,185,80,.35);}");
  webServer.sendContent(".badge.no{background:rgba(139,150,165,.1);color:var(--muted);border:1px solid var(--line);}");
  webServer.sendContent("footer{text-align:center;margin-top:30px;color:var(--muted);font-size:.74em;}");
  webServer.sendContent(".age{color:#c9d3df;}");
  webServer.sendContent("@media(max-width:420px){.val{font-size:1.7em;}.gauge{width:100px;height:100px;}}");
  webServer.sendContent("</style></head><body><div class='container'>");

  // Header
  webServer.sendContent("<header>");
  webServer.sendContent("<div class='title'><a href='/' style='color:var(--muted);text-decoration:none;font-size:1.4em;' title='Zur Uebersicht'>&larr;</a><div class='logo'>\u26A1</div><div><h1>Bluetti AC200MAX</h1><div class='sub'>Solargenerator &bull; 8.192 Wh</div></div></div>");
  webServer.sendContent("<div class='pill'><span class='dot' id='bcled'></span><span id='statusline'>Verbinde&hellip;</span></div>");
  webServer.sendContent("</header>");

  // Speicher & Energiefluss
  webServer.sendContent("<div class='section-title'>Speicher &amp; Energiefluss</div>");
  webServer.sendContent("<div class='grid'>");

  // SOC Ring-Gauge
  webServer.sendContent("<div class='card gauge-card' style='--accent:var(--green);'>");
  webServer.sendContent("<div class='label' style='margin-bottom:2px;'>Akkustand</div>");
  webServer.sendContent("<div class='gauge'><svg width='118' height='118' viewBox='0 0 118 118'>");
  webServer.sendContent("<defs><linearGradient id='grad' x1='0%' y1='0%' x2='100%' y2='100%'><stop offset='0%' stop-color='#3fb950'/><stop offset='100%' stop-color='#39d0d8'/></linearGradient></defs>");
  webServer.sendContent("<circle class='track' cx='59' cy='59' r='50' fill='none' stroke-width='11'/>");
  webServer.sendContent("<circle class='bar' id='socring' cx='59' cy='59' r='50' fill='none' stroke-width='11' stroke-dasharray='314' stroke-dashoffset='314'/>");
  webServer.sendContent("</svg><div class='pct'><b id='soc'>--</b><span>Prozent</span></div></div>");
  webServer.sendContent("</div>");

  // Netto-Energiefluss
  webServer.sendContent("<div class='card' style='--accent:var(--cyan);'>");
  webServer.sendContent("<div class='label'>Netto-Energiefluss</div>");
  webServer.sendContent("<div class='val small' id='flow'>--</div>");
  webServer.sendContent("<div class='flowbar'><i id='flowbar'></i></div>");
  webServer.sendContent("</div>");

  // Prognose
  webServer.sendContent("<div class='card' style='--accent:var(--blue);'>");
  webServer.sendContent("<div class='label'>Prognose (Restzeit)</div>");
  webServer.sendContent("<div class='val small' id='eta' style='color:var(--blue);'>--</div>");
  webServer.sendContent("</div>");

  webServer.sendContent("</div>");

  // Leistungsdaten
  webServer.sendContent("<div class='section-title'>Leistungsdaten</div>");
  webServer.sendContent("<div class='grid'>");
  webServer.sendContent("<div class='card' style='--accent:var(--orange);'><div class='label'>PV / Solar Eingang</div><div class='val' style='color:var(--orange);'><span id='pv'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--blue);'><div class='label'>Netzstrom Eingang</div><div class='val' style='color:var(--blue);'><span id='grid'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--cyan);'><div class='label'>AC Last (230V)</div><div class='val' style='color:var(--cyan);'><span id='acw'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--purple);'><div class='label'>DC Last (12V)</div><div class='val' style='color:var(--purple);'><span id='dcw'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("</div>");

  // Ausgangs-Betriebszustand
  webServer.sendContent("<div class='section-title'>Ausgangs-Betriebszustand</div>");
  webServer.sendContent("<div class='grid'>");
  webServer.sendContent("<div class='card io' style='--accent:var(--purple);'><div class='label' style='margin:0;'>DC-Ausgang (12V)</div><div class='state'><span class='led' id='dcstate'></span><span id='dcstate_t'>--</span></div></div>");
  webServer.sendContent("<div class='card io' style='--accent:var(--cyan);'><div class='label' style='margin:0;'>AC-Inverter (230V)</div><div class='state'><span class='led' id='acstate'></span><span id='acstate_t'>--</span></div></div>");
  webServer.sendContent("</div>");

  // Batterie-Packs
  webServer.sendContent("<div class='section-title'>Batterie-Packs</div>");
  webServer.sendContent("<div class='grid'>");
  webServer.sendContent("<div class='card' style='--accent:var(--green);'><div class='label'>AC200MAX Basis (Pack 1)</div><div class='pack'><div class='battery'><b id='bat1' style='width:0%;'></b></div><span class='val small' style='color:var(--green);'><span id='pack1'>--</span><span class='unit'>%</span></span></div><div style='margin-top:10px;'><span class='badge ok'>VERBUNDEN</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--blue);'><div class='label'>B300 #1 (Pack 2)</div><div class='pack'><div class='battery'><b id='bat2' style='width:0%;'></b></div><span class='val small' style='color:var(--blue);'><span id='pack2'>--</span><span class='unit'>%</span></span></div><div style='margin-top:10px;'><span class='badge no' id='packb1'>NICHT ERKANNT</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--blue);'><div class='label'>B300 #2 (Pack 3)</div><div class='pack'><div class='battery'><b id='bat3' style='width:0%;'></b></div><span class='val small' style='color:var(--blue);'><span id='pack3'>--</span><span class='unit'>%</span></span></div><div style='margin-top:10px;'><span class='badge no' id='packb2'>NICHT ERKANNT</span></div></div>");
  webServer.sendContent("</div>");

  webServer.sendContent("<footer>Aktualisierung: <span class='age' id='ageline'>--</span> &bull; alle 3 s</footer>");

  // JS: aktualisiert Werte per fetch ohne Seiten-Reload (kein Flackern)
  webServer.sendContent("<script>");
  webServer.sendContent("var CAP=" + String(TOTAL_CAPACITY_WH, 1) + ";var RING=314;");
  webServer.sendContent("function fmtFlow(net){if(net>10)return{t:'+'+net+' W',s:'l\\u00e4dt',c:'#3fb950',p:Math.min(100,50+net/20)};if(net<-10)return{t:net+' W',s:'entl\\u00e4dt',c:'#f85149',p:Math.max(0,50+net/20)};return{t:'0 W',s:'ausgeglichen',c:'#8b96a5',p:50};}");
  webServer.sendContent("function fmtEta(net,soc){if(net>10){var h=(CAP*(1-soc/100))/net;return h<0.1?'Fast voll':(h<24?'Voll in ca. '+h.toFixed(1)+' h':'> 24 h');}if(net<-10){var h2=(CAP*(soc/100))/(-net);return h2<24?'Leer in ca. '+h2.toFixed(1)+' h':'> 24 h';}return 'Im Ruhezustand';}");
  webServer.sendContent("function setIO(ledId,txtId,on){var l=document.getElementById(ledId);l.className='led '+(on?'on':'');var t=document.getElementById(txtId);t.textContent=on?'EINGESCHALTET':'AUSGESCHALTET';t.style.color=on?'#3fb950':'#8b96a5';}");
  webServer.sendContent("function setPack(id,on){var e=document.getElementById(id);e.textContent=on?'VERBUNDEN':'NICHT ERKANNT';e.className='badge '+(on?'ok':'no');}");
  webServer.sendContent("function setSoc(txtId,barId,v){document.getElementById(txtId).textContent=v>0?v:'--';var b=document.getElementById(barId);b.style.width=Math.max(0,Math.min(100,v))+'%';b.style.background=v<20?'#f85149':(v<50?'#d29922':'#3fb950');}");
  webServer.sendContent("function upd(){fetch('/api/status').then(function(r){return r.json();}).then(function(d){");
  webServer.sendContent("var soc=d.soc;document.getElementById('soc').textContent=soc;");
  webServer.sendContent("var ring=document.getElementById('socring');ring.style.strokeDashoffset=RING-(RING*Math.max(0,Math.min(100,soc))/100);");
  webServer.sendContent("var net=(d.solar_input_w+d.grid_input_w)-(d.ac_output_w+d.dc_output_w);var fl=fmtFlow(net);");
  webServer.sendContent("var fe=document.getElementById('flow');fe.innerHTML='<span style=\"color:'+fl.c+'\">'+fl.t+'</span> <span class=\"unit\">'+fl.s+'</span>';");
  webServer.sendContent("var fb=document.getElementById('flowbar');fb.style.width=fl.p+'%';fb.style.background=fl.c;");
  webServer.sendContent("document.getElementById('eta').textContent=fmtEta(net,soc);");
  webServer.sendContent("document.getElementById('pv').textContent=d.solar_input_w;");
  webServer.sendContent("document.getElementById('grid').textContent=d.grid_input_w;");
  webServer.sendContent("document.getElementById('acw').textContent=d.ac_output_w;");
  webServer.sendContent("document.getElementById('dcw').textContent=d.dc_output_w;");
  webServer.sendContent("setIO('dcstate','dcstate_t',d.dc_active);setIO('acstate','acstate_t',d.ac_active);");
  webServer.sendContent("document.getElementById('pack1').textContent=d.pack1_soc>0?d.pack1_soc:'--';");
  webServer.sendContent("var b1=document.getElementById('bat1');b1.style.width=Math.max(0,Math.min(100,d.pack1_soc))+'%';b1.style.background=d.pack1_soc<20?'#f85149':(d.pack1_soc<50?'#d29922':'#3fb950');");
  webServer.sendContent("setPack('packb1',d.pack_b300_1);setPack('packb2',d.pack_b300_2);");
  webServer.sendContent("setSoc('pack2','bat2',d.pack2_soc);setSoc('pack3','bat3',d.pack3_soc);");
  webServer.sendContent("var led=document.getElementById('bcled');led.className='dot '+(d.connected?'on':'');");
  webServer.sendContent("document.getElementById('statusline').textContent=d.connected?'Verbunden':'Getrennt';");
  webServer.sendContent("document.getElementById('ageline').textContent=new Date().toLocaleTimeString('de-DE');");
  webServer.sendContent("}).catch(function(){});}");
  webServer.sendContent("upd();setInterval(upd,3000);");
  webServer.sendContent("</script>");

  webServer.sendContent("</div></body></html>");
  webServer.sendContent(""); // Ende des Chunked-Transfers signalisieren
}

// Diagnose-Endpoint: liefert alle 35 Roh-Register (0x000B..0x002D) als JSON.
// Register 0..34 entsprechen Modbus-Register 0x000B+index.
void handleRaw() {
  if (isOtaUpdating) return; // Bluetti-Seiten nur lesend: ohne Login

  // Kopie unter Lock, damit keine halb aktualisierten Werte ausgegeben werden
  uint16_t regs[35];
  portENTER_CRITICAL(&gRegMux);
  memcpy(regs, gRawRegs, sizeof(regs));
  portEXIT_CRITICAL(&gRegMux);

  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "application/json", "");

  webServer.sendContent("[");
  for (int r = 0; r < 35; r++) {
    if (r) webServer.sendContent(",");
    webServer.sendContent("{\"reg\":" + String(0x0B + r) + ",\"val\":" + String(regs[r]) + "}");
  }
  webServer.sendContent("]");
  webServer.sendContent("");
}


// Diagnose: Rohwerte der Switch-Register 48 (AC) / 49 (DC) + Metadaten.
void handleSwitchDiag() {
  if (isOtaUpdating) return; // Bluetti-Seiten nur lesend: ohne Login

  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "application/json", "");

  uint16_t rawAc = gSwitchRawAC.load();
  uint16_t rawDc = gSwitchRawDC.load();
  webServer.sendContent("{");
  webServer.sendContent("\"ac_output_on_reg48\":" + String(rawAc) + ",");
  webServer.sendContent("\"dc_output_on_reg49\":" + String(rawDc) + ",");
  webServer.sendContent("\"last_byteCount\":" + String(gSwitchLastByteCount.load()) + ",");
  webServer.sendContent("\"answer_count\":" + String(gSwitchAnswerCount.load()) + ",");
  webServer.sendContent("\"ac_active\":" + String(acOutputOn.load() ? "true" : "false") + ",");
  webServer.sendContent("\"dc_active\":" + String(dcOutputOn.load() ? "true" : "false"));
  webServer.sendContent("}");
  webServer.sendContent("");
}


void handleRegStats() {
  if (isOtaUpdating) return; // Bluetti-Seiten nur lesend: ohne Login

  // Kopie unter Lock (statisch: ~1,5 kB, nicht auf dem Stack des Webserver-Tasks)
  static RegStat stats[35];
  portENTER_CRITICAL(&gRegMux);
  memcpy(stats, gRegStat, sizeof(stats));
  portEXIT_CRITICAL(&gRegMux);

  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "application/json", "");

  webServer.sendContent("[");
  for (int r = 0; r < 35; r++) {
    if (r) webServer.sendContent(",");
    const RegStat& s = stats[r];
    webServer.sendContent("{\"reg\":" + String(0x0B + r) +
      ",\"min\":" + String(s.minVal) +
      ",\"max\":" + String(s.maxVal) +
      ",\"last\":" + String(s.lastVal) +
      ",\"changes\":" + String(s.changes) +
      ",\"distinct\":" + String(s.distinctVals) + "}");
  }
  webServer.sendContent("]");
  webServer.sendContent("");
}

void handleApi() {
  if (isOtaUpdating) return; // Bluetti-Seiten nur lesend: ohne Login

  TelemetrySnapshot t = getTelemetrySnapshot(); // konsistenter Snapshot

  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "application/json", "");

  webServer.sendContent("{");
  webServer.sendContent("\"soc\":" + String(t.socPercent) + ",");
  webServer.sendContent("\"solar_input_w\":" + String(t.solarInputW) + ",");
  webServer.sendContent("\"grid_input_w\":" + String(t.gridInputW) + ",");
  webServer.sendContent("\"ac_output_w\":" + String(t.acOutputW) + ",");
  webServer.sendContent("\"dc_output_w\":" + String(t.dcOutputW) + ",");
  webServer.sendContent("\"net_power_w\":" + String(t.netPowerW) + ",");
  webServer.sendContent("\"dc_active\":" + String(t.dcState ? "true" : "false") + ",");
  webServer.sendContent("\"ac_active\":" + String(t.acState ? "true" : "false") + ",");
  webServer.sendContent("\"dc_power_flowing\":" + String(t.dcPowerFlowing ? "true" : "false") + ",");
  webServer.sendContent("\"ac_power_flowing\":" + String(t.acPowerFlowing ? "true" : "false") + ",");
  webServer.sendContent("\"pack_count\":" + String(t.packCount) + ",");
  webServer.sendContent("\"pack_selected\":" + String(t.packSelected) + ",");
  webServer.sendContent("\"pack_internal\":" + String(t.packInternalConnected ? "true" : "false") + ",");
  webServer.sendContent("\"pack_b300_1\":" + String(t.packB300_1Connected ? "true" : "false") + ",");
  webServer.sendContent("\"pack_b300_2\":" + String(t.packB300_2Connected ? "true" : "false") + ",");
  webServer.sendContent("\"pack1_soc\":" + String(t.pack1Soc) + ",");
  webServer.sendContent("\"pack2_soc\":" + String(t.pack2Soc) + ",");
  webServer.sendContent("\"pack3_soc\":" + String(t.pack3Soc) + ",");
  webServer.sendContent("\"connected\":" + String(t.bleConnected ? "true" : "false"));
  webServer.sendContent("}");
  webServer.sendContent(""); // Ende des Chunked-Transfers signalisieren
}

// Pack-Protokoll, aelteste Eintraege zuerst.
void handlePackLog() {
  if (isOtaUpdating) return; // Bluetti-Seiten nur lesend: ohne Login

  // Kopie unter Lock ziehen, damit der BLE-Callback nicht blockiert wird
  static PackEvent copy[PACK_LOG_SIZE];
  int count, head;
  portENTER_CRITICAL(&gPackLogMux);
  count = gPackLogCount;
  head  = gPackLogHead;
  memcpy(copy, gPackLog, sizeof(copy));
  portEXIT_CRITICAL(&gPackLogMux);

  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "application/json", "");

  webServer.sendContent("{\"uptime_s\":" + String(millis() / 1000) + ",\"events\":[");
  int start = (head - count + PACK_LOG_SIZE) % PACK_LOG_SIZE;
  for (int i = 0; i < count; i++) {
    const PackEvent& e = copy[(start + i) % PACK_LOG_SIZE];
    if (i) webServer.sendContent(",");
    webServer.sendContent("{\"uptime_s\":" + String(e.uptimeS) +
      ",\"epoch\":" + String(e.epoch) +
      ",\"pack\":" + String(e.pack) +
      ",\"from\":" + String(e.fromSoc) +
      ",\"to\":" + String(e.toSoc) +
      ",\"net_power_w\":" + String(e.netPowerW) + "}");
  }
  webServer.sendContent("]}");
  webServer.sendContent("");
}

// ThingSpeak in eigenem Task: blockiert nicht mehr den Loop (Fix #11)
void thingSpeakTaskFunc(void* pvParameters) {
  vTaskDelay(pdMS_TO_TICKS(5000)); // Kurz warten bis System bereit ist
  for (;;) {
    sendToThingSpeak();
    vTaskDelay(pdMS_TO_TICKS(THINGSPEAK_INTERVAL));
  }
}

void bluettiRegisterRoutes(WebServer& web) {
  web.on("/bluetti", handleBluettiPage);
  web.on("/api/status", handleApi);
  web.on("/api/raw", handleRaw);
  web.on("/api/regstats", handleRegStats);
  web.on("/api/switch", handleSwitchDiag);
  web.on("/api/packlog", handlePackLog);
}

void bluettiOnOtaStart() {
  if (pClient != nullptr && pClient->isConnected()) {
    pClient->disconnect();
  }
}

void bluettiSetup() {
  rxMutex = xSemaphoreCreateMutex(); // Mutex für rxBuffer (Fix #1)
  xTaskCreatePinnedToCore(thingSpeakTaskFunc, "ThingSpeakTask", 8192, NULL, 1, NULL, 1);

  NimBLEDevice::init("ESP32-Bluetti-Gateway");
  NimBLEDevice::setMTU(256);
}

// Aus loop() aufgerufen (Logik wie loop() in Bluetti-v2.0)
void bluettiLoop() {
  if (isOtaUpdating) {
    delay(100);
    return;
  }

  // BLE-Verwaltung
  if (!bleConnected) {
    if (millis() - lastBleAttempt >= BLE_RECONNECT_INTERVAL) {
      lastBleAttempt = millis();
      connectToBluetti();
    }
    delay(100);
    return;
  }

  // Watchdog bei Datenabriss (verbunden, aber seit >25s keine neuen Daten).
  // lastUpdate einmal lokal lesen: der BLE-Task kann es jederzeit aendern; ein Wert
  // juenger als millis() wuerde sonst unterlaufen und einen falschen Timeout ausloesen
  // (vorzeichenbehaftete Differenz: negativ statt riesig, auch ueber den millis()-Ueberlauf).
  uint32_t lastUpd = lastUpdate;
  int32_t  age = (int32_t)(millis() - lastUpd);
  if (lastUpd > 0 && age > (int32_t)DATA_TIMEOUT_MS) {
    Serial.println("[BLE] Daten-Timeout! Reconnect...");
    pClient->disconnect();
    lastUpdate = 0; // 0 = keine gültigen Daten, Watchdog greift sofort wieder (Fix #3)
    return;
  }

  // Watchdog "verbunden, aber taub": Verbindung steht, es kam aber nie eine Antwort
  if (lastUpdate == 0 && connectedSince > 0 && (millis() - connectedSince > FIRST_DATA_TIMEOUT_MS)) {
    Serial.println("[BLE] Verbunden, aber keine Daten! Reconnect...");
    pClient->disconnect();
    connectedSince = 0;
    return;
  }

  // Zyklische Modbus-Abfrage
  if (millis() - lastPollTime >= POLL_INTERVAL_MS) {
    lastPollTime = millis();

    // rxIndex/awaitingResponse werden jetzt in sendModbusRead() unter Mutex gesetzt.
    switch (currentPoll) {
      case POLL_TELEMETRY:
        sendModbusRead(0x000B, 35); // Haupttelemetrie
        currentPoll = POLL_SWITCH;
        break;
      case POLL_SWITCH:
        sendModbusRead(0x0030, 2);  // AC_output_on (Reg 48) + DC_output_on (Reg 49)
        currentPoll = POLL_PACK_SELECT;
        break;
      case POLL_PACK_SELECT: {
        // Reihum Pack 1..packCount waehlen. Bei nur einem Pack (oder noch
        // unbekannter Anzahl) wird nichts geschrieben.
        static int nextPack = 1;
        int n = packCount.load();
        if (n > 3) n = 3;
        if (n >= 2) {
          if (nextPack > n) nextPack = 1;
          requestedPack = nextPack;
          sendPackSelect(nextPack);
          nextPack = nextPack % n + 1;
        } else {
          requestedPack = 1;
        }
        currentPoll = POLL_TELEMETRY_2;
        break;
      }
      case POLL_TELEMETRY_2:
        // Zwischenschritt: gibt der Bluetti ~6 s Zeit, die Pack-Daten umzuschalten
        sendModbusRead(0x000B, 35);
        currentPoll = POLL_PACKS;
        break;
      case POLL_PACKS:
        sendModbusRead(0x005B, 9);  // Pack-Block Reg 91..99
        currentPoll = POLL_TELEMETRY;
        break;
    }
  }
}
