// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "CompanionPersistence.h"
#include "RoleStorage.h"

namespace onchip::companion_persistence {
// Serialize once in PSRAM. Small changes can reuse the inactive generation,
// but only while the primary has a verified digest. A reset before publication
// always leaves the last complete table at /contacts3 or /contacts3-prev.
template<unsigned Limit> class ContactStage {
  static constexpr const char *Primary = "/contacts3";
  static constexpr const char *Previous = "/contacts3-prev";
  static constexpr const char *Stage = "/contacts3-writing";
  static constexpr size_t Capacity = ContactBytes * Limit;
  struct Image { uint8_t bytes[Capacity + 32]; };
  Image *image = allocateRoleStorage<Image>("contact file");
  size_t used = 0;

  // More seeks can cost more than a single sequential write on SPIFFS.
  static constexpr unsigned MaxChanges = 8;
  size_t offsets[MaxChanges];
  unsigned changes = 0;
  bool sparse(fs::FS &fs) {
    if (used < 4096 || !contactsCurrent(fs, Limit)) return false;
    auto file = fs.open(Previous, "r");
    if (!file || file.size() != used + 32) return false;
    uint8_t row[ContactBytes];
    for (size_t pos = 0; pos < used; pos += sizeof(row)) {
      if (file.read(row, sizeof(row)) != sizeof(row)) return false;
      if (!memcmp(row, image->bytes + pos, sizeof(row))) continue;
      if (changes == MaxChanges) return false;
      offsets[changes++] = pos;
    }
    return true;
  }

  bool stage(fs::FS &fs) {
    const bool patch = sparse(fs);
    if (patch) {
      if (fs.exists(Stage) && !fs.remove(Stage)) return false;
      if (!fs.rename(Previous, Stage)) return false;
    }
    auto file = fs.open(Stage, patch ? "r+" : "w");
    if (!file) return false;
    auto put = [&](size_t pos, size_t count) {
      return file.seek(pos) && file.write(image->bytes + pos, count) == count;
    };
    bool ok = true;
    if (patch) {
      for (unsigned i = 0; ok && i < changes; ++i) ok = put(offsets[i], ContactBytes);
      ok = ok && put(used, 32);
    } else {
      ok = file.write(image->bytes, used + 32) == used + 32;
    }
    file.flush();
    file.close();
    return ok;
  }

  bool matchesImage(fs::FS &fs, const char *path) const {
    auto file = fs.open(path, "r");
    if (!file || file.size() != used + 32) return false;
    uint8_t buffer[512];
    for (size_t pos = 0; pos < used + 32; pos += sizeof(buffer)) {
      const size_t n = std::min(sizeof(buffer), used + 32 - pos);
      if (file.read(buffer, n) != n || memcmp(buffer, image->bytes + pos, n)) return false;
    }
    return true;
  }

public:
  ContactStage() = default;
  ContactStage(const ContactStage &) = delete;
  ContactStage &operator=(const ContactStage &) = delete;
  ~ContactStage() { releaseRoleStorage(image); }
  explicit operator bool() const { return image != nullptr; }

  size_t write(const uint8_t *bytes, size_t size) {
    if (!image || size > Capacity - used) return 0;
    memcpy(image->bytes + used, bytes, size);
    used += size;
    return size;
  }

  bool commit(fs::FS &fs) {
    if (!image || used % ContactBytes) return false;
    mesh::Utils::sha256(image->bytes + used, 32, image->bytes, used);
    if (!stage(fs)) return false;
    return publish(fs, Stage, Primary, [&](const char *name) {
      if (!strcmp(name, Stage)) return matchesImage(fs, name) ? Status::Valid : Status::Invalid;
      return contactsStatus(fs, name, Limit);
    });
  }
};
} // namespace onchip::companion_persistence
