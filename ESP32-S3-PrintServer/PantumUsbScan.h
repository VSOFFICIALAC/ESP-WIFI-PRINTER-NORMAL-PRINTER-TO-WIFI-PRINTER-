#pragma once

#include <Arduino.h>
#include <WebServer.h>
#include <esp_heap_caps.h>
#include <miniz.h>
#include <usb/usb_host.h>

// Pantum M6500 (232b:0e20), flatbed, A4, 300 dpi, 24-bit color.
// The ASP message fields are big endian.
class PantumUsbScan {
 public:
  static constexpr uint32_t Width = 2550;
  static constexpr uint32_t Height = 3510;
  static constexpr size_t RowBytes = Width * 3;
  using RowSink = bool (*)(void *, uint8_t *, size_t);

  // Called by the same loop task that runs the scan handler, including between jobs.
  void poll() {
    if (!client_) return;
    usb_host_client_handle_events(client_, 0);
    if (deviceGone_ || !address_) close();
  }

  bool open(uint8_t address) {
    poll();
    // End each ASP session, but retain both USB pipes and their data toggles
    // while this Pantum is attached. Reclaiming resets only the host's side.
    if (transfer_ && address_ == address && !deviceGone_ && !pending_ && !sessionOpen_
        && bufferedAt_ == bufferedBytes_) {
      firstBandLines_ = 0;
      bufferedAt_ = bufferedBytes_ = 0;
      return true;
    }
    if (!close()) return false;
    usb_host_client_config_t config = {};
    config.max_num_event_msg = 8;
    config.async.client_event_callback = deviceEvent;
    config.async.callback_arg = this;
    esp_err_t err = usb_host_client_register(&config, &client_);
    if (err == ESP_OK) err = usb_host_device_open(client_, address, &device_);
    if (err == ESP_OK) {
      err = usb_host_interface_claim(client_, device_, Interface, 0);
      claimed_ = err == ESP_OK;
    }
    if (err == ESP_OK) err = usb_host_transfer_alloc(BufferBytes, 0, &transfer_);
    if (err != ESP_OK) {
      Serial.printf("[Scan] Open scanner interface failed: %s\n", esp_err_to_name(err));
      close();
      return false;
    }
    address_ = address;
    return true;
  }

  bool start() {
    static const uint8_t settings[] = {
      0,0,0,24, 0,0,0,100, 0,0,0,100, 0,0,1,44,
      0,0,0,1, 0,0,0,1, 0,0,0,1, 0,0,0,1,
      0,0,0,100, 0,0,0,0, 0,0,0,8, 0,0,0,0,
      0,0,0,0, 0,0,0,0, 0,0,1,0, 0,0,0,14,
      0,0,0,0, 0,0,0,0, 0,0,4,145, 0,0,3,82,
      0,0,0,0, 0,0,0,0, 0,0,5,192, 0,0,3,96, 0,0,0,1
    };
    // A new request can arrive while the carriage is still returning home.
    if (needsSettle_) {
      const uint32_t elapsed = millis() - closedAt_;
      if (elapsed < SettleMs) delay(SettleMs - elapsed);
      needsSettle_ = false;
    }
    notices_ = 0;
    startupStartedMs_ = millis();
    startupActive_ = true;
    stage_ = "sending the scanner session request";
    const bool started = startSession(settings, sizeof(settings)) && readBand(0, firstBandLines_);
    startupActive_ = false;
    Serial.printf("[Scan] Startup %s after %lu ms (%s)\n", started ? "ready" : "failed",
                  (unsigned long)(millis() - startupStartedMs_), stage_);
    return started;
  }

  const char *stage() const { return stage_; }
  bool disconnected() const { return deviceGone_; }
  unsigned notices() const { return notices_; }

  bool startSession(const uint8_t *settings, uint8_t settingsLength) {
    if (!command(0, 3)) return false;
    // The printer may already display Scanning even if its reply is lost.
    sessionOpen_ = true;
    stage_ = "waiting for the Pantum to acknowledge the scanner session";
    if (!reply(0)) return false;
    stage_ = "configuring the scan";
    if (!(command(8) && reply(8)
        && command(6) && replyWithSettings(6)
        && command(7, 0, settings, settingsLength) && reply(7)
        && command(6) && replyWithSettings(6))) return false;
    stage_ = "preparing the scanner";
    if (!command(21)) return false;
    // The Windows USB trace leaves 276 ms between ASP 21 and ASP 2.
    delay(280);
    stage_ = "waiting for the scan command to be accepted";
    if (!command(2) || !reply(2, 90000) || !replyWithSettings(9, 90000)) return false;
    stage_ = "waiting for the Pantum to start moving";
    if (!reply(10, 90000)) return false;
    stage_ = "waiting for the image to start";
    if (!reply(11, 90000)) return false;
    stage_ = "waiting for the first image band";
    return true;
  }

