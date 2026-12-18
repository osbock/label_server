#include "web_ui.h"
#include "config.h"
#include "net.h"
#include "raw_server.h"
#include "usb_printer.h"

#include <WebServer.h>
#include <WiFi.h>

static WebServer s_web(80);

static String esc(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (char c : in) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c;
    }
  }
  return out;
}

static String page(const String &title, const String &body) {
  String h;
  h.reserve(body.length() + 1200);
  h += F("<!DOCTYPE html><html><head><meta charset=utf-8>"
         "<meta name=viewport content='width=device-width,initial-scale=1'><title>");
  h += esc(title);
  h += F("</title><style>"
         "body{font:15px/1.45 -apple-system,system-ui,sans-serif;max-width:640px;margin:24px auto;padding:0 16px;color:#222}"
         "h1{font-size:22px}h2{font-size:17px;margin-top:28px}"
         "table{border-collapse:collapse;width:100%}td{padding:4px 8px 4px 0;vertical-align:top}"
         "td:first-child{color:#666;width:38%}code{background:#f2f2f2;padding:1px 4px;border-radius:3px}"
         ".ok{color:#1a7f37;font-weight:600}.bad{color:#c62828;font-weight:600}"
         "input,select{font:inherit;padding:6px;width:100%;box-sizing:border-box;margin:4px 0 10px}"
         "button{font:inherit;padding:7px 14px;cursor:pointer}form.inline{display:inline}"
         "@media(prefers-color-scheme:dark){body{background:#151515;color:#ddd}code{background:#2a2a2a}td:first-child{color:#999}}"
         "</style></head><body>");
  h += body;
  h += F("</body></html>");
  return h;
}

static String fmtAgo(uint32_t ms) {
  if (!ms) return "never";
  uint32_t s = (millis() - ms) / 1000;
  if (s < 60) return String(s) + " s ago";
  if (s < 3600) return String(s / 60) + " min ago";
  return String(s / 3600) + " h ago";
}

static void handleStatus() {
  PrinterInfo pi = UsbPrinter::info();
  PrinterStats st = UsbPrinter::stats();
  String host = String(BRIDGE_HOSTNAME) + ".local";
  String b;
  b += "<h1>Label printer bridge: " BRIDGE_HOSTNAME "</h1>";

  b += "<h2>Printer</h2><table>";
  if (pi.connected) {
    char ids[16];
    snprintf(ids, sizeof ids, "%04x:%04x", pi.vid, pi.pid);
    b += "<tr><td>Status</td><td class=ok>Connected</td></tr>";
    b += "<tr><td>Model</td><td>" + esc(String(pi.manufacturer) + " " + pi.product) + "</td></tr>";
    b += "<tr><td>Serial</td><td>" + esc(pi.serial) + "</td></tr>";
    b += "<tr><td>USB ID</td><td>" + String(ids) + (pi.bidirectional ? " (two-way)" : " (one-way)") + "</td></tr>";
    if (pi.deviceId[0]) b += "<tr><td>Device ID</td><td><code>" + esc(pi.deviceId) + "</code></td></tr>";
  } else {
    b += "<tr><td>Status</td><td class=bad>Not connected</td></tr>";
  }
  b += "<tr><td>Now</td><td>" + String(RawServer::busy() ? "printing" : "idle") + "</td></tr>";
  b += "<tr><td>Jobs</td><td>" + String(st.jobs) + " printed, " + String(st.failedJobs) + " failed</td></tr>";
  b += "<tr><td>Data sent</td><td>" + String((unsigned long)(st.bytes / 1024)) + " KB</td></tr>";
  b += "<tr><td>Last job</td><td>" + fmtAgo(st.lastJobMillis) + "</td></tr></table>";
  if (pi.connected && pi.tspl)
    b += "<p><form class=inline method=post action=/test><button>Print a test label</button></form></p>";
  else if (pi.connected)
    b += "<p>The test label is only offered for printers that report TSPL. Print a test page from "
         "the computer instead.</p>";

  b += "<h2>Network</h2><table>";
  b += "<tr><td>Wi-Fi</td><td>" + esc(Net::ssid()) + (Net::online() ? " (" + String(WiFi.RSSI()) + " dBm)" : " (not connected)") + "</td></tr>";
  b += "<tr><td>Address</td><td>" + esc(host) + " / " + Net::ip() + "</td></tr>";
  b += "<tr><td>Print port</td><td>" + String(RAW_PORT) + " (raw / AppSocket)</td></tr>";
  b += "<tr><td>Uptime</td><td>" + String(millis() / 3600000) + " h " + String((millis() / 60000) % 60) + " min</td></tr></table>";
  b += "<p><a href=/wifi>Change Wi-Fi</a></p>";

  // Queue named after the bridge; its description names the printer, when one is attached.
  String desc = pi.connected ? String(pi.product) + " (" BRIDGE_HOSTNAME ")" : String(BRIDGE_HOSTNAME);
  desc.replace("\"", "");
  b += "<h2>Add it to a Mac</h2><ol>"
       "<li>Install the printer's own driver (you already have it if it works over USB).</li>"
       "<li>Find the printer's USB queue with <code>lpstat -v</code>, then run, with that queue's name "
       "in place of <i>usb-queue</i>:<br><code>lpadmin -p " BRIDGE_HOSTNAME " -D \"" + esc(desc) +
       "\" -E -v socket://" + esc(host) + ":" + String(RAW_PORT) +
       " -P /etc/cups/ppd/<i>usb-queue</i>.ppd</code></li>"
       "<li>Or in System Settings, Printers: Add Printer, IP, protocol <b>HP Jetdirect - Socket</b>, "
       "address <code>" + esc(host) + "</code>, then choose the printer's driver under Use.</li></ol>";

  s_web.send(200, "text/html", page("Label printer bridge", b));
}

