#include "usb_printer.h"
#include "config.h"

#include <ctype.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "usb/usb_host.h"

// Task layout
//  usb_lib    runs the USB host library (enumeration, port events)
//  usb_client pumps client events; transfer callbacks run here
//  usb_mgr    opens/closes the printer; may block on control transfers,
//             which is why it is separate from usb_client
// Writers (the job server, the web page) call write() from their own tasks.

#define LOG(fmt, ...) Serial.printf("[usb] " fmt "\n", ##__VA_ARGS__)

static const size_t OUT_CHUNK = 16384;
static const size_t CTRL_BUF = 8 + 1024;
static const uint16_t DEVICE_ID_LEN = 1023;

// USB printer class request (USB_CLASS_PRINTER comes from usb_types_ch9.h)
static const uint8_t PRN_GET_DEVICE_ID = 0x00;

enum EvType : uint8_t { EV_NEW, EV_GONE };
struct Ev {
  EvType type;
  uint8_t addr;
  usb_device_handle_t hdl;
};

static QueueHandle_t s_evq;
static usb_host_client_handle_t s_client;

static SemaphoreHandle_t s_info_mtx;   // guards s_info and s_stats
static SemaphoreHandle_t s_io_mtx;     // one OUT transfer user at a time; teardown takes it too
static SemaphoreHandle_t s_job_mtx;    // one job at a time
static SemaphoreHandle_t s_out_done;
static SemaphoreHandle_t s_ctrl_done;
static StreamBufferHandle_t s_in_stream;

static volatile bool s_ready = false;
static volatile uint32_t s_generation = 0;

static usb_device_handle_t s_dev = nullptr;
static uint8_t s_intf = 0, s_alt = 0;
static uint8_t s_ep_out = 0, s_ep_in = 0;
static uint16_t s_mps_in = 64;

static usb_transfer_t *s_out_xfer = nullptr;
static usb_transfer_t *s_in_xfer = nullptr;
static usb_transfer_t *s_ctrl_xfer = nullptr;
static volatile bool s_out_inflight = false;
static volatile bool s_in_inflight = false;
static volatile bool s_in_enabled = false;

static PrinterInfo s_info;
static PrinterStats s_stats;

// ---------------------------------------------------------------- callbacks

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *) {
  Ev ev = {};
  if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
    ev.type = EV_NEW;
    ev.addr = msg->new_dev.address;
  } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
    ev.type = EV_GONE;
    ev.hdl = msg->dev_gone.dev_hdl;
  } else {
    return;
  }
  xQueueSend(s_evq, &ev, 0);
}

static void out_cb(usb_transfer_t *) {
  s_out_inflight = false;
  xSemaphoreGive(s_out_done);
}

static void ctrl_cb(usb_transfer_t *) { xSemaphoreGive(s_ctrl_done); }

static void in_cb(usb_transfer_t *t) {
  if (t->status == USB_TRANSFER_STATUS_COMPLETED) {
    if (t->actual_num_bytes > 0) {
      xStreamBufferSend(s_in_stream, t->data_buffer, t->actual_num_bytes, 0);
      // Keep listening straight away. A zero-length reply is re-armed by the
      // manager task instead, so a chatty device can't spin this task.
      if (s_ready && s_in_enabled && usb_host_transfer_submit(t) == ESP_OK) return;
    }
  } else if (t->status != USB_TRANSFER_STATUS_CANCELED &&
             t->status != USB_TRANSFER_STATUS_NO_DEVICE) {
    LOG("status endpoint error %d, no longer reading printer replies", (int)t->status);
    s_in_enabled = false;
  }
  s_in_inflight = false;
}

// -------------------------------------------------------------------- tasks

static void usb_lib_task(void *) {
  for (;;) {
    uint32_t flags = 0;
    usb_host_lib_handle_events(portMAX_DELAY, &flags);
    if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
  }
}

static void usb_client_task(void *) {
  for (;;) usb_host_client_handle_events(s_client, portMAX_DELAY);
}

// ----------------------------------------------------------------- helpers

static void str_desc_to_ascii(const usb_str_desc_t *d, char *out, size_t n) {
  out[0] = 0;
  if (!d || d->bLength < 2) return;
  size_t chars = (d->bLength - 2) / 2, j = 0;
  for (size_t i = 0; i < chars && j + 1 < n; i++) {
    uint16_t c = d->wData[i];
    out[j++] = (c >= 32 && c < 127) ? (char)c : '?';
  }
  out[j] = 0;
}

