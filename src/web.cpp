// Webserver: Port 80 = Uebersicht, Bluetti-Seite, APIs (offen), Rabenschreck (mit Login)
//            Port 81 = oeffentliche Wetter-Tabelle wie bei Wetterstation 5.0 (ohne Login)

#include <WiFi.h>
#include "config.h"
#include "secrets.h"
#include "web.h"
#include "weather.h"
#include "bluetti.h"

WebServer webServer(WEB_PORT);
static WebServer publicServer(WEATHER_PUBLIC_PORT);

bool isAuthorized() {
  if (!ENABLE_AUTH) return true;
  if (!webServer.authenticate(SECRET_HTTP_USER, SECRET_HTTP_PASS)) {
    webServer.requestAuthentication();
    return false;
  }
  return true;
}

// Schutz gegen Cross-Site-Request-Forgery: Der Browser merkt sich das Basic-Auth-Login.
// Ohne diese Pruefung koennte jede fremde Webseite den Rabenschreck schalten, solange man
// eingeloggt ist. Browser senden bei POST den Origin- (sonst Referer-)Header mit; der Host
// darin muss zum Host-Header passen. Ohne beide Header (z. B. curl) wird nicht geprueft.
static bool isSameOrigin() {
  String src = webServer.header("Origin");
  if (src.length() == 0) src = webServer.header("Referer");
  if (src.length() == 0) return true;

  int start = src.indexOf("://");
  if (start >= 0) {
    start += 3;
    int end = src.indexOf('/', start);
    String srcHost = (end < 0) ? src.substring(start) : src.substring(start, end);
    if (srcHost.equalsIgnoreCase(webServer.hostHeader())) return true;
  }
  webServer.send(403, "text/plain", "Fremde Herkunft abgelehnt");
  return false;
}

