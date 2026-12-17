#pragma once
#include <Arduino.h>

// Wi-Fi station with a fallback setup access point, mDNS adverts and OTA.
namespace Net {
  void begin();
  void loop();

  bool online();      // joined the configured Wi-Fi network
  bool setupMode();   // the setup access point is up
  String ip();
  String ssid();      // configured network, may be empty

  void saveCredentials(const String &ssid, const String &pass);
  void forgetCredentials();

  // Refresh the mDNS printer record from the attached printer's device ID.
  void updatePrinterRecord();
}