// Finds the printer-class interface. Prefers a bidirectional one (bulk IN
// and OUT) and the lowest alternate setting that has a bulk OUT endpoint.
static bool find_printer_interface(const usb_config_desc_t *cd) {
  const uint8_t *p = (const uint8_t *)cd;
  const size_t total = cd->wTotalLength;

  bool found = false;
  bool best_bidir = false;

  bool cur_is_prn = false;
  uint8_t cur_intf = 0, cur_alt = 0, cur_out = 0, cur_in = 0;
  uint16_t cur_mps_in = 64;

  auto commit = [&]() {
    if (!cur_is_prn || !cur_out) return;
    bool bidir = cur_in != 0;
    if (!found || (bidir && !best_bidir)) {
      found = true;
      best_bidir = bidir;
      s_intf = cur_intf;
      s_alt = cur_alt;
      s_ep_out = cur_out;
      s_ep_in = cur_in;
      s_mps_in = cur_mps_in;
    }
  };

  for (size_t off = 0; off + 2 <= total;) {
    uint8_t len = p[off], type = p[off + 1];
    if (len < 2 || off + len > total) break;
    if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE && len >= 9) {
      commit();
      cur_intf = p[off + 2];
      cur_alt = p[off + 3];
      cur_is_prn = p[off + 5] == USB_CLASS_PRINTER && p[off + 6] == 0x01;
      cur_out = cur_in = 0;
      cur_mps_in = 64;
    } else if (type == USB_B_DESCRIPTOR_TYPE_ENDPOINT && len >= 7 && cur_is_prn) {
      uint8_t addr = p[off + 2];
      uint8_t attr = p[off + 3] & 0x03;
      uint16_t mps = (p[off + 4] | (p[off + 5] << 8)) & 0x7ff;
      if (attr == USB_BM_ATTRIBUTES_XFER_BULK) {
        if (addr & 0x80) {
          if (!cur_in) { cur_in = addr; cur_mps_in = mps ? mps : 64; }
        } else if (!cur_out) {
          cur_out = addr;
        }
      }
    }
    off += len;
  }
  commit();
  return found;
}

// Blocking IN control transfer on endpoint 0. Only the manager task calls it.
static bool control_in(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                       uint16_t wIndex, uint16_t wLength, uint8_t *out, size_t *outLen) {
  usb_setup_packet_t *sp = (usb_setup_packet_t *)s_ctrl_xfer->data_buffer;
  sp->bmRequestType = bmRequestType;
  sp->bRequest = bRequest;
  sp->wValue = wValue;
  sp->wIndex = wIndex;
  sp->wLength = wLength;
  s_ctrl_xfer->num_bytes = sizeof(usb_setup_packet_t) + wLength;
  s_ctrl_xfer->device_handle = s_dev;
  s_ctrl_xfer->bEndpointAddress = 0;
  s_ctrl_xfer->callback = ctrl_cb;
  s_ctrl_xfer->context = nullptr;
  s_ctrl_xfer->timeout_ms = 0;

  xSemaphoreTake(s_ctrl_done, 0);
  if (usb_host_transfer_submit_control(s_client, s_ctrl_xfer) != ESP_OK) return false;
  // A printer that never answers would leave the transfer pending until it
  // is unplugged; that only costs us the device ID string.
  if (xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
    LOG("control request timed out");
    return false;
  }
  if (s_ctrl_xfer->status != USB_TRANSFER_STATUS_COMPLETED) return false;
  size_t n = s_ctrl_xfer->actual_num_bytes > (int)sizeof(usb_setup_packet_t)
                 ? s_ctrl_xfer->actual_num_bytes - sizeof(usb_setup_packet_t)
                 : 0;
  memcpy(out, s_ctrl_xfer->data_buffer + sizeof(usb_setup_packet_t), n);
  *outLen = n;
  return true;
}

