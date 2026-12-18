# Label printer Wi-Fi bridge

Turns a USB label printer, the K Comer RX106HD (a Rongta printer that speaks TSPL), into
a network printer. The bridge runs on an ESP32-S3-DevKitC-1 (N16R8).

```
Mac / PC (printer's normal driver) ──Wi-Fi, TCP 9100──▶ ESP32-S3 ──USB host──▶ RX106HD
```

The bridge never looks inside the print data. Your computer runs the printer's own driver,
which turns each page into TSPL, and the bridge copies those bytes to the printer's USB
printer-class endpoint. Anything the printer sends back, such as replies to TSPL status
queries, goes back to the computer over the same connection.

## Hardware

The DevKitC-1 has two USB-C ports:

| Port label | Use |
|---|---|
| **UART** | Power, flashing, serial log (115200 baud) |
| **USB**  | The printer plugs in here. This is the native USB port (GPIO19/20), running as a USB host. |

**5 V on the USB port.** The printer has its own power supply, but it only notices a
host when the USB port puts out 5 V. On most N16R8 DevKitC-1 boards, a diode keeps
the USB port's 5 V from being fed by the board, so the port is input-only. To let the
board supply 5 V there, bridge the solder jumper next to the USB port marked
**IN-OUT** (some boards say **USB-OTG**). Then power the board from the UART port or
the 5V pin. Once the jumper is bridged, don't plug a computer into the USB port: it
would connect your computer's 5 V to the board's 5 V.

If the printer never appears in the serial log (`[usb] device ... attached`), this
jumper is the first thing to check.

A USB-C to USB-B cable (or USB-C OTG adapter plus the printer's own cable) connects the
board's USB port to the printer.

## Build and flash

You need [PlatformIO](https://platformio.org/) (`brew install platformio`).

```bash
pio run -e esp32s3 -t upload        # flash over the UART port
pio device monitor                  # serial log and commands
```

Once the bridge is on Wi-Fi, you can update it without a cable:

```bash
pio run -e ota -t upload
```

The default OTA password (`labelbridge`) and setup network password (`labelsetup`) are public. Set your own in the `[passwords]` section of `local.ini` (see [Naming your own boards](#naming-your-own-boards)), which git ignores, so they stay off GitHub.

## More printers: one board per printer

Each printer gets its own ESP32-S3 running the same firmware under its own name.
`platformio.ini` has environments for a second board, named `labelprinter2`:

```bash
pio run -e printer2 -t upload       # flash the second board over its UART port
pio run -e printer2_ota -t upload   # later updates over Wi-Fi
```

That board's setup network is **labelprinter2-setup**, its status page is
http://labelprinter2.local/, and it prints at `socket://labelprinter2.local:9100`. Add
it on the Mac as its own queue:

```bash
lpadmin -p RX106HD_2 -E -v socket://labelprinter2.local:9100 -P /etc/cups/ppd/RX106HD_WiFi.ppd -D "RX106HD 2 (Wi-Fi)"
```

The PPD path assumes the first printer was added as `RX106HD_WiFi`. Use any queue's PPD in
`/etc/cups/ppd/` that has the right driver. If the second printer is a different model, use that
model's driver instead.

Wi-Fi settings live on each board, so set up each one through its own setup network.

### Naming your own boards

Keep your own boards' names in `local.ini` instead of editing `platformio.ini`. Git ignores
it, and PlatformIO loads it on top of `platformio.ini` when it exists. Copy
`local.ini.example` to `local.ini` and add one wired and one `_ota` environment per board,
each with its own `BRIDGE_HOSTNAME`.

The name is built into the firmware, so always update a board with its own environment.
Building it from a different one renames the board, and its Mac queue stops finding it.

To rename a board, change its `BRIDGE_HOSTNAME`, upload over Wi-Fi to its **old** address
(for example `--upload-port 192.168.1.50`), then point its Mac queue at the new name with
`lpadmin -p <queue> -v socket://<new name>.local:9100`.

Your passwords go in the `[passwords]` section of `local.ini`: `ota` (built into the
firmware), `ota_running` (what your boards run now, which OTA uploads authenticate with)
and `setup` (the setup network). To change the OTA password, set `ota` to the new one,
update every board over the air while `ota_running` still holds the old one, then set
`ota_running` to match.

## Wi-Fi setup

On first boot, or when the saved network can't be reached, the bridge opens an access
point named after the board, **labelprinter-setup** (password `labelsetup`). Join it; a setup page should
open by itself, or go to http://192.168.4.1/. Choose your network and enter its password.
The bridge restarts and joins your network.

Over the serial monitor you can also type:

```
wifi MyNetwork MyPassword
wifi "My Network" MyPassword
```

If the saved network goes away for good, the bridge keeps the setup access point open
and retries the saved network every two minutes.

## Status page

http://labelprinter.local/ shows whether the printer is connected, the job count and
Wi-Fi details, and has a **Print a test label** button. `/status.json` returns the same
data for scripts.

## Add the printer on a Mac

The printer's driver (the `km-raster-filter` CUPS filter) must be installed. It already
is if the printer works over USB.

```bash
lpadmin -p RX106HD_WiFi -E -v socket://labelprinter.local:9100 -P /etc/cups/ppd/_RX106HD.ppd
```

Or in System Settings, go to Printers & Scanners, then Add Printer. Choose the IP tab,
set Protocol to **HP Jetdirect - Socket**, enter `labelprinter.local` as the address,
and choose the RX106HD driver under Use. The bridge also announces itself over Bonjour
(`_pdl-datastream._tcp`), so it may show up in the Default tab too. Even then, select
the driver yourself.

Anything that can send raw TSPL to a TCP socket can print too:

```bash
printf 'CLS\r\nTEXT 30,30,"3",0,2,2,"Hello"\r\nPRINT 1,1\r\n' | nc -w 2 labelprinter.local 9100
```

## Serial commands

| Command | Does |
|---|---|
| `status` | Shows printer and network state |
| `wifi <ssid> <password>` | Saves Wi-Fi settings and restarts |
| `forget` | Erases Wi-Fi settings and restarts into setup mode |
| `test` | Prints a test label |
| `restart` | Restarts the bridge |

## Why not Bluetooth

The ESP32-S3 only has Bluetooth Low Energy. Bluetooth printers use Classic Bluetooth's
serial profile, which BLE doesn't offer, so computers and phones would not see the bridge
as a printer. Each one would need a custom app.

## Code

| File | What it does |
|---|---|
| `src/usb_printer.cpp` | USB host driver: finds the printer-class interface, reads the IEEE 1284 device ID, sends job data to bulk OUT, buffers bulk IN replies |
| `src/raw_server.cpp`  | TCP port 9100 server, one job per connection |
| `src/net.cpp`         | Wi-Fi, setup access point, mDNS/Bonjour, OTA |
| `src/web_ui.cpp`      | Status and Wi-Fi setup pages |
| `src/config.h`        | Host name, passwords, ports and timeouts |
