// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "CheckpointTask.h"
#include "ContactRefresh.h"
#include "Clock.h"
#include "CompanionPersistence.h"
#include "ScopedFS.h"
#include <SPIFFS.h>
#include "companion/DataStore.h"

namespace onchip {
// The worker gets its own filesystem error state and a copy of the public
// contact records. It never reads the live companion's tables or queues.
template<unsigned Limit> class CompanionCheckpoint {
  using Adverts = CompanionAdvertCache<Limit>;
  struct Snapshot final : DataStoreHost {
    Adverts adverts;
    ContactInfo contacts[Limit];
    unsigned count = 0;
    bool getContactForSave(uint32_t index, ContactInfo &contact) override {
      if (index >= count) return false;
      contact = contacts[index];
      return true;
    }
    bool onContactLoaded(const ContactInfo &) override { return false; }
    bool onChannelLoaded(uint8_t, const ChannelDetails &) override { return false; }
    bool getChannelForSave(uint8_t, ChannelDetails &) override { return false; }
    bool write() {
      ScopedFS fs(SPIFFS, "/companion");
      DataStore store(fs, companionClock());
      return adverts.writeTo(store) && store.saveContacts(this) && !fs.failed();
    }
  };
  CheckpointTask<Snapshot> writer_;

public:
  void finish(Adverts &pending, unsigned long &deadline, bool wait) {
    writer_.finish(wait, [&](const Snapshot &snapshot, bool ok) {
      if (ok) pending.acknowledge(snapshot.adverts);
      else ContactRefresh::schedule(deadline, millis(), false);
    });
  }

  bool busy() const { return writer_.busy(); }
  void poll(DataStoreHost &host, Adverts &pending, unsigned long &deadline,
            bool (*filter)(const ContactInfo &), bool force = false) {
    finish(pending, deadline, false);
    if (writer_.busy()) return;
    if (force ? (!deadline && pending.empty())
              : (!deadline || int32_t(millis() - deadline) < 0)) return;
    deadline = millis() + ContactRefresh::NormalMs;
    auto *copy = allocateRoleStorage<Snapshot>("companion contact snapshot");
    if (!copy) return;
    copy->adverts = pending;
    ContactInfo contact;
    for (uint32_t i = 0; host.getContactForSave(i, contact); ++i) {
      if (!filter(contact)) continue;
      if (copy->count == Limit) {
        releaseRoleStorage(copy);
        return;
      }
      copy->contacts[copy->count++] = contact;
    }
    if (writer_.start(copy)) {
      // Updates arriving after this point arm a fresh deadline.
      deadline = 0;
      finish(pending, deadline, false);
    }
  }
};
} // namespace onchip