static void read_device_id(char *out, size_t outSize) {
  out[0] = 0;
  static uint8_t buf[DEVICE_ID_LEN];
  size_t n = 0;
  // GET_DEVICE_ID: wValue = configuration index, wIndex = interface << 8 | alt
  if (!control_in(0xA1, PRN_GET_DEVICE_ID, 0, (uint16_t)((s_intf << 8) | s_alt),
                  DEVICE_ID_LEN, buf, &n) || n < 2) {
    LOG("printer did not return a device ID");
    return;
  }
  size_t len = ((size_t)buf[0] << 8) | buf[1];  // big-endian, includes these 2 bytes
  if (len < 2 || len > n) len = n;
  len -= 2;
  if (len >= outSize) len = outSize - 1;
  for (size_t i = 0; i < len; i++) {
    char c = (char)buf[2 + i];
    out[i] = (c >= 32 && c < 127) ? c : ' ';
  }
  out[len] = 0;
}

// True if the device ID's command-set field (CMD: or COMMAND SET:) names
// `lang`. Case-insensitive; the field may list several languages, e.g.
// "CMD:TSPL,ESC/POS;".
static bool id_lists_command(const char *id, const char *lang) {
  char up[sizeof(((PrinterInfo *)0)->deviceId)];
  size_t n = 0;
  for (; id[n] && n + 1 < sizeof up; n++) up[n] = toupper((unsigned char)id[n]);
  up[n] = 0;
  char want[32];
  size_t w = 0;
  for (; lang[w] && w + 1 < sizeof want; w++) want[w] = toupper((unsigned char)lang[w]);
  want[w] = 0;

  static const char *const keys[] = {"COMMAND SET:", "CMD:"};
  for (const char *key : keys) {
    for (const char *at = strstr(up, key); at; at = strstr(at + 1, key)) {
      // The key must start a field (or follow a space, as in "ACTIVE
      // COMMAND SET:"), so a model name ending in "...CMD" doesn't match.
      if (at != up && at[-1] != ';' && at[-1] != ' ') continue;
      const char *v = at + strlen(key);
      const char *end = strchr(v, ';');
      size_t len = end ? (size_t)(end - v) : strlen(v);
      char field[128];
      if (len >= sizeof field) len = sizeof field - 1;
      memcpy(field, v, len);
      field[len] = 0;
      if (strstr(field, want)) return true;
    }
  }
  return false;
}

static void arm_in() {
  if (!s_ready || !s_in_enabled || s_in_inflight || !s_in_xfer) return;
  s_in_xfer->num_bytes = s_in_xfer->data_buffer_size;  // multiple of the max packet size
  s_in_xfer->device_handle = s_dev;
  s_in_xfer->bEndpointAddress = s_ep_in;
  s_in_xfer->callback = in_cb;
  s_in_xfer->timeout_ms = 0;
  s_in_inflight = true;
  if (usb_host_transfer_submit(s_in_xfer) != ESP_OK) {
    s_in_inflight = false;
    s_in_enabled = false;
    LOG("could not start reading printer replies");
  }
}

// ---------------------------------------------------------- attach/detach

static void handle_new(uint8_t addr) {
  if (s_dev) {
    LOG("device %u ignored: a printer is already attached", addr);
    return;
  }
  usb_device_handle_t dev;
  if (usb_host_device_open(s_client, addr, &dev) != ESP_OK) {
    LOG("could not open device %u", addr);
    return;
  }
  const usb_device_desc_t *dd = nullptr;
  const usb_config_desc_t *cd = nullptr;
  usb_host_get_device_descriptor(dev, &dd);
  usb_host_get_active_config_descriptor(dev, &cd);
  LOG("device %u attached: %04x:%04x", addr, dd ? dd->idVendor : 0, dd ? dd->idProduct : 0);

  if (!cd || !find_printer_interface(cd)) {
    LOG("not a USB printer, ignoring it");
    usb_host_device_close(s_client, dev);
    return;
  }
  esp_err_t err = usb_host_interface_claim(s_client, dev, s_intf, s_alt);
  if (err != ESP_OK) {
    LOG("could not claim printer interface %u: %s", s_intf, esp_err_to_name(err));
    usb_host_device_close(s_client, dev);
    return;
  }
  s_dev = dev;

  if (!s_out_xfer) usb_host_transfer_alloc(OUT_CHUNK, 0, &s_out_xfer);
  if (!s_ctrl_xfer) usb_host_transfer_alloc(CTRL_BUF, 0, &s_ctrl_xfer);
  if (s_in_xfer) { usb_host_transfer_free(s_in_xfer); s_in_xfer = nullptr; }
  if (s_ep_in) usb_host_transfer_alloc((size_t)s_mps_in * 8, 0, &s_in_xfer);

  PrinterInfo pi = {};
  pi.connected = true;
  pi.vid = dd ? dd->idVendor : 0;
  pi.pid = dd ? dd->idProduct : 0;
  pi.interfaceNumber = s_intf;
  pi.bidirectional = s_ep_in != 0;
  usb_device_info_t di;
  if (usb_host_device_info(dev, &di) == ESP_OK) {
    str_desc_to_ascii(di.str_desc_manufacturer, pi.manufacturer, sizeof pi.manufacturer);
    str_desc_to_ascii(di.str_desc_product, pi.product, sizeof pi.product);
    str_desc_to_ascii(di.str_desc_serial_num, pi.serial, sizeof pi.serial);
  }
  read_device_id(pi.deviceId, sizeof pi.deviceId);
  pi.tspl = id_lists_command(pi.deviceId, "TSPL");

  xSemaphoreTake(s_info_mtx, portMAX_DELAY);
  s_info = pi;
  xSemaphoreGive(s_info_mtx);

  xStreamBufferReset(s_in_stream);
  s_in_enabled = s_in_xfer != nullptr;
  s_ready = true;
  s_generation = s_generation + 1;
  arm_in();

  LOG("printer ready: %s %s (serial %s), interface %u, OUT 0x%02x, IN 0x%02x",
      pi.manufacturer, pi.product, pi.serial, s_intf, s_ep_out, s_ep_in);
  if (pi.deviceId[0]) LOG("device ID: %s", pi.deviceId);
  LOG("TSPL test label %s", pi.tspl ? "available" : "not available (printer doesn't report TSPL)");
}

