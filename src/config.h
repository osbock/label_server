#pragma once

// Network name: the bridge answers at http://labelprinter.local and
// socket://labelprinter.local:9100. With one board per printer, give each
// board its own name; platformio.ini sets it per environment with
// -DBRIDGE_HOSTNAME=\"labelprinter2\".
#ifndef BRIDGE_HOSTNAME
#define BRIDGE_HOSTNAME     "labelprinter"
#endif

// Access point started when no Wi-Fi is configured or it can't connect,
// named after the board so two bridges in setup mode can be told apart.
#ifndef SETUP_AP_SSID
#define SETUP_AP_SSID       BRIDGE_HOSTNAME "-setup"
#endif
// The defaults below are public. Set your own in local.ini (see
// local.ini.example), which passes them in as build flags.
#ifndef SETUP_AP_PASSWORD
#define SETUP_AP_PASSWORD   "labelsetup"      // at least 8 characters
#endif

// Password for over-the-air firmware updates. The _ota environment's
// --auth flag must match the password the board is currently running.
#ifndef OTA_PASSWORD
#define OTA_PASSWORD        "labelbridge"
#endif

// Raw print port (AppSocket / JetDirect).
#define RAW_PORT            9100

// How long to wait for Wi-Fi at boot before opening the setup access point.
#define WIFI_CONNECT_TIMEOUT_MS   20000

// A job connection is dropped if the computer sends nothing for this long.
#define JOB_IDLE_TIMEOUT_MS       (5 * 60 * 1000)

// If the printer accepts no data for this long (jammed, out of labels and
// not recovering), the job is abandoned.
#define USB_WRITE_TIMEOUT_MS      (10 * 60 * 1000)

// A job that arrives while the printer is unplugged waits this long for it.
#define PRINTER_WAIT_MS           15000

// Mapped onto the mDNS record so computers can suggest a driver.
#define PRINTER_MAKE        "RONGTA"
#define PRINTER_MODEL       "RX106HD"