  bool stream(uint8_t *row, RowSink sink, void *context) {
    uint32_t y = 0;
    bool delivered = true;
    while (y < Height) {
      uint32_t lines = firstBandLines_;
      if (y != 0 && !readBand(y, lines)) return false;
      for (uint32_t line = 0; line < lines; ++line) {
        if (!readBytes(row, UsbRowBytes)) return false;
        // Drain the scan if the browser leaves so the next request can start cleanly.
        if (delivered && !sink(context, row, RowBytes)) delivered = false;
      }
      y += lines;
    }
    return reply(14) && reply(13) && reply(12) && delivered;
  }

  static constexpr size_t UsbRowBytes = 2560 * 3;


  bool finish() {
    if (!sessionOpen_) return true;
    sessionOpen_ = false;
    const bool closed = !deviceGone_ && command(1) && reply(1);
    closedAt_ = millis();
    needsSettle_ = true;
    return closed;
  }

  bool close() {
    address_ = 0;
    if (pending_ && !waitForTransfer(1000)) return false;
    if (transfer_) {
      if (usb_host_transfer_free(transfer_) != ESP_OK) return false;
      transfer_ = nullptr;
    }
    if (claimed_) {
      if (usb_host_interface_release(client_, device_, Interface) != ESP_OK) return false;
      claimed_ = false;
    }
    if (device_) {
      if (usb_host_device_close(client_, device_) != ESP_OK) return false;
      device_ = nullptr;
    }
    if (client_) {
      if (usb_host_client_deregister(client_) != ESP_OK) return false;
      client_ = nullptr;
    }
    deviceGone_ = sessionOpen_ = false;
    firstBandLines_ = 0;
    bufferedAt_ = bufferedBytes_ = 0;
    return true;
  }

 private:
  static constexpr uint8_t Interface = 1;
  static constexpr uint8_t BulkOut = 0x02;
  static constexpr uint8_t BulkIn = 0x82;
  static constexpr size_t PacketBytes = 64;
  static constexpr size_t BufferBytes = 4096;
  static constexpr uint32_t PixelsPerUsbRow = UsbRowBytes / 3;
  static constexpr uint32_t StartupBudgetMs = 120000;
  static constexpr uint32_t SettleMs = 3000;
  uint32_t closedAt_ = 0;
  bool needsSettle_ = false;
  unsigned notices_ = 0;
  usb_host_client_handle_t client_ = nullptr;
  usb_device_handle_t device_ = nullptr;
  usb_transfer_t *transfer_ = nullptr;
  uint8_t address_ = 0;
  bool claimed_ = false;
  bool pending_ = false;
  bool deviceGone_ = false;
  bool sessionOpen_ = false;
  bool startupActive_ = false;
  uint32_t startupStartedMs_ = 0;
  uint32_t firstBandLines_ = 0;
  const char *stage_ = "opening USB interface 1";
  size_t bufferedAt_ = 0;
  size_t bufferedBytes_ = 0;
  uint8_t readBuffer_[BufferBytes];

  bool readBand(uint32_t y, uint32_t &lines) {
    uint8_t frame[32], band[24];
    if (!readFrame(frame, 45000) || readBe(frame + 4) != 5 || !readBytes(band, sizeof(band))) {
      Serial.printf("[Scan] Image frame failed at row %lu\n", (unsigned long)y);
      return false;
    }
    lines = readBe(band + 8);
    const bool valid = readBe(band) == 14 && readBe(band + 4) == y && lines && lines <= Height - y
        && readBe(band + 12) == 3 && readBe(band + 16) == PixelsPerUsbRow
        && readBe(band + 20) == PixelsPerUsbRow
        && readBe(frame + 20) == sizeof(band) + lines * UsbRowBytes;
    if (!valid) Serial.printf("[Scan] Unexpected band at row %lu\n", (unsigned long)y);
    return valid;
  }

  static uint32_t readBe(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  }


