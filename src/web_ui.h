#pragma once

// Port 80: status page, test print, and Wi-Fi setup (also the captive
// portal while the setup access point is up).
namespace WebUi {
  void begin();
  void loop();
  bool printTestLabel();
}
