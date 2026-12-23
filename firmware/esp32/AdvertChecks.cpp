// SPDX-License-Identifier: Apache-2.0
#if defined(ARDUINO_ARCH_ESP32) && defined(MESHCORE_ONCHIP)
#include <Arduino.h>
#include "AdvertChecks.h"

namespace onchip {
namespace {
AdvertChecks checks;
TaskHandle_t worker = nullptr;

void verifyAdverts(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    while (checks.verifyNext()) vTaskDelay(1);
  }
}
}

bool beginAdvertChecks() {
  return worker || xTaskCreatePinnedToCore(verifyAdverts, "mesh-adverts", 6144, nullptr,
                                           1, &worker, 0) == pdPASS;
}

AdvertChecks::Result checkAdvert(const uint8_t *message, size_t size, const uint8_t *signature) {
  if (!worker) return AdvertChecks::Busy;
  auto result = checks.request(message, size, signature, millis());
  if (result == AdvertChecks::Submitted) {
    xTaskNotifyGive(worker);
    return AdvertChecks::Pending;
  }
  return result;
}
} // namespace onchip
#endif