  static void deviceEvent(const usb_host_client_event_msg_t *event, void *context) {
    auto &scan = *static_cast<PantumUsbScan *>(context);
    if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
        event->dev_gone.dev_hdl == scan.device_) scan.deviceGone_ = true;
  }

  static void transferDone(usb_transfer_t *transfer) {
    static_cast<PantumUsbScan *>(transfer->context)->pending_ = false;
  }

  bool waitForTransfer(uint32_t timeoutMs) {
    const uint32_t startMs = millis();
    while (pending_) {
      usb_host_client_handle_events(client_, pdMS_TO_TICKS(10));
      if (pending_ && millis() - startMs >= timeoutMs) return false;
    }
    return true;
  }

  bool exchange(uint8_t endpoint, size_t bytes, uint32_t timeoutMs) {
    if (deviceGone_ || pending_) return false;
    if (startupActive_) {
      const uint32_t elapsed = millis() - startupStartedMs_;
      if (elapsed >= StartupBudgetMs) return false;
      timeoutMs = min(timeoutMs, StartupBudgetMs - elapsed);
    }
    transfer_->device_handle = device_;
    transfer_->bEndpointAddress = endpoint;
    transfer_->num_bytes = bytes;
    transfer_->actual_num_bytes = 0;
    transfer_->flags = 0;
    transfer_->callback = transferDone;
    transfer_->context = this;
    const esp_err_t err = usb_host_transfer_submit(transfer_);
    if (err != ESP_OK) {
      Serial.printf("[Scan] Submit EP %02x: %s\n", endpoint, esp_err_to_name(err));
      return false;
    }
    pending_ = true;
    if (!waitForTransfer(timeoutMs)) {
      Serial.printf("[Scan] Timeout on EP %02x\n", endpoint);
      usb_host_endpoint_halt(device_, endpoint);
      usb_host_endpoint_flush(device_, endpoint);
      if (waitForTransfer(1000)) usb_host_endpoint_clear(device_, endpoint);
      return false;
    }
    if (transfer_->status != USB_TRANSFER_STATUS_COMPLETED) {
      if (transfer_->status == USB_TRANSFER_STATUS_NO_DEVICE) deviceGone_ = true;
      Serial.printf("[Scan] EP %02x transfer status %d\n", endpoint, transfer_->status);
      return false;
    }
    return true;
  }

  bool command(uint8_t code, uint8_t value = 0, const uint8_t *body = nullptr, uint8_t length = 0) {
    if (pending_ || !transfer_) return false;
    uint8_t *frame = transfer_->data_buffer;
    memset(frame, 0, 32);
    memcpy(frame, "ASP\x01", 4);
    frame[7] = code;
    frame[11] = value;
    frame[23] = length;
    if (length) memcpy(frame + 32, body, length);
    const size_t total = 32 + length;
    Serial.printf("[Scan] Send ASP %u\n", code);
    return exchange(BulkOut, total, 5000) && size_t(transfer_->actual_num_bytes) == total;
  }

  bool readBytes(uint8_t *output, size_t bytes, uint32_t timeoutMs = 10000) {
    unsigned empty = 0;
    while (bytes) {
      if (bufferedAt_ == bufferedBytes_) {
        const size_t rounded = ((bytes + PacketBytes - 1) / PacketBytes) * PacketBytes;
        const size_t ask = min(rounded, BufferBytes);
        if (!exchange(BulkIn, ask, timeoutMs)) return false;
        bufferedAt_ = 0;
        bufferedBytes_ = transfer_->actual_num_bytes;
        if (!bufferedBytes_ && ++empty > 3) return false;
        memcpy(readBuffer_, transfer_->data_buffer, bufferedBytes_);
      }
      const size_t count = min(bytes, bufferedBytes_ - bufferedAt_);
      memcpy(output, readBuffer_ + bufferedAt_, count);
      bufferedAt_ += count;
      output += count;
      bytes -= count;
    }
    return true;
  }

  bool readFrame(uint8_t (&frame)[32], uint32_t timeoutMs) {
    if (!readBytes(frame, sizeof(frame), timeoutMs)) return false;
    if (memcmp(frame, "ASP\x01", 4) == 0 && readBe(frame + 8) == 0) return true;
    Serial.printf("[Scan] Invalid ASP frame %02x %02x %02x %02x, status %lu\n",
                  frame[0], frame[1], frame[2], frame[3], (unsigned long)readBe(frame + 8));
    return false;
  }

  bool reply(uint8_t code, uint32_t timeoutMs = 10000) {
    uint8_t frame[32];
    const uint32_t started = millis();
    unsigned notices = 0;
    for (uint32_t elapsed = 0; elapsed < timeoutMs; elapsed = millis() - started) {
      if (!readFrame(frame, timeoutMs - elapsed)) return false;
      const uint32_t received = readBe(frame + 4);
      const uint32_t payload = readBe(frame + 20);
      if (received == code && payload == 0) return true;
      // A full-speed scan can report an interim status before the image-ready frames.
      if ((code == 10 || code == 11 || code == 1) && received == 4 && ++notices <= 16 && payload <= 256) {
        if (startupActive_) ++notices_;
        Serial.printf("[Scan] ASP 4 before %u: fields %lu %lu %lu, payload %lu\n", code,
                      (unsigned long)readBe(frame + 12), (unsigned long)readBe(frame + 16),
                      (unsigned long)readBe(frame + 24), (unsigned long)payload);
        uint8_t status[256];
        if (payload && !readBytes(status, payload)) return false;
        continue;
      }
      Serial.printf("[Scan] Expected ASP %u, received %lu\n", code, (unsigned long)received);
      return false;
    }
    return false;
  }

  bool replyWithSettings(uint8_t code, uint32_t timeoutMs = 10000) {
    uint8_t frame[32], settings[100];
    if (!readFrame(frame, timeoutMs)) return false;
    return readBe(frame + 4) == code && readBe(frame + 20) == sizeof(settings)
        && readBytes(settings, sizeof(settings), timeoutMs);
  }
};