// ---------------- Port 81: oeffentliche Wetter-Tabelle ----------------
static void handlePublicWeather() {
  if (isOtaUpdating) return;
  WeatherSnapshot w = getWeatherSnapshot();
  char row[160];

  publicServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  publicServer.send(200, "text/html", "");
  publicServer.sendContent("<!DOCTYPE html><html>");
  publicServer.sendContent("<head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">");
  publicServer.sendContent("<meta http-equiv=\"refresh\" content=\"15\">");
  publicServer.sendContent("<style>");
  publicServer.sendContent("body { text-align: center; font-family: 'Trebuchet MS', Arial; background-color: #f4f4f9; }");
  publicServer.sendContent("table { border-collapse: collapse; width: 90%; max-width: 450px; margin: 20px auto; background: white; box-shadow: 0 2px 5px rgba(0,0,0,0.1); }");
  publicServer.sendContent("th { padding: 12px; background-color: #0043af; color: white; text-align: left; }");
  publicServer.sendContent("td { padding: 10px 12px; border-bottom: 1px solid #ddd; text-align: left; }");
  publicServer.sendContent(".val { font-weight: bold; text-align: right; color: #333; }");
  publicServer.sendContent("</style></head><body>");
  publicServer.sendContent("<h2>MGI Wetterstation</h2>");
  publicServer.sendContent("<table><tr><th>Messwert</th><th style='text-align:right;'>Wert</th></tr>");
  // Ohne gueltige BME280-Messung "--" statt eines veralteten oder 0-Werts anzeigen
  if (w.bmeOk) snprintf(row, sizeof(row), "<tr><td>Temperatur</td><td class='val'>%.1f &deg;C</td></tr>", w.temperature);
  else         snprintf(row, sizeof(row), "<tr><td>Temperatur</td><td class='val'>--</td></tr>");
  publicServer.sendContent(row);
  snprintf(row, sizeof(row), "<tr><td>Windgeschwindigkeit</td><td class='val'>%.1f km/h</td></tr>", w.windSpeed);
  publicServer.sendContent(row);
  snprintf(row, sizeof(row), "<tr><td>Windrichtung</td><td class='val'>%s</td></tr>", w.windDirection);
  publicServer.sendContent(row);
  if (w.bmeOk) snprintf(row, sizeof(row), "<tr><td>Luftdruck</td><td class='val'>%.1f hPa</td></tr>", w.pressure);
  else         snprintf(row, sizeof(row), "<tr><td>Luftdruck</td><td class='val'>--</td></tr>");
  publicServer.sendContent(row);
  if (w.bmeOk) snprintf(row, sizeof(row), "<tr><td>Luftfeuchtigkeit</td><td class='val'>%.1f %%</td></tr>", w.humidity);
  else         snprintf(row, sizeof(row), "<tr><td>Luftfeuchtigkeit</td><td class='val'>--</td></tr>");
  publicServer.sendContent(row);
  snprintf(row, sizeof(row), "<tr><td>Batteriespannung</td><td class='val'>%.2f V</td></tr>", w.voltage);
  publicServer.sendContent(row);
  publicServer.sendContent("</table></body></html>");
  publicServer.sendContent("");
}

// ---------------- Port 80: Fernsteuerung (Seite aus Wetterstation 5.0) ----------------
static String SendHTML(bool led1stat) {
  String ptr = "<!DOCTYPE html><html><head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">";
  ptr += "<title>Remote Control</title><style>";
  ptr += "body{ font-family: Helvetica, Arial; text-align: center; margin-top: 40px; background-color: #fafafa; }";
  ptr += ".btn{ display: inline-block; min-width: 120px; padding: 12px 20px; font-size: 18px; text-decoration: none; border: 0; border-radius: 6px; margin: 10px; color: #fff; cursor: pointer; }";
  ptr += ".btn-on{ background-color: #27ae60; } .btn-off{ background-color: #c0392b; } .btn-link{ background-color: #2980b9; }";
  ptr += "</style></head><body>";
  ptr += "<h2>Flugplatz - Fernsteuerung</h2>";

  // Schalten nur per POST (Formular), damit Links, Vorschau-Abrufe oder Neuladen nichts schalten
  if (led1stat) {
    ptr += "<p>Status Rabenschreck: <strong>AKTIV</strong></p>";
    ptr += "<form method=\"post\" action=\"/led1off\"><button class=\"btn btn-off\">Ausschalten</button></form>";
  } else {
    ptr += "<p>Status Rabenschreck: <strong>AUS</strong></p>";
    ptr += "<form method=\"post\" action=\"/led1on\"><button class=\"btn btn-on\">Einschalten</button></form>";
  }

  ptr += "<br><a class=\"btn btn-link\" href=\"/\">&Uuml;bersicht</a>";
  ptr += "</body></html>";
  return ptr;
}

static void handleFernsteuerung() {
  if (!isAuthorized()) return;
  webServer.send(200, "text/html", SendHTML(rabenschreckGet()));
}

// Nach dem Schalten zurueck auf die Seite (Post/Redirect/Get): Neuladen schaltet nicht erneut
static void redirectFernsteuerung() {
  webServer.sendHeader("Location", "/fernsteuerung");
  webServer.send(303);
}

static void handle_led1on() {
  if (!isSameOrigin() || !isAuthorized()) return;
  rabenschreckSet(true);
  redirectFernsteuerung();
}

static void handle_led1off() {
  if (!isSameOrigin() || !isAuthorized()) return;
  rabenschreckSet(false);
  redirectFernsteuerung();
}

static void handle_fertigon() {
  webServer.sendHeader("Location", URL_FERTIG);
  webServer.send(302);
}

// ---------------- Port 80: APIs ----------------
static void handleApiWeather() {
  if (isOtaUpdating) return; // ohne Login (nur lesend)
  WeatherSnapshot w = getWeatherSnapshot();
  char buf[512];
  snprintf(buf, sizeof(buf),
    "{\"valid\":%s,\"temperature\":%.1f,\"humidity\":%.1f,\"pressure\":%.1f,"
    "\"wind_kmh\":%.1f,\"wind_dir\":\"%s\",\"voltage\":%.2f,\"bme_ok\":%s,"
    "\"temp_failure\":%d,\"hum_failure\":%d,\"pres_failure\":%d,"
    "\"upload_ok\":%lu,\"upload_fail\":%lu,\"last_upload_age_s\":%ld,"
    "\"rabenschreck\":%s,\"speed_cal\":%d,\"rssi\":%d,\"uptime_s\":%lu,\"heap\":%lu}",
    w.valid ? "true" : "false", w.temperature, w.humidity, w.pressure,
    w.windSpeed, w.windDirection, w.voltage, w.bmeOk ? "true" : "false",
    w.tempFailure, w.humFailure, w.presFailure,
    (unsigned long)w.uploadOk, (unsigned long)w.uploadFail,
    w.lastUploadAgeS == UINT32_MAX ? -1L : (long)w.lastUploadAgeS,
    rabenschreckGet() ? "true" : "false", weatherGetSpeedCal(),
    WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0,
    (unsigned long)(millis() / 1000), (unsigned long)ESP.getFreeHeap());
  webServer.send(200, "application/json", buf);
}

// POST /api/rabenschreck?on=1|0
static void handleApiRabenschreck() {
  if (isOtaUpdating || !isSameOrigin() || !isAuthorized()) return;
  if (!webServer.hasArg("on")) {
    webServer.send(400, "application/json", "{\"error\":\"Parameter on=0|1 fehlt\"}");
    return;
  }
  String v = webServer.arg("on");
  if (v != "0" && v != "1") {
    webServer.send(400, "application/json", "{\"error\":\"on muss 0 oder 1 sein\"}");
    return;
  }
  rabenschreckSet(v == "1");
  webServer.send(200, "application/json", rabenschreckGet() ? "{\"rabenschreck\":true}" : "{\"rabenschreck\":false}");
}

// ---------------- Port 80: Uebersicht ----------------
static void handleOverview() {
  if (isOtaUpdating) return; // ohne Login; Rabenschreck-Schalter fragt per /api/rabenschreck nach Login

  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "text/html", "");

  webServer.sendContent("<!DOCTYPE html><html lang='de'><head><meta charset='UTF-8'>");
  webServer.sendContent("<meta name='viewport' content='width=device-width, initial-scale=1'>");
  webServer.sendContent("<title>Flugplatz-Gateway</title><style>");
  webServer.sendContent(":root{--bg:#0d1117;--card:#161b22;--card2:#1c2530;--line:#2a3542;--txt:#e6edf3;--muted:#8b96a5;--green:#3fb950;--red:#f85149;--orange:#d29922;--blue:#58a6ff;--cyan:#39d0d8;--purple:#bc8cff;}");
  webServer.sendContent("*{box-sizing:border-box;}");
  webServer.sendContent("body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:radial-gradient(1200px 600px at 50% -10%,#18222e 0%,var(--bg) 55%);color:var(--txt);margin:0;padding:22px 16px 40px;min-height:100vh;}");
  webServer.sendContent(".container{max-width:760px;margin:0 auto;}");
  webServer.sendContent("header{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:10px;flex-wrap:wrap;}");
  webServer.sendContent(".title{display:flex;align-items:center;gap:12px;}");
  webServer.sendContent(".logo{width:42px;height:42px;border-radius:11px;background:linear-gradient(135deg,var(--blue),var(--cyan));display:flex;align-items:center;justify-content:center;font-size:22px;}");
  webServer.sendContent("h1{font-size:1.35em;margin:0;}.sub{color:var(--muted);font-size:.78em;margin-top:2px;}");
  webServer.sendContent(".pill{display:inline-flex;align-items:center;gap:7px;padding:7px 14px;border-radius:999px;font-size:.78em;font-weight:600;background:var(--card2);border:1px solid var(--line);}");
  webServer.sendContent(".dot{width:9px;height:9px;border-radius:50%;background:var(--red);}.dot.on{background:var(--green);}");
  webServer.sendContent(".section-title{display:flex;justify-content:space-between;align-items:baseline;margin:26px 0 12px 2px;color:var(--muted);font-size:.76em;text-transform:uppercase;letter-spacing:1.4px;font-weight:700;}");
  webServer.sendContent(".section-title a{color:var(--blue);text-decoration:none;text-transform:none;letter-spacing:0;font-size:1.1em;}");
  webServer.sendContent(".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:14px;}");
  webServer.sendContent(".card{position:relative;background:linear-gradient(180deg,var(--card2),var(--card));border:1px solid var(--line);border-radius:16px;padding:16px;overflow:hidden;}");
  webServer.sendContent(".card::before{content:'';position:absolute;left:0;top:0;bottom:0;width:4px;background:var(--accent,#2a3542);}");
  webServer.sendContent(".label{color:var(--muted);font-size:.72em;text-transform:uppercase;letter-spacing:.6px;margin-bottom:8px;font-weight:600;}");
  webServer.sendContent(".val{font-size:1.8em;font-weight:800;line-height:1;}.unit{font-size:.45em;color:var(--muted);margin-left:3px;font-weight:600;}");
  webServer.sendContent(".io{display:flex;align-items:center;justify-content:space-between;gap:12px;}");
  webServer.sendContent(".btn{border:0;border-radius:10px;padding:11px 18px;font-size:.95em;font-weight:700;color:#fff;cursor:pointer;background:var(--green);}.btn.off{background:var(--red);}");
  webServer.sendContent("footer{text-align:center;margin-top:30px;color:var(--muted);font-size:.74em;line-height:1.7;}footer a{color:var(--muted);}");
  webServer.sendContent("</style></head><body><div class='container'>");

  webServer.sendContent("<header><div class='title'><div class='logo'>&#9729;</div><div><h1>Flugplatz-Gateway</h1><div class='sub'>Wetterstation &bull; Bluetti AC200MAX</div></div></div>");
  webServer.sendContent("<div class='pill'><span class='dot' id='bled'></span><span id='bline'>Bluetti &hellip;</span></div></header>");

  webServer.sendContent("<div class='section-title'><span>Wetter</span><span id='wup'></span></div><div class='grid'>");
  webServer.sendContent("<div class='card' style='--accent:var(--orange);'><div class='label'>Temperatur</div><div class='val'><span id='t'>--</span><span class='unit'>&deg;C</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--blue);'><div class='label'>Luftfeuchte</div><div class='val'><span id='h'>--</span><span class='unit'>%</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--purple);'><div class='label'>Luftdruck</div><div class='val'><span id='p'>--</span><span class='unit'>hPa</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--cyan);'><div class='label'>Wind</div><div class='val'><span id='ws'>--</span><span class='unit'>km/h</span> <span id='wd' style='font-size:.6em;color:var(--cyan);'></span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--green);'><div class='label'>Batteriespannung</div><div class='val'><span id='v'>--</span><span class='unit'>V</span></div></div>");
  webServer.sendContent("</div>");

  webServer.sendContent("<div class='section-title'><span>Rabenschreck</span><a href='/fernsteuerung'>Fernsteuerung &rarr;</a></div>");
  webServer.sendContent("<div class='card io' style='--accent:var(--orange);'><div><div class='label' style='margin:0 0 6px;'>Status (GPIO 14)</div><div class='val' id='rs' style='font-size:1.3em;'>--</div></div><button class='btn' id='rsb' onclick='rsToggle()'>--</button></div>");

  webServer.sendContent("<div class='section-title'><span>Bluetti</span><a href='/bluetti'>Details &rarr;</a></div><div class='grid'>");
  webServer.sendContent("<div class='card' style='--accent:var(--green);'><div class='label'>Akkustand</div><div class='val'><span id='soc'>--</span><span class='unit'>%</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--cyan);'><div class='label'>Netto</div><div class='val'><span id='net'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--orange);'><div class='label'>Solar</div><div class='val'><span id='pv'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("<div class='card' style='--accent:var(--purple);'><div class='label'>Last AC / DC</div><div class='val'><span id='ld'>--</span><span class='unit'>W</span></div></div>");
  webServer.sendContent("</div>");

  webServer.sendContent("<footer><span id='sys'>--</span><br><a href='/api/weather'>/api/weather</a> &bull; <a href='/api/status'>/api/status</a> &bull; Port 81: &ouml;ffentliche Wettertabelle</footer>");

  webServer.sendContent("<script>");
  webServer.sendContent("var RS=false;function $(i){return document.getElementById(i);}");
  webServer.sendContent("function fmtAge(s){if(s<0)return 'noch kein Upload';if(s<120)return 'Upload vor '+s+' s';return 'Upload vor '+Math.round(s/60)+' min';}");
  webServer.sendContent("function setRs(on){RS=on;$('rs').textContent=on?'AKTIV':'AUS';$('rs').style.color=on?'#3fb950':'#8b96a5';var b=$('rsb');b.textContent=on?'Ausschalten':'Einschalten';b.className='btn'+(on?' off':'');}");
  webServer.sendContent("function rsToggle(){fetch('/api/rabenschreck?on='+(RS?0:1),{method:'POST'}).then(function(r){if(r.status==401){location.href='/fernsteuerung';throw 0;}return r.json();}).then(function(d){setRs(d.rabenschreck);}).catch(function(){});}");
  webServer.sendContent("function updW(){fetch('/api/weather').then(function(r){return r.json();}).then(function(d){");
  webServer.sendContent("var ok=d.valid,bo=ok&&d.bme_ok;$('t').textContent=bo?d.temperature.toFixed(1):'--';$('h').textContent=bo?d.humidity.toFixed(0):'--';$('p').textContent=bo?d.pressure.toFixed(0):'--';");
  webServer.sendContent("$('ws').textContent=ok?d.wind_kmh.toFixed(1):'--';$('wd').textContent=ok?d.wind_dir:'';$('v').textContent=ok?d.voltage.toFixed(2):'--';");
  webServer.sendContent("$('wup').textContent=(d.bme_ok?'':'BME280 FEHLT \\u00b7 ')+fmtAge(d.last_upload_age_s);setRs(d.rabenschreck);");
  webServer.sendContent("var up=d.uptime_s,dd=Math.floor(up/86400),hh=Math.floor(up%86400/3600),mm=Math.floor(up%3600/60);");
  webServer.sendContent("$('sys').textContent='Laufzeit '+dd+' d '+hh+' h '+mm+' min \\u00b7 WLAN '+d.rssi+' dBm \\u00b7 frei '+Math.round(d.heap/1024)+' kB';");
  webServer.sendContent("}).catch(function(){});}");
  webServer.sendContent("function updB(){fetch('/api/status').then(function(r){return r.json();}).then(function(d){");
  webServer.sendContent("$('bled').className='dot'+(d.connected?' on':'');$('bline').textContent=d.connected?'Bluetti verbunden':'Bluetti getrennt';");
  webServer.sendContent("$('soc').textContent=d.soc;$('net').textContent=(d.net_power_w>0?'+':'')+d.net_power_w;$('pv').textContent=d.solar_input_w;$('ld').textContent=d.ac_output_w+' / '+d.dc_output_w;");
  webServer.sendContent("}).catch(function(){});}");
  webServer.sendContent("updW();updB();setInterval(updW,10000);setInterval(updB,3000);");
  webServer.sendContent("</script></div></body></html>");
  webServer.sendContent("");
}

static void handleNotFound() {
  webServer.send(404, "text/plain", "Not found");
}

static void serverTask(void* pvParameters) {
  while (true) {
    if (!isOtaUpdating) {
      webServer.handleClient();
      publicServer.handleClient();
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void webSetup() {
  webServer.on("/", handleOverview);
  webServer.on("/api/weather", handleApiWeather);
  webServer.on("/api/rabenschreck", HTTP_POST, handleApiRabenschreck);
  webServer.on("/fernsteuerung", handleFernsteuerung);
  webServer.on("/led1on", HTTP_POST, handle_led1on);
  webServer.on("/led1off", HTTP_POST, handle_led1off);
  // Alte GET-Links (Lesezeichen) schalten nicht mehr, sondern fuehren zur Fernsteuerung
  webServer.on("/led1on", HTTP_GET, redirectFernsteuerung);
  webServer.on("/led1off", HTTP_GET, redirectFernsteuerung);
  // Origin/Referer fuer die CSRF-Pruefung mitlesen (Authorization sammelt der Server selbst)
  static const char* headerKeys[] = {"Origin", "Referer"};
  webServer.collectHeaders(headerKeys, 2);
  webServer.on("/fertig_on", handle_fertigon);
  bluettiRegisterRoutes(webServer);
  webServer.onNotFound(handleNotFound);
  webServer.begin();

  // Port 81 beantwortet jede Adresse mit der Wetter-Tabelle (wie der alte WiFiServer)
  publicServer.onNotFound(handlePublicWeather);
  publicServer.begin();

  // WebServer-Stack 8192: die Seiten erzeugen viele String-Temporaries (Fix #8 aus Bluetti-v2.0)
  xTaskCreatePinnedToCore(serverTask, "WebServerTask", 8192, NULL, 1, NULL, 0);
  Serial.printf("[WEB] Port %d (Login) und Port %d (Wetter oeffentlich) gestartet\n", WEB_PORT, WEATHER_PUBLIC_PORT);
}
