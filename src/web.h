#pragma once
#include <WebServer.h>

extern WebServer webServer;   // Port 80: Uebersicht, Bluetti, Rabenschreck (mit Login)

void webSetup();              // Routen registrieren, Server starten, Server-Task anlegen
bool isAuthorized();          // Basic-Auth fuer Port 80 (ENABLE_AUTH)
