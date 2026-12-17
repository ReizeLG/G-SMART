#pragma once
#include "image_ocr.h"
#include <Arduino.h>
#include <cstring>
#include <esp_partition.h>
#include <esp_heap_caps.h>
#include "pico_pins.h"

static char picoLog[4096];
static size_t picoLogNext = 0, picoLogSize = 0;
static bool pending = false, timedOut = false, sawCR = false;
static uint32_t sentAt = 0;
static size_t matched = 0;

static void logPicoByte(char c) {
  if (static_cast<uint8_t>(c) < 32 && c != '\r' && c != '\n' && c != '\t') return;
  picoLog[picoLogNext] = c;
  picoLogNext = (picoLogNext + 1) % sizeof(picoLog);
  if (picoLogSize < sizeof(picoLog)) ++picoLogSize;
}
static void logPicoText(const char* s) { while (*s) logPicoByte(*s++); }

static void printMemoryInfo() {
  char line[128];
  snprintf(line, sizeof(line), "Memory: free internal RAM=%lu bytes; free PSRAM=%lu of %lu bytes\n",
           static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned long>(ESP.getFreePsram()),
           static_cast<unsigned long>(ESP.getPsramSize()));
  Serial.print(line);
  logPicoText(line);
}

static void printPicoInfo() {
  char line[160];
  const auto print = [&](const char* text) {
    Serial.print(text);
    logPicoText(text);
  };
  snprintf(line, sizeof(line), "Serial2: %lu baud, RX=GPIO%d (Mini B pin 12), TX=GPIO%d (pin 13), 8N1\n",
           static_cast<unsigned long>(Serial2.baudRate()), picoLink::uartRx, picoLink::uartTx);
  print(line);
  snprintf(line, sizeof(line), "SPI3 slave mode %d: CS=GPIO%d (pin 6), SCLK=GPIO%d (pin 7), MOSI=GPIO%d (pin 8), MISO=GPIO%d (pin 9)\n",
           picoLink::spiMode, picoLink::spiCs, picoLink::spiSclk, picoLink::spiMosi, picoLink::spiMiso);
  print(line);
  snprintf(line, sizeof(line), "READY=GPIO%d (Mini B pin 14, GPIO1_D2 / Linux GPIO 58); master start clock=%lu Hz\n",
           int(picoLink::ready), picoLink::spiMasterStartHz);
  print(line);
  print("GND: ESP32 GND to Mini B pin 2; separate USB power\n");
  snprintf(line, sizeof(line), "Flash: %lu bytes; PSRAM: %s\n",
           static_cast<unsigned long>(ESP.getFlashChipSize()), ESP.getPsramSize() ? "present" : "not detected");
  print(line);
  print("Partition table: label type subtype offset size\n");
  for (auto it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
       it; it = esp_partition_next(it)) {
    const auto* part = esp_partition_get(it);
    snprintf(line, sizeof(line), "%-16s 0x%02x 0x%02x 0x%08lx 0x%08lx\n", part->label,
             unsigned(part->type), unsigned(part->subtype),
             static_cast<unsigned long>(part->address), static_cast<unsigned long>(part->size));
    print(line);
  }
  print("Firmware built: " __DATE__ " " __TIME__ "\n");
}

static const char* sendPicoCommand(const char* command, size_t count) {
  if (count == 4 && memcmp(command, "info", 4) == 0) {
    printPicoInfo();
    printMemoryInfo();
    return nullptr;
  }
  if (imageOcr::busy()) return "Image upload/OCR owns UART or is cooling down.";
  const bool ocr = count == 3 && memcmp(command, "ocr", 3) == 0;
  if (ocr && pending) return "OCR already running; wait for <END>.";
  if (Serial2.availableForWrite() < static_cast<int>(count + 1)) return "UART transmit busy; retry the command.";
  Serial2.write(reinterpret_cast<const uint8_t*>(command), count);
  Serial2.write('\n');
  logPicoText("\n> ");
  for (size_t i = 0; i < count; ++i) logPicoByte(command[i]);
  logPicoByte('\n');
  if (ocr) {
    pending = true;
    timedOut = false;
    sentAt = millis();
    matched = 0;
    sawCR = false;
  }
  return nullptr;
}

// Bounded work per loop keeps the dashboard responsive.
static void servicePicoUart() {
  static char command[64];
  static size_t count = 0;
  static bool tooLong = false;
  static constexpr char marker[] = "<END>";

  for (unsigned i = 0; i < 256 && !imageOcr::ownsUart() && Serial2.available() && Serial.availableForWrite() > 0; ++i) {
    const char c = static_cast<char>(Serial2.read());
    Serial.write(static_cast<uint8_t>(c));
    logPicoByte(c);
    if (!pending) continue;
    if (matched == sizeof(marker) - 1 && c == '\n') {
      pending = false;
      matched = 0;
      sawCR = false;
    } else if (matched == sizeof(marker) - 1 && c == '\r' && !sawCR) {
      sawCR = true;
    } else {
      // Also accept a marker appended to a final text line without a newline.
      sawCR = false;
      if (matched < sizeof(marker) - 1 && c == marker[matched]) ++matched;
      else matched = c == marker[0] ? 1 : 0;
    }
  }

  if (pending && !timedOut && millis() - sentAt >= 120000UL) {
    timedOut = true;
    logPicoText("\nOCR timeout: no <END> within 120 s. Still waiting for the Mini B.\n");
    Serial.println("\nOCR timeout: no <END> within 120 s. Waiting for the Mini B to finish; if it stopped, restart its script and reset the ESP32.");
  }

  for (unsigned i = 0; i < 64 && Serial.available(); ++i) {
    const char c = static_cast<char>(Serial.read());
    if (c != '\r' && c != '\n') {
      if (count < sizeof(command) - 1) command[count++] = c;
      else tooLong = true;
      continue;
    }
    if (tooLong) Serial.println("Command too long (63 bytes max).");
    else if (count) {
      const char* error = sendPicoCommand(command, count);
      if (error) Serial.println(error);
    }
    count = 0;
    tooLong = false;
  }
}
