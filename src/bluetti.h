#pragma once
#include <WebServer.h>

// Konsistenter Snapshot aller Telemetriewerte. Verhindert "torn reads" über
// mehrere Felder hinweg, wenn der BLE-Task während des Auslesens aktualisiert.
struct TelemetrySnapshot {
  int socPercent;
  int solarInputW;
  int gridInputW;
  int acOutputW;
  int dcOutputW;
  int netPowerW;
  bool dcState;       // echter Schaltzustand DC-Ausgang (Reg 0x0031 / 49)
  bool acState;       // echter Schaltzustand AC-Inverter (Reg 0x0030 / 48)
  bool dcPowerFlowing; // nur Info: fließt gerade DC-Leistung?
  bool acPowerFlowing; // nur Info: fließt gerade AC-Leistung?
  int packCount;
  int packSelected;
  bool packInternalConnected;
  bool packB300_1Connected;
  bool packB300_2Connected;
  int pack1Soc;
  int pack2Soc;
  int pack3Soc;
  bool bleConnected;
};

void bluettiSetup();                          // Mutex, ThingSpeak-Task, NimBLE
void bluettiLoop();                           // BLE-Verwaltung + Modbus-Polling (aus loop())
void bluettiOnOtaStart();                     // BLE-Verbindung trennen
void bluettiRegisterRoutes(WebServer& web);   // /bluetti und /api/...
TelemetrySnapshot getTelemetrySnapshot();
