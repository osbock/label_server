#pragma once
#include <Arduino.h>

// AppSocket / JetDirect server: every TCP connection on the port is one job,
// copied unchanged to the printer. Replies from the printer go back over the
// same connection.
namespace RawServer {
  void begin(uint16_t port);
  bool busy();
}
