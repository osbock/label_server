#include "net.h"
#include "config.h"
#include "usb_printer.h"

#include <ArduinoOTA.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>

#define LOG(fmt, ...) Serial.printf("[net] " fmt "\n", ##__VA_ARGS__)

static Preferences s_prefs;
static DNSServer s_dns;
static String s_ssid, s_pass;
static bool s_ap = false;
static bool s_services = false;
static uint32_t s_lastRetry = 0;

static void startSetupAp() {
  if (s_ap) return;
  LOG("starting setup access point \"%s\"", SETUP_AP_SSID);
  // Switching a running radio from station to station + AP crashes this
  // Arduino-ESP32 build (cache/MMU fault in esp_phy_enable), so turn the
  // radio fully off first.
  if (WiFi.getMode() != WIFI_OFF) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    delay(100);
  }
  WiFi.setAutoReconnect(false);  // a failing station scan makes the AP unreliable
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(SETUP_AP_SSID, SETUP_AP_PASSWORD);
  delay(100);
  s_dns.start(53, "*", WiFi.softAPIP());
  s_ap = true;
  s_lastRetry = millis();
  LOG("join it and open http://%s/", WiFi.softAPIP().toString().c_str());
}

// Leaving setup mode means another radio mode switch, which this framework
// build handles badly, so restart instead: the next boot joins the saved
// network directly in station mode.
static void leaveSetupMode() {
  LOG("connected to \"%s\", restarting to leave setup mode", s_ssid.c_str());
  delay(200);
  ESP.restart();
}

static void startServices() {
  if (s_services) return;
  s_services = true;

  ArduinoOTA.setHostname(BRIDGE_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() { LOG("firmware update started"); });
  ArduinoOTA.onEnd([]() { LOG("firmware update done, restarting"); });
  ArduinoOTA.onError([](ota_error_t e) { LOG("firmware update failed (%u)", e); });
  ArduinoOTA.begin();  // also starts mDNS under BRIDGE_HOSTNAME

  MDNS.addService("http", "tcp", 80);
  MDNS.addService("pdl-datastream", "tcp", RAW_PORT);
  MDNS.addServiceTxt("pdl-datastream", "tcp", "txtvers", "1");
  MDNS.addServiceTxt("pdl-datastream", "tcp", "qtotal", "1");
  MDNS.addServiceTxt("pdl-datastream", "tcp", "pdl", "application/octet-stream");
  MDNS.addServiceTxt("pdl-datastream", "tcp", "note", "USB label printer bridge");
  Net::updatePrinterRecord();
  LOG("on the network as %s.local (%s)", BRIDGE_HOSTNAME, WiFi.localIP().toString().c_str());
}

// Pulls "KEY:value;" out of an IEEE 1284 device ID.
static String idField(const char *id, const char *key1, const char *key2) {
  String s(id);
  for (const char *key : {key1, key2}) {
    String k = String(key) + ":";
    int at = s.indexOf(k);
    if (at < 0) continue;
    int end = s.indexOf(';', at);
    String v = s.substring(at + k.length(), end < 0 ? s.length() : end);
    v.trim();
    if (v.length()) return v;
  }
  return "";
}

namespace Net {

void begin() {
  s_prefs.begin("wifi", false);
  s_ssid = s_prefs.getString("ssid", "");
  s_pass = s_prefs.getString("pass", "");

  WiFi.persistent(false);
  WiFi.setHostname(BRIDGE_HOSTNAME);

  if (s_ssid.isEmpty()) {
    LOG("no Wi-Fi configured");
    startSetupAp();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // lower latency for print jobs

  LOG("connecting to \"%s\"", s_ssid.c_str());
  WiFi.setAutoReconnect(true);
  WiFi.begin(s_ssid.c_str(), s_pass.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_CONNECT_TIMEOUT_MS) delay(100);

  if (WiFi.status() == WL_CONNECTED) startServices();
  else {
    LOG("could not connect to \"%s\"", s_ssid.c_str());
    startSetupAp();
  }
}

void loop() {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected) {
    // Don't pull the access point from under someone using the setup page.
    if (s_ap) {
      if (WiFi.softAPgetStationNum() == 0) leaveSetupMode();
    } else {
      startServices();
    }
  }
  if (s_ap) {
    s_dns.processNextRequest();
    // Retry the saved network now and then while nobody is on the setup AP.
    if (!connected && !s_ssid.isEmpty() && WiFi.softAPgetStationNum() == 0 &&
        millis() - s_lastRetry > 120000) {
      s_lastRetry = millis();
      LOG("retrying \"%s\"", s_ssid.c_str());
      WiFi.begin(s_ssid.c_str(), s_pass.c_str());
    }
  }
  if (s_services) ArduinoOTA.handle();
}

bool online() { return WiFi.status() == WL_CONNECTED; }
bool setupMode() { return s_ap; }
String ip() { return online() ? WiFi.localIP().toString() : WiFi.softAPIP().toString(); }
String ssid() { return s_ssid; }

void saveCredentials(const String &ssid, const String &pass) {
  s_prefs.putString("ssid", ssid);
  s_prefs.putString("pass", pass);
  s_ssid = ssid;
  s_pass = pass;
  LOG("saved Wi-Fi \"%s\"", ssid.c_str());
}

void forgetCredentials() {
  s_prefs.remove("ssid");
  s_prefs.remove("pass");
  s_ssid = s_pass = "";
  LOG("forgot Wi-Fi settings");
}

void updatePrinterRecord() {
  if (!s_services) return;
  PrinterInfo pi = UsbPrinter::info();
  String mfg = idField(pi.deviceId, "MFG", "MANUFACTURER");
  String mdl = idField(pi.deviceId, "MDL", "MODEL");
  if (mfg.isEmpty()) mfg = pi.manufacturer[0] ? pi.manufacturer : PRINTER_MAKE;
  if (mdl.isEmpty()) mdl = pi.product[0] ? pi.product : PRINTER_MODEL;
  MDNS.addServiceTxt("pdl-datastream", "tcp", "usb_MFG", mfg.c_str());
  MDNS.addServiceTxt("pdl-datastream", "tcp", "usb_MDL", mdl.c_str());
  MDNS.addServiceTxt("pdl-datastream", "tcp", "ty", (mfg + " " + mdl).c_str());
  MDNS.addServiceTxt("pdl-datastream", "tcp", "product", ("(" + mdl + ")").c_str());
}

}  // namespace Net