// PDF object 5 streams DEFLATE through HTTP chunks; object 6 records its final size.
struct PantumScanPdf {
  explicit PantumScanPdf(WebServer &server) : server(server) {}
  ~PantumScanPdf() { free(compressor); }
  String prefix;
  WebServer &server;
  tdefl_compressor *compressor = nullptr;
  size_t compressedBytes = 0;
  unsigned long offsets[6] = {};

  bool prepare() {
    compressor = static_cast<tdefl_compressor *>(
        heap_caps_malloc(sizeof(tdefl_compressor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!prefix.reserve(700)) return false;
    if (compressor &&
        tdefl_init(compressor, writeCompressed, this, TDEFL_WRITE_ZLIB_HEADER | 16) != TDEFL_STATUS_OKAY) return false;
    prefix = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
    offsets[0] = prefix.length();
    prefix += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    offsets[1] = prefix.length();
    prefix += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    offsets[2] = prefix.length();
    prefix += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595.276 841.890] "
              "/Resources << /XObject << /Scan 5 0 R >> >> /Contents 4 0 R >>\nendobj\n";
    const char drawing[] = "q\n595.276 0 0 841.890 0 0 cm\n/Scan Do\nQ\n";
    offsets[3] = prefix.length();
    prefix += "4 0 obj\n<< /Length " + String(sizeof(drawing) - 1) + " >>\nstream\n";
    prefix += drawing;
    prefix += "endstream\nendobj\n";
    offsets[4] = prefix.length();
    prefix += "5 0 obj\n<< /Type /XObject /Subtype /Image /Width " + String(PantumUsbScan::Width);
    prefix += " /Height " + String(PantumUsbScan::Height);
    prefix += " /ColorSpace /DeviceRGB /BitsPerComponent 8";
    if (compressor) {
      prefix += " /Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors 3 /BitsPerComponent 8 /Columns ";
      prefix += String(PantumUsbScan::Width);
      prefix += " >>";
    }
    prefix += " /Length 6 0 R >>\nstream\n";
    return true;
  }

  static bool writeRow(void *context, uint8_t *row, size_t size) {
    auto &pdf = *static_cast<PantumScanPdf *>(context);
    if (!pdf.server.client().connected()) return false;
    if (!pdf.compressor) return writeCompressed(row, size, context);
    const uint8_t subFilter = 1;
    for (size_t i = size; i-- > 3;) row[i] -= row[i - 3];
    return tdefl_compress_buffer(pdf.compressor, &subFilter, 1, TDEFL_NO_FLUSH) == TDEFL_STATUS_OKAY &&
           tdefl_compress_buffer(pdf.compressor, row, size, TDEFL_NO_FLUSH) == TDEFL_STATUS_OKAY;
  }

  bool finish() {
    if (compressor && tdefl_compress_buffer(compressor, nullptr, 0, TDEFL_FINISH) != TDEFL_STATUS_DONE) return false;
    String suffix = "\nendstream\nendobj\n";
    offsets[5] = prefix.length() + compressedBytes + suffix.length();
    suffix += "6 0 obj\n" + String(compressedBytes) + "\nendobj\n";
    const unsigned long xref = prefix.length() + compressedBytes + suffix.length();
    suffix += "xref\n0 7\n0000000000 65535 f \n";
    char entry[24];
    for (unsigned long position : offsets) {
      snprintf(entry, sizeof(entry), "%010lu 00000 n \n", position);
      suffix += entry;
    }
    suffix += "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n" + String(xref) + "\n%%EOF\n";
    server.chunkWrite(suffix.c_str(), suffix.length());
    return server.client().connected();
  }

  static mz_bool writeCompressed(const void *data, int bytes, void *context) {
    auto &pdf = *static_cast<PantumScanPdf *>(context);
    if (bytes <= 0) return MZ_TRUE;
    pdf.server.chunkWrite(static_cast<const char *>(data), bytes);
    pdf.compressedBytes += size_t(bytes);
    return pdf.server.client().connected() ? MZ_TRUE : MZ_FALSE;
  }
};
