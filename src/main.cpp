// Wi-Fi bridge for a USB label printer.
//
// The printer plugs into the ESP32-S3's native USB port, which runs as a USB
// host. Computers print to socket://labelprinter.local:9100 with the
// printer's normal driver; the bridge copies each job to the printer as is.

#include <Arduino.h>
#include "config.h"
#include "net.h"
#include "raw_server.h"
#include "usb_printer.h"
#include "web_ui.h"

static uint32_t s_lastGen = 0;

static void printHelp() {
  Serial.println(
      "Commands:\n"
      "  status                 show printer and network state\n"
      "  wifi <ssid> <password> save Wi-Fi settings and restart (quote an ssid with spaces)\n"
      "  forget                 erase Wi-Fi settings and restart into setup mode\n"
      "  test                   print a test label\n"
      "  restart                restart the bridge");
}

static void printStatus() {
  PrinterInfo pi = UsbPrinter::info();
  PrinterStats st = UsbPrinter::stats();
  Serial.printf("printer: %s", pi.connected ? "connected" : "not connected");
  if (pi.connected) Serial.printf(" (%s %s, %04x:%04x%s)", pi.manufacturer, pi.product, pi.vid, pi.pid,
                                  pi.tspl ? ", TSPL" : "");
  Serial.printf("\njobs: %lu ok, %lu failed, %lu KB sent\n", (unsigned long)st.jobs,
                (unsigned long)st.failedJobs, (unsigned long)(st.bytes / 1024));
  Serial.printf("usb: %d device(s) on the port\n", UsbPrinter::deviceCount());
  Serial.printf("wifi: \"%s\" %s, %s, setup AP %s\n", Net::ssid().c_str(),
                Net::online() ? "connected" : "not connected", Net::ip().c_str(),
                Net::setupMode() ? "on" : "off");
}

static void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (line.length() < 200) line += c;
      continue;
    }
    line.trim();
    String cmd = line;
    line = "";
    if (cmd.isEmpty()) continue;

    if (cmd == "status") printStatus();
    else if (cmd == "test") {
      PrinterInfo pi = UsbPrinter::info();
      if (!pi.connected) Serial.println("no printer attached");
      else if (!pi.tspl) Serial.println("not sent: the test label is TSPL and this printer doesn't report TSPL");
      else Serial.println(WebUi::printTestLabel() ? "sent" : "failed: printer busy or stopped accepting data");
    }
    else if (cmd == "restart") ESP.restart();
    else if (cmd == "forget") { Net::forgetCredentials(); delay(200); ESP.restart(); }
    else if (cmd.startsWith("wifi ")) {
      String rest = cmd.substring(5);
      rest.trim();
      String ssid, pass;
      if (rest.startsWith("\"")) {
        int q = rest.indexOf('"', 1);
        if (q < 0) { Serial.println("missing closing quote"); continue; }
        ssid = rest.substring(1, q);
        pass = rest.substring(q + 1);
      } else {
        int sp = rest.indexOf(' ');
        ssid = sp < 0 ? rest : rest.substring(0, sp);
        pass = sp < 0 ? "" : rest.substring(sp + 1);
      }
      pass.trim();
      Net::saveCredentials(ssid, pass);
      delay(200);
      ESP.restart();
    } else printHelp();
  }
}

// The board's NeoPixel keeps whatever color it last latched, and can come on
// at full brightness from noise at power-up. DevKitC-1 v1.0 wires it to
// GPIO48 and v1.1 to GPIO38; nothing else here uses either pin.
static void ledOff() {
  rgbLedWrite(48, 0, 0, 0);
  rgbLedWrite(38, 0, 0, 0);
}

void setup() {
  ledOff();
  Serial.begin(115200);
  delay(300);
  Serial.println("\nLabel printer bridge \"" BRIDGE_HOSTNAME "\" starting");

  UsbPrinter::begin();
  Net::begin();
  RawServer::begin(RAW_PORT);
  WebUi::begin();
  printHelp();
}

void loop() {
  Net::loop();
  WebUi::loop();
  handleSerial();

  uint32_t gen = UsbPrinter::generation();
  if (gen != s_lastGen) {
    s_lastGen = gen;
    Net::updatePrinterRecord();
  }
  delay(2);
}