static void handle_gone(usb_device_handle_t hdl) {
  if (!s_dev || hdl != s_dev) return;
  LOG("printer removed");
  s_ready = false;
  s_in_enabled = false;

  // Cancel anything still queued so the callbacks run and writers return.
  if (s_ep_out) { usb_host_endpoint_halt(s_dev, s_ep_out); usb_host_endpoint_flush(s_dev, s_ep_out); }
  if (s_ep_in) { usb_host_endpoint_halt(s_dev, s_ep_in); usb_host_endpoint_flush(s_dev, s_ep_in); }

  xSemaphoreTake(s_io_mtx, portMAX_DELAY);  // waits for a writer to notice
  for (int i = 0; i < 100 && (s_in_inflight || s_out_inflight); i++) vTaskDelay(pdMS_TO_TICKS(10));

  usb_host_interface_release(s_client, s_dev, s_intf);
  usb_host_device_close(s_client, s_dev);
  s_dev = nullptr;
  if (s_in_inflight) {
    s_in_xfer = nullptr;  // still owned by the stack: leak rather than free in-flight memory
    LOG("status transfer did not finish");
  }
  if (s_out_inflight) {
    s_out_xfer = nullptr;
    s_out_inflight = false;
    LOG("print transfer did not finish");
  }
  xSemaphoreGive(s_io_mtx);

  xSemaphoreTake(s_info_mtx, portMAX_DELAY);
  s_info.connected = false;
  xSemaphoreGive(s_info_mtx);
  s_generation = s_generation + 1;
}

