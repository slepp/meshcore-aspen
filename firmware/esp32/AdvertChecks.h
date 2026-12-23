// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <Identity.h>
#include <atomic>
#include <cstring>

namespace onchip {

// Dispatch owns the producer index and all lookups. A single worker reads
// immutable copies in FIFO order. No role, packet or VM pointers cross cores.
class AdvertChecks {
public:
  enum Result : uint8_t { Empty, Pending, Valid, Invalid, Busy, Submitted };

  Result request(const uint8_t *message, size_t size, const uint8_t *signature, uint32_t now) {
    if (size < PUB_KEY_SIZE + 4 || size > sizeof(entries_[0].message)) return Invalid;
    for (auto &entry : entries_) {
      const Result state = entry.state.load();
      if (state == Empty || entry.size != size || memcmp(entry.message, message, size) ||
          memcmp(entry.signature, signature, SIGNATURE_SIZE)) continue;
      if (state == Pending && uint32_t(now - entry.started) >= 1500) return Busy;
      return state;
    }
    auto &entry = entries_[next_];
    const Result state = entry.state.load();
    // Leave completed results available for delayed receptions in other roles.
    if (state == Pending || (state != Empty && uint32_t(now - entry.started) < 1000)) return Busy;
    memcpy(entry.message, message, size);
    memcpy(entry.signature, signature, SIGNATURE_SIZE);
    entry.size = size;
    entry.started = now;
    entry.state.store(Pending);
    next_ = (next_ + 1) % Capacity;
    return Submitted;
  }

  bool verifyNext() {
    auto &entry = entries_[work_];
    if (entry.state.load() != Pending) return false;
    // The signed advert starts with the public key and timestamp.
    const mesh::Identity sender(entry.message);
    const bool valid = sender.verify(entry.signature, entry.message, entry.size);
    entry.state.store(valid ? Valid : Invalid);
    work_ = (work_ + 1) % Capacity;
    return true;
  }

private:
  static constexpr unsigned Capacity = 8;
  struct Entry {
    uint8_t message[PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE], signature[SIGNATURE_SIZE];
    uint32_t started;
    uint8_t size;
    std::atomic<Result> state{Empty};
  } entries_[Capacity]{};
  unsigned next_ = 0, work_ = 0;
};

bool beginAdvertChecks();
AdvertChecks::Result checkAdvert(const uint8_t *message, size_t size, const uint8_t *signature);
} // namespace onchip
