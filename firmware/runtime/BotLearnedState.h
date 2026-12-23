// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "DeploymentFile.h"
#include "ContactRefresh.h"
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST)
#include "CheckpointTask.h"
#endif
#include <Utils.h>
#include <Packet.h>
#include <cstring>

namespace onchip {
// Dispatcher-owned cache. Operator policies and flood cooldowns have separate authorities.
class BotLearnedState {
public:
  static constexpr uint32_t CheckpointMs = ContactRefresh::NormalMs, ContactSeconds = 7 * 86400,
                            RouteSeconds = ContactSeconds, FreshRouteSeconds = 600;
  struct Entry {
    uint8_t key[32]{}, advert[255]{}, advertSize = 0;
    uint8_t route[MAX_PATH_SIZE]{}, routeLength = 0xff, scope = 0;
    uint32_t acceptedUtc = 0, heardUtc = 0, routeUtc = 0;
  };
  struct Snapshot {
    uint32_t magic = 0x424c5331, version = 1, sequence = 0;
    uint8_t owner[32]{};
    uint32_t frequency = 0, bandwidth = 0;
    uint8_t sf = 0, cr = 0;
    Entry entries[16]{};
    uint8_t digest[32]{};
  } data{};
  bool dirty = false, failed = false;
  uint32_t changedAt = 0, attemptedAt = 0, writes = 0, restored = 0, rejected = 0, saveMs = 0;
private:
  unsigned slot_ = 1;
  uint32_t sequence_ = 0;
  uint8_t owner_[32]{};
  bool attempted_ = false, refreshOnly_ = false;
  static const char *path(unsigned slot) {
    return slot ? "/command-bot/learned-1" : "/command-bot/learned-0";
  }
  static void digest(Snapshot &snapshot) {
    mesh::Utils::sha256(snapshot.digest, 32, reinterpret_cast<const uint8_t *>(&snapshot),
                       offsetof(Snapshot, digest));
  }
  static bool valid(const Snapshot &snapshot, const uint8_t owner[32]) {
    uint8_t hash[32];
    mesh::Utils::sha256(hash, 32, reinterpret_cast<const uint8_t *>(&snapshot),
                       offsetof(Snapshot, digest));
    if (snapshot.magic != 0x424c5331 || snapshot.version != 1 ||
        memcmp(snapshot.owner, owner, 32) || memcmp(snapshot.digest, hash, 32)) return false;
    for (const auto &entry : snapshot.entries)
      if ((entry.routeLength != 0xff && !mesh::Packet::isValidPathLen(entry.routeLength)) ||
          entry.scope > 2) return false;
    return true;
  }
  static bool writeSnapshot(unsigned slot, const Snapshot &snapshot) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(&snapshot);
    return writeDeploymentBlock(path(slot), 0, bytes, sizeof(snapshot)) &&
           verifyDeploymentBlock(path(slot), 0, bytes, sizeof(snapshot));
  }
  bool completed(unsigned target, bool written, uint32_t elapsed) {
    saveMs = elapsed;
    failed = !written;
    if (!written) { dirty = true; return false; }
    slot_ = target; ++writes; attempted_ = false;
    return true;
  }
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST)
  struct Checkpoint {
    Snapshot snapshot;
    unsigned target;
    uint32_t elapsed;
    bool write() {
      const uint32_t start = millis();
      const bool ok = writeSnapshot(target, snapshot);
      elapsed = millis() - start;
      return ok;
    }
  };
  CheckpointTask<Checkpoint> writer_;
#endif
  bool read(const char *name, Snapshot &snapshot, const uint8_t owner[32]) {
    auto file = SPIFFS.open(name, "r");
    return file && file.size() == sizeof(snapshot) &&
        file.read(reinterpret_cast<uint8_t *>(&snapshot), sizeof(snapshot)) == sizeof(snapshot) &&
        valid(snapshot, owner);
  }
public:
  void load(const uint8_t owner[32]) {
    finish(true);
    memcpy(owner_, owner, 32);
    data = {};
    const bool first = read(path(0), data, owner_);
    const uint32_t firstSequence = first ? data.sequence : 0;
    const bool second = read(path(1), data, owner_);
    rejected = (SPIFFS.exists(path(0)) && !first) + (SPIFFS.exists(path(1)) && !second);
    if (second && (!first || int32_t(data.sequence - firstSequence) > 0)) slot_ = 1;
    else if (first && read(path(0), data, owner_)) slot_ = 0;
    else data = {};
    sequence_ = data.sequence; memcpy(data.owner, owner_, 32);
    failed = false;
  }
  void changed(uint32_t now, bool refresh = false) {
    if (!dirty) {
      dirty = true; changedAt = now; refreshOnly_ = refresh;
    } else if (refreshOnly_ && !refresh && now - changedAt < ContactRefresh::RefreshMs - CheckpointMs) {
      changedAt = now; refreshOnly_ = false;
    }
  }
  uint32_t interval() const {
    return refreshOnly_ && dirty && !attempted_ ? ContactRefresh::RefreshMs : CheckpointMs;
  }
  uint32_t wait(uint32_t now, bool deploying = false) const {
    if (!dirty) return UINT32_MAX;
    const uint32_t elapsed = now - (attempted_ ? attemptedAt : changedAt);
    const uint32_t due = interval() + (deploying ? 30000 : 0);
    return elapsed >= due ? 0 : due - elapsed;
  }
  void finish(bool wait) {
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST)
    writer_.finish(wait, [&](const Checkpoint &job, bool ok) {
      completed(job.target, ok, job.elapsed);
    });
#else
    (void)wait;
#endif
  }
  enum class Save { Periodic, Prepare, Flush };
  bool busy() const {
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST)
    return writer_.busy();
#else
    return false;
#endif
  }
  bool save(uint32_t now, Save mode) {
    finish(mode == Save::Flush);
    if (!dirty || busy() || (mode == Save::Periodic && wait(now))) return true;
    attempted_ = true; attemptedAt = now;
    const uint32_t started = millis();
    data.magic = 0x424c5331; data.version = 1; data.sequence = ++sequence_;
    memcpy(data.owner, owner_, 32); digest(data);
    const unsigned target = slot_ ^ 1;
    // New changes during the write set dirty again and survive completion.
    dirty = false;
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST)
    if (mode != Save::Flush) {
      auto *copy = allocateRoleStorage<Checkpoint>("bot contact snapshot");
      if (copy) { copy->snapshot = data; copy->target = target; }
      if (!writer_.start(copy)) return completed(target, false, 0);
      finish(false);
      return !failed || writer_.busy();
    }
#endif
    const bool ok = writeSnapshot(target, data);
    return completed(target, ok, millis() - started);
  }
};
} // namespace onchip
