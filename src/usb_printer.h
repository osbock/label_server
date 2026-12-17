#pragma once
#include <Arduino.h>

// USB host driver for one USB printer-class device (class 7) on the
// ESP32-S3's native USB port. Bytes written go to the printer's bulk OUT
// endpoint unchanged; anything the printer sends back on bulk IN (TSPL status
// replies) is buffered for readStatus().

struct PrinterInfo {
  bool connected;
  uint16_t vid, pid;
  uint8_t interfaceNumber;
  bool bidirectional;
  char manufacturer[64];
  char product[64];
  char serial[64];
  char deviceId[512];     // IEEE 1284 device ID, e.g. "MFG:...;MDL:...;CMD:TSPL;"
  bool tspl;              // the device ID lists TSPL as a command set
};

struct PrinterStats {
  uint32_t jobs;
  uint32_t failedJobs;
  uint64_t bytes;
  uint32_t lastJobMillis;  // 0 if none yet
};

namespace UsbPrinter {
  void begin();

  bool ready();
  // Increments every time a printer is attached or removed.
  uint32_t generation();
  PrinterInfo info();
  PrinterStats stats();

  // One job at a time. Hold the lock around a whole job.
  bool lock(uint32_t timeoutMs);
  void unlock();

  // Sends all of `data`, blocking until the printer accepts it.
  // Returns false if the printer is gone or stops accepting data.
  bool write(const uint8_t *data, size_t len, uint32_t timeoutMs = 0);
  bool write(const char *text);

  // Returns up to `max` bytes the printer sent back, waiting up to `waitMs`.
  size_t readStatus(uint8_t *buf, size_t max, uint32_t waitMs);
  void clearStatus();

  void noteJob(bool ok);

  // Devices the USB host has enumerated, printer or not (-1 if USB host failed).
  int deviceCount();
}