static void usb_mgr_task(void *) {
  for (;;) {
    Ev ev;
    if (xQueueReceive(s_evq, &ev, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (ev.type == EV_NEW) handle_new(ev.addr);
      else handle_gone(ev.hdl);
    }
    arm_in();  // re-arm after a zero-length reply
  }
}

// ------------------------------------------------------------------ public

namespace UsbPrinter {

void begin() {
  s_evq = xQueueCreate(8, sizeof(Ev));
  s_info_mtx = xSemaphoreCreateMutex();
  s_io_mtx = xSemaphoreCreateMutex();
  s_job_mtx = xSemaphoreCreateMutex();
  s_out_done = xSemaphoreCreateBinary();
  s_ctrl_done = xSemaphoreCreateBinary();
  s_in_stream = xStreamBufferCreate(4096, 1);

  usb_host_config_t host_cfg = {};
  host_cfg.skip_phy_setup = false;
  host_cfg.intr_flags = ESP_INTR_FLAG_LEVEL1;
  esp_err_t err = usb_host_install(&host_cfg);
  if (err != ESP_OK) {
    LOG("USB host install failed: %s", esp_err_to_name(err));
    return;
  }
  xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, nullptr, 10, nullptr, 0);

  usb_host_client_config_t client_cfg = {};
  client_cfg.is_synchronous = false;
  client_cfg.max_num_event_msg = 8;
  client_cfg.async.client_event_callback = client_event_cb;
  client_cfg.async.callback_arg = nullptr;
  err = usb_host_client_register(&client_cfg, &s_client);
  if (err != ESP_OK) {
    LOG("USB client register failed: %s", esp_err_to_name(err));
    return;
  }
  xTaskCreatePinnedToCore(usb_client_task, "usb_client", 4096, nullptr, 9, nullptr, 0);
  xTaskCreatePinnedToCore(usb_mgr_task, "usb_mgr", 4096, nullptr, 5, nullptr, 0);
  LOG("USB host started, waiting for the printer");
}

bool ready() { return s_ready; }
uint32_t generation() { return s_generation; }

PrinterInfo info() {
  xSemaphoreTake(s_info_mtx, portMAX_DELAY);
  PrinterInfo copy = s_info;
  xSemaphoreGive(s_info_mtx);
  return copy;
}

PrinterStats stats() {
  xSemaphoreTake(s_info_mtx, portMAX_DELAY);
  PrinterStats copy = s_stats;
  xSemaphoreGive(s_info_mtx);
  return copy;
}

bool lock(uint32_t timeoutMs) { return xSemaphoreTake(s_job_mtx, pdMS_TO_TICKS(timeoutMs)) == pdTRUE; }
void unlock() { xSemaphoreGive(s_job_mtx); }

bool write(const uint8_t *data, size_t len, uint32_t timeoutMs) {
  if (timeoutMs == 0) timeoutMs = USB_WRITE_TIMEOUT_MS;
  if (!s_ready) return false;
  xSemaphoreTake(s_io_mtx, portMAX_DELAY);
  bool ok = s_ready && s_out_xfer && !s_out_inflight;
  uint64_t sent = 0;
  while (ok && len) {
    if (!s_ready) { ok = false; break; }
    size_t n = len < OUT_CHUNK ? len : OUT_CHUNK;
    memcpy(s_out_xfer->data_buffer, data, n);
    s_out_xfer->num_bytes = n;
    s_out_xfer->device_handle = s_dev;
    s_out_xfer->bEndpointAddress = s_ep_out;
    s_out_xfer->callback = out_cb;
    s_out_xfer->timeout_ms = 0;
    xSemaphoreTake(s_out_done, 0);
    s_out_inflight = true;
    if (usb_host_transfer_submit(s_out_xfer) != ESP_OK) {
      s_out_inflight = false;
      ok = false;
      break;
    }
    if (xSemaphoreTake(s_out_done, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
      LOG("printer accepted no data for %lu s, abandoning the job", (unsigned long)(timeoutMs / 1000));
      usb_host_endpoint_halt(s_dev, s_ep_out);
      usb_host_endpoint_flush(s_dev, s_ep_out);
      xSemaphoreTake(s_out_done, pdMS_TO_TICKS(1000));
      usb_host_endpoint_clear(s_dev, s_ep_out);
      ok = false;
      break;
    }
    if (s_out_xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
      LOG("print transfer failed, status %d", (int)s_out_xfer->status);
      ok = false;
      break;
    }
    data += n;
    len -= n;
    sent += n;
  }
  xSemaphoreGive(s_io_mtx);

  xSemaphoreTake(s_info_mtx, portMAX_DELAY);
  s_stats.bytes += sent;
  xSemaphoreGive(s_info_mtx);
  return ok;
}

bool write(const char *text) { return write((const uint8_t *)text, strlen(text)); }

size_t readStatus(uint8_t *buf, size_t max, uint32_t waitMs) {
  return xStreamBufferReceive(s_in_stream, buf, max, pdMS_TO_TICKS(waitMs));
}

void clearStatus() { xStreamBufferReset(s_in_stream); }

void noteJob(bool ok) {
  xSemaphoreTake(s_info_mtx, portMAX_DELAY);
  if (ok) s_stats.jobs++;
  else s_stats.failedJobs++;
  s_stats.lastJobMillis = millis();
  if (s_stats.lastJobMillis == 0) s_stats.lastJobMillis = 1;
  xSemaphoreGive(s_info_mtx);
}

int deviceCount() {
  usb_host_lib_info_t li;
  if (usb_host_lib_info(&li) != ESP_OK) return -1;
  return li.num_devices;
}

}  // namespace UsbPrinter
