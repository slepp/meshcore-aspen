// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "CompanionPersistence.h"
#include "RoleProfile.h"
#include "ScopedFS.h"
#include <SPIFFS.h>
#include <helpers/ClientACL.h>

namespace onchip {
// A single explicit save can take hundreds of milliseconds just to read
// unchanged files. Read them on the storage worker. Dispatch compares the
// live settings before accepting a result, and still saves any changes.
struct FlushCheck {
  struct Digest {
    uint8_t bytes[32]{};
    size_t size = 0;

    bool read(fs::FS &fs, const char *name) {
      auto file = fs.open(name, "r");
      if (!file || file.size() > 16384) return false;
      size = file.size();
      SHA256 hash;
      uint8_t buf[256];
      for (size_t left = size; left;) {
        const size_t n = std::min(left, sizeof(buf));
        if (file.read(buf, n) != n) return false;
        hash.update(buf, n);
        left -= n;
      }
      hash.finalize(bytes, sizeof(bytes));
      return true;
    }

    bool matches(companion_persistence::CheckedStream &stream) const {
      uint8_t actual[32];
      stream.hash.finalize(actual, sizeof(actual));
      return stream.written == size && !memcmp(bytes, actual, sizeof(bytes));
    }
  };

  static bool saveClients(fs::FS &fs, ClientACL &acl, bool (*filter)(ClientInfo*),
                          const Digest *prepared) {
    companion_persistence::CheckedStream stream;
    if (!acl.writeClients(stream, filter)) return false;
    uint8_t expected[32];
    stream.hash.finalize(expected, sizeof(expected));
    auto current = [&]() {
      return companion_persistence::matches(fs, "/s_contacts", stream.written, expected);
    };
    if (prepared ? (prepared->size == stream.written && !memcmp(prepared->bytes, expected, sizeof(expected)))
                 : current()) return true;
    acl.save(&fs, filter);
    return current();
  }

  // Each native role mirrors the active radio for queries. The shared
  // modem owns the durable profile, including restoration after a temporary
  // retune. Keep the five values loaded from the role file for comparison.
  struct RadioFields {
    float freq = 0, bw = 0;
    uint8_t sf = 0, cr = 0;
    int8_t power = 0;

    template<class Prefs> void remember(const Prefs &p) {
      freq = p.freq; bw = p.bw; sf = p.sf; cr = p.cr; power = p.tx_power_dbm;
    }
    template<class Prefs> void apply(Prefs &p) const {
      p.freq = freq; p.bw = bw; p.sf = sf; p.cr = cr; p.tx_power_dbm = power;
    }
  };

  struct Record {
    Digest prefs, clients;
    bool valid = false;
    template<class Prefs> bool current(Prefs &live, RadioFields &stored) const {
      if (!valid) return false;
      auto matches = [&]() {
        companion_persistence::CheckedStream stream;
        return live.saveSerial(stream) && stream.written && prefs.matches(stream);
      };
      if (matches()) {
        stored.remember(live);
        return true;
      }
      // The serializer refers back to its owner. Use it on dispatch and
      // restore the live fields before returning, even on a failed match.
      RadioFields active;
      active.remember(live);
      stored.apply(live);
      const bool unchanged = matches();
      active.apply(live);
      return unchanged;
    }
  } records[3];
  Digest channels;
  RoleProfile profile;
  uint32_t revision = 0;

  explicit FlushCheck(RoleProfile roles = {}) : profile(roles) {}
  bool write() {
    revision = ScopedFS::revision();
    const char *prefix[] = {"/repeater", "/room", "/companion"};
    for (unsigned i = 0; i < 3; ++i) {
      if (!profile.has(static_cast<Role>(i))) continue;
      ScopedFS fs(SPIFFS, prefix[i]);
      auto &record = records[i];
      if (!record.prefs.read(fs, "/prefs.json")) continue;
      if (i != 2) {
        record.valid = record.clients.read(fs, "/s_contacts");
      } else {
        using namespace companion_persistence;
        record.valid = matches(fs, "/prefs.json-prev", record.prefs.size, record.prefs.bytes) &&
                       contactsCurrent(fs, MAX_CONTACTS) &&
                       channels.read(fs, "/channels2") &&
                       matches(fs, "/channels2-prev", channels.size, channels.bytes);
      }
    }
    return revision == ScopedFS::revision();
  }
};

// Visible only for the synchronous part of the request that did the read.
const FlushCheck *preparedFlush();
} // namespace onchip