static void handleWifiForm() {
  String b = "<h1>Wi-Fi setup</h1>";
  if (Net::setupMode() && !Net::online())
    b += "<p>Choose the network the label printer bridge should join.</p>";
  int n = WiFi.scanNetworks();
  b += "<form method=post action=/wifi><label>Network<input name=ssid list=nets value='" + esc(Net::ssid()) +
       "' required></label><datalist id=nets>";
  for (int i = 0; i < n; i++) b += "<option value='" + esc(WiFi.SSID(i)) + "'>";
  WiFi.scanDelete();
  b += "</datalist><label>Password<input name=pass type=password></label>"
       "<button>Save and restart</button></form>";
  if (Net::online()) b += "<p><a href=/>Back</a></p>";
  s_web.send(200, "text/html", page("Wi-Fi setup", b));
}

static void handleWifiSave() {
  String ssid = s_web.arg("ssid");
  ssid.trim();
  if (ssid.isEmpty()) {
    s_web.send(400, "text/plain", "Network name is required");
    return;
  }
  Net::saveCredentials(ssid, s_web.arg("pass"));
  String b = "<h1>Saved</h1><p>Restarting and joining <b>" + esc(ssid) +
             "</b>. In about 20 seconds the bridge will be at <a href='http://" BRIDGE_HOSTNAME ".local/'>"
             "http://" BRIDGE_HOSTNAME ".local/</a>. If it can't connect, the <b>" SETUP_AP_SSID
             "</b> network comes back.</p>";
  s_web.send(200, "text/html", page("Saved", b));
  delay(500);
  ESP.restart();
}

static void handleTest() {
  bool ok = WebUi::printTestLabel();
  s_web.sendHeader("Location", ok ? "/" : "/?test=failed");
  s_web.send(303);
}

static void handleJson() {
  PrinterInfo pi = UsbPrinter::info();
  PrinterStats st = UsbPrinter::stats();
  char buf[256];
  snprintf(buf, sizeof buf,
           "{\"printer\":%s,\"tspl\":%s,\"busy\":%s,\"jobs\":%lu,\"failed\":%lu,\"kb\":%lu,\"wifi\":%s,\"ip\":\"%s\"}",
           pi.connected ? "true" : "false", pi.tspl ? "true" : "false", RawServer::busy() ? "true" : "false",
           (unsigned long)st.jobs, (unsigned long)st.failedJobs, (unsigned long)(st.bytes / 1024),
           Net::online() ? "true" : "false", Net::ip().c_str());
  s_web.send(200, "application/json", buf);
}

static void handleNotFound() {
  if (Net::setupMode()) {  // captive portal: send every request to the setup page
    s_web.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/wifi");
    s_web.send(302);
    return;
  }
  s_web.send(404, "text/plain", "Not found");
}

namespace WebUi {

void begin() {
  s_web.on("/", HTTP_GET, []() {
    if (Net::setupMode() && !Net::online()) handleWifiForm();
    else handleStatus();
  });
  s_web.on("/wifi", HTTP_GET, handleWifiForm);
  s_web.on("/wifi", HTTP_POST, handleWifiSave);
  s_web.on("/test", HTTP_POST, handleTest);
  s_web.on("/status.json", HTTP_GET, handleJson);
  s_web.onNotFound(handleNotFound);
  s_web.begin();
}

void loop() { s_web.handleClient(); }

bool printTestLabel() {
  // The test label is written in TSPL. Other printers (a DYMO LabelWriter,
  // say) would print garbage or waste a label, so don't send it to them.
  if (!UsbPrinter::ready() || !UsbPrinter::info().tspl) return false;
  if (!UsbPrinter::lock(2000)) return false;
  // No SIZE/GAP: the printer keeps the label size it was last set up for.
  String tspl = "CLS\r\n"
                "TEXT 30,30,\"3\",0,2,2,\"Label bridge OK\"\r\n"
                "TEXT 30,110,\"3\",0,1,1,\"" BRIDGE_HOSTNAME ".local\"\r\n"
                "TEXT 30,150,\"3\",0,1,1,\"" + Net::ip() + "\"\r\n"
                "PRINT 1,1\r\n";
  bool ok = UsbPrinter::write(tspl.c_str());
  UsbPrinter::noteJob(ok);
  UsbPrinter::unlock();
  return ok;
}

}  // namespace WebUi
