// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "RoleStorage.h"
#ifdef ARDUINO_ARCH_ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

namespace onchip {
// Dispatch lends a private PSRAM snapshot to a short-lived storage task.
// Only teardown and explicit saves wait. A periodic poll never waits.
template<class Snapshot> class CheckpointTask {
  Snapshot *pending_ = nullptr;
  bool saved_ = false;
#ifdef ARDUINO_ARCH_ESP32
  SemaphoreHandle_t done_ = nullptr;
  static void run(void *arg) {
    auto *task = static_cast<CheckpointTask *>(arg);
    task->saved_ = task->pending_->write();
    xSemaphoreGive(task->done_);
    vTaskDelete(nullptr);
  }
#endif
public:
  CheckpointTask() = default;
  CheckpointTask(const CheckpointTask &) = delete;
  CheckpointTask &operator=(const CheckpointTask &) = delete;
  ~CheckpointTask() { finish(true, [](const Snapshot &, bool) {}); }
  bool busy() const { return pending_ != nullptr; }

  // Takes ownership on success or failure.
  bool start(Snapshot *snapshot) {
    if (!snapshot) return false;
    if (busy()) { releaseRoleStorage(snapshot); return false; }
    pending_ = snapshot;
#ifdef ARDUINO_ARCH_ESP32
    done_ = xSemaphoreCreateBinary();
    if (!done_ || xTaskCreatePinnedToCore(run, "mesh-checkpoint", 8192, this, 1,
                                          nullptr, 0) != pdPASS) {
      if (done_) vSemaphoreDelete(done_);
      done_ = nullptr;
      releaseRoleStorage(pending_);
      return false;
    }
#else
    saved_ = snapshot->write();
#endif
    return true;
  }

  template<class Apply> void finish(bool wait, Apply apply) {
    if (!pending_) return;
#ifdef ARDUINO_ARCH_ESP32
    if (xSemaphoreTake(done_, wait ? portMAX_DELAY : 0) != pdTRUE) return;
    vSemaphoreDelete(done_);
    done_ = nullptr;
#else
    (void)wait;
#endif
    apply(*pending_, saved_);
    releaseRoleStorage(pending_);
  }
};
} // namespace onchip
