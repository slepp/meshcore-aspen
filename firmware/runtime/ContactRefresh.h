// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <Packet.h>
#include <cstring>

namespace onchip {
// A local role periodically signs the same advert with a new timestamp.
// Keep the latest signed bytes for export, but defer a timestamp-only save.
// A new key, changed payload or RF reception always uses the usual deadline.
class ContactRefresh {
  struct Entry {
    uint8_t key[PUB_KEY_SIZE]{}, data[MAX_ADVERT_DATA_SIZE]{}, size = 0;
  } entries_[6]{};
public:
  static constexpr uint32_t NormalMs = 300000, RefreshMs = 3600000;
  bool observe(const mesh::Packet &packet, bool known) {
    constexpr size_t header = PUB_KEY_SIZE + 4 + SIGNATURE_SIZE;
    if (packet.payload_len <= header || packet.payload_len > header + MAX_ADVERT_DATA_SIZE)
      return false;
    const bool local = packet._localReflection && packet.getPathHashCount() == 0;
    const auto *data = packet.payload + header;
    const size_t size = packet.payload_len - header;
    Entry *slot = nullptr;
    for (auto &entry : entries_) {
      if (!entry.size) { if (!slot) slot = &entry; continue; }
      if (memcmp(entry.key, packet.payload, PUB_KEY_SIZE)) continue;
      if (!local) { entry.size = 0; return false; }
      if (known && entry.size == size && !memcmp(entry.data, data, size)) return true;
      slot = &entry;
      break;
    }
    if (slot && local) {
      memcpy(slot->key, packet.payload, PUB_KEY_SIZE);
      memcpy(slot->data, data, size);
      slot->size = size;
    }
    return false;
  }

  static void schedule(unsigned long &deadline, uint32_t now, bool refresh) {
    const uint32_t due = now + (refresh ? RefreshMs : NormalMs);
    if (!deadline || int32_t(due - deadline) < 0) deadline = due ? due : 1;
  }
};
} // namespace onchip
