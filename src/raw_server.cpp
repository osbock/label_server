#include "raw_server.h"
#include "config.h"
#include "usb_printer.h"

#include <errno.h>
#include "lwip/sockets.h"

#define LOG(fmt, ...) Serial.printf("[job] " fmt "\n", ##__VA_ARGS__)

static uint16_t s_port;
static volatile bool s_busy = false;

static void forward_status(int sock) {
  uint8_t buf[256];
  size_t n;
  while ((n = UsbPrinter::readStatus(buf, sizeof buf, 0)) > 0) {
    if (send(sock, buf, n, 0) < 0) return;
  }
}

static void handle_job(int sock, const char *peer) {
  // Wait briefly for a printer that is still powering up or enumerating.
  uint32_t start = millis();
  while (!UsbPrinter::ready() && millis() - start < PRINTER_WAIT_MS) delay(100);
  if (!UsbPrinter::ready()) {
    LOG("%s: no printer attached, refusing the job", peer);
    return;
  }

  UsbPrinter::lock(portMAX_DELAY);
  s_busy = true;
  UsbPrinter::clearStatus();
  LOG("%s: job started", peer);

  static uint8_t buf[8192];
  size_t total = 0;
  bool ok = true;
  uint32_t lastData = millis();

  for (;;) {
    forward_status(sock);

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    timeval tv = {0, 50 * 1000};
    int r = select(sock + 1, &rfds, nullptr, nullptr, &tv);
    if (r < 0) { ok = false; break; }
    if (r == 0) {
      if (millis() - lastData > JOB_IDLE_TIMEOUT_MS) {
        LOG("%s: nothing received for %u s, closing", peer, JOB_IDLE_TIMEOUT_MS / 1000);
        break;
      }
      continue;
    }

    int n = recv(sock, buf, sizeof buf, 0);
    if (n == 0) break;  // the computer finished sending
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
      LOG("%s: connection error %d", peer, errno);
      ok = false;
      break;
    }
    lastData = millis();
    if (!UsbPrinter::write(buf, n)) {
      LOG("%s: printer stopped accepting data after %u bytes", peer, (unsigned)total);
      ok = false;
      break;
    }
    total += n;
  }

  // Give the printer a moment to answer a final status query.
  if (ok) {
    uint32_t t = millis();
    while (millis() - t < 200) { forward_status(sock); delay(20); }
  }

  UsbPrinter::noteJob(ok);
  LOG("%s: job %s, %u bytes", peer, ok ? "done" : "failed", (unsigned)total);
  s_busy = false;
  UsbPrinter::unlock();
}

static void server_task(void *) {
  int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  int yes = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(s_port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(ls, (sockaddr *)&addr, sizeof addr) != 0 || listen(ls, 4) != 0) {
    LOG("could not listen on port %u (errno %d)", s_port, errno);
    close(ls);
    vTaskDelete(nullptr);
    return;
  }
  LOG("listening for print jobs on port %u", s_port);

  for (;;) {
    sockaddr_in peer = {};
    socklen_t plen = sizeof peer;
    int s = accept(ls, (sockaddr *)&peer, &plen);
    if (s < 0) { delay(100); continue; }

    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    int ka = 1, idle = 30, intvl = 10, cnt = 3;  // notice a computer that vanished
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof ka);
    setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
    setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);

    char who[24];
    inet_ntoa_r(peer.sin_addr, who, sizeof who);
    handle_job(s, who);
    shutdown(s, SHUT_RDWR);
    close(s);
  }
}

namespace RawServer {

void begin(uint16_t port) {
  s_port = port;
  xTaskCreatePinnedToCore(server_task, "raw9100", 6144, nullptr, 4, nullptr, 1);
}

bool busy() { return s_busy; }

}  // namespace RawServer
