// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "CompanionPersistence.h"
#include "RoleStorage.h"

namespace onchip::companion_persistence {
// Serialize once in PSRAM. For small updates, bring the fallback up to
// date and verify it before changing the primary. Each file keeps its
// original length and receives its new digest last.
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
  struct Patch {
    size_t offsets[MaxChanges];
    unsigned changes = 0;

    bool compare(const uint8_t *from, const uint8_t *to, size_t size) {
      for (size_t pos = 0; pos < size; pos += ContactBytes) {
        if (!memcmp(from + pos, to + pos, ContactBytes)) continue;
        if (changes == MaxChanges) return false;
        offsets[changes++] = pos;
      }
      return true;
    }

    bool apply(fs::FS &fs, const char *path, const uint8_t *target, size_t size) const {
      auto file = fs.open(path, "r+");
      if (!file || file.size() != size + 32) return false;
      auto put = [&](size_t pos, size_t count) {
        return file.seek(pos) && file.write(target + pos, count) == count;
      };
      for (unsigned i = 0; i < changes; ++i)
        if (!put(offsets[i], ContactBytes)) return false;
      if (!put(size, 32)) return false;
      file.flush();
      file.close();
      return matchesImage(fs, path, target, size);
    }
  };

  enum class Result { Bulk, Failed, Saved };
  Result patch(fs::FS &fs, Image &current) const {
    auto file = fs.open(Primary, "r");
    if (!file || file.size() != used + 32) return Result::Bulk;
    if (file.read(current.bytes, used + 32) != used + 32) return Result::Failed;
    file.close();
    uint8_t digest[32];
    mesh::Utils::sha256(digest, 32, current.bytes, used);
    if (memcmp(digest, current.bytes + used, 32)) return Result::Bulk;
    Patch primary, fallback;
    if (!primary.compare(current.bytes, image->bytes, used)) return Result::Bulk;
    file = fs.open(Previous, "r");
    if (!file || file.size() != used + 32) return Result::Bulk;
    uint8_t row[ContactBytes];
    for (size_t pos = 0; pos < used; pos += sizeof(row)) {
      if (file.read(row, sizeof(row)) != sizeof(row)) return Result::Failed;
      if (!memcmp(row, current.bytes + pos, sizeof(row))) continue;
      if (fallback.changes == MaxChanges) return Result::Bulk;
      fallback.offsets[fallback.changes++] = pos;
    }
    uint8_t oldDigest[32];
    if (file.read(oldDigest, 32) != 32) return Result::Failed;
    file.close();
    if ((fallback.changes || memcmp(oldDigest, digest, 32)) &&
        !fallback.apply(fs, Previous, current.bytes, used)) return Result::Failed;
    if (primary.changes && !primary.apply(fs, Primary, image->bytes, used)) return Result::Failed;
    return Result::Saved;
  }

  static bool matchesImage(fs::FS &fs, const char *path, const uint8_t *target, size_t used) {
    auto file = fs.open(path, "r");
    if (!file || file.size() != used + 32) return false;
    uint8_t buffer[512];
    for (size_t pos = 0; pos < used + 32; pos += sizeof(buffer)) {
      const size_t n = std::min(sizeof(buffer), used + 32 - pos);
      if (file.read(buffer, n) != n || memcmp(buffer, target + pos, n)) return false;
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
    if (used >= 4096) {
      if (auto *current = allocateRoleStorage<Image>("previous contact file")) {
        const auto result = patch(fs, *current);
        releaseRoleStorage(current);
        if (result != Result::Bulk) return result == Result::Saved;
      }
    }
    auto file = fs.open(Stage, "w");
    if (!file || file.write(image->bytes, used + 32) != used + 32) return false;
    file.flush();
    file.close();
    return publish(fs, Stage, Primary, [&](const char *name) {
      if (!strcmp(name, Stage)) return matchesImage(fs, name, image->bytes, used) ? Status::Valid : Status::Invalid;
      return contactsStatus(fs, name, Limit);
    });
  }
};
} // namespace onchip::companion_persistence
