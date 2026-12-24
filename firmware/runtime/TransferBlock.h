// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <cstddef>
#include <memory>
#include <new>
#ifdef ARDUINO_ARCH_ESP32
#include <esp_heap_caps.h>
#endif

namespace onchip {
constexpr size_t TransferCell = 48, TransferCells = 64;
constexpr size_t TransferBytes = TransferCells * TransferCell;
static_assert(TransferBytes % 256 == 0, "Flush whole flash pages except at EOF");
constexpr uint32_t TransferIdleMs = 120000;

// Allocate only while assembling a block. The cursor in the journal never
// includes these bytes. Time comparisons must survive millis() wrapping.
struct TransferBlock {
  struct Free {
    void operator()(uint8_t *p) const {
      volatile uint8_t *v = p;
      for (size_t i = 0; i < TransferBytes; ++i) v[i] = 0;
#ifdef ARDUINO_ARCH_ESP32
      heap_caps_free(p);
#else
      delete[] p;
#endif
    }
  };
  std::unique_ptr<uint8_t[], Free> bytes;
  size_t used = 0;
  uint32_t touched = 0;
  bool acquire(uint32_t now) {
    touched = now;
    if (!bytes) {
#ifdef ARDUINO_ARCH_ESP32
      bytes.reset(static_cast<uint8_t *>(heap_caps_malloc(TransferBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
#else
      bytes.reset(new (std::nothrow) uint8_t[TransferBytes]);
#endif
    }
    return bool(bytes);
  }
  void expire(uint32_t now) {
    if (bytes && uint32_t(now - touched) >= TransferIdleMs) clear();
  }
  void clear() { bytes.reset(); used = 0; }
};
} // namespace onchip
