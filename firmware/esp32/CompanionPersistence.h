// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <FS.h>
#include <SHA256.h>
#include <Utils.h>
#include <Packet.h>
#include <Identity.h>
#include <helpers/AdvertDataHelpers.h>
#include <cstring>
#include <algorithm>
#include <cerrno>
#include <atomic>

namespace onchip {
// Metadata imported by an app often has no signed advert. On SPIFFS an
// unsuccessful open can scan the entire volume twice. Index the primary
// and backup filenames once, without trusting the contents of either file.
// Stale positives just cost a read. A failed scan falls back to the store.
template<unsigned Limit> class CompanionAdvertIndex {
  uint8_t keys_[Limit][8]{};
  unsigned count_ = 0;
  bool complete_ = false;
public:
  bool mayHave(const uint8_t *key) const {
    if (!complete_) return true;
    for (unsigned i = 0; i < count_; ++i)
      if (!memcmp(keys_[i], key, 8)) return true;
    return false;
  }
  void note(const uint8_t *key) {
    if (mayHave(key)) return;
    if (count_ == Limit) { complete_ = false; return; }
    memcpy(keys_[count_++], key, 8);
  }
  void scan(fs::FS &fs) {
    auto dir = fs.open("/", "r");
    count_ = 0;
    complete_ = dir && dir.isDirectory();
    while (complete_) {
      errno = 0;
      const auto name = dir.getNextFileName();
      if (!name.length()) {
        if (errno) complete_ = false;
        break;
      }
      const char *path = name.c_str();
      // Arduino can prefix an already absolute SPIFFS directory entry.
      while (*path == '/') ++path;
      constexpr auto length = sizeof("companion/bl/") - 1;
      if (strncmp(path, "companion/bl/", length) && strncmp(path, "companion/bp/", length)) continue;
      uint8_t key[8];
      if (mesh::Utils::fromHex(key, sizeof(key), path + length)) note(key);
    }
  }
};

// Dispatch only needs to know whether the checkpoint worker made progress.
inline std::atomic<uint32_t> &checkpointAdvertsWritten() {
  static std::atomic<uint32_t> count{0};
  return count;
}

// Latest signed advert per contact, owned by the companion's dispatch loop.
template<unsigned Limit> class CompanionAdvertCache {
  struct Entry { uint8_t key[32]{}, bytes[255]{}, size = 0; } entries_[Limit]{};
public:
  bool empty() const {
    for (const auto &entry : entries_) if (entry.size) return false;
    return true;
  }
  bool put(const uint8_t *key, int keySize, const uint8_t *bytes, int size) {
    if (keySize != 32 || size < 1 || size > 255) return false;
    Entry *slot = nullptr;
    for (auto &entry : entries_) {
      if (entry.size && !memcmp(entry.key, key, 32)) { slot = &entry; break; }
      if (!entry.size && !slot) slot = &entry;
    }
    if (!slot) return false;
    memcpy(slot->key, key, 32); memcpy(slot->bytes, bytes, size); slot->size = size;
    return true;
  }
  template<class Store> int get(Store &store, const uint8_t *key, int keySize, uint8_t *bytes) const {
    if (keySize == 32) for (const auto &entry : entries_)
      if (entry.size && !memcmp(entry.key, key, 32)) {
        memcpy(bytes, entry.bytes, entry.size); return entry.size;
      }
    return store.getBlobByKey(key, keySize, bytes);
  }
  void forget(const uint8_t *key) {
    for (auto &entry : entries_) if (entry.size && !memcmp(entry.key, key, 32)) entry.size = 0;
  }
  template<class Store> bool writeTo(Store &store) const {
    for (const auto &entry : entries_) {
      if (!entry.size) continue;
      if (!store.putBlobByKey(entry.key, 32, entry.bytes, entry.size)) return false;
      ++checkpointAdvertsWritten();
    }
    return true;
  }
  // A newer advert or a recycled slot must survive completion of an older save.
  void acknowledge(const CompanionAdvertCache &saved) {
    for (unsigned i = 0; i < Limit; ++i) {
      auto &live = entries_[i];
      const auto &copy = saved.entries_[i];
      if (live.size && live.size == copy.size && !memcmp(live.key, copy.key, 32) &&
          !memcmp(live.bytes, copy.bytes, live.size)) live.size = 0;
    }
  }
  template<class Store> bool flush(Store &store) {
    for (auto &entry : entries_) if (entry.size) {
      if (!store.putBlobByKey(entry.key, 32, entry.bytes, entry.size)) return false;
      entry.size = 0;
    }
    return true;
  }
};
namespace companion_persistence {
constexpr size_t ContactBytes = 152;
enum class Status { Valid, Invalid, Unreadable };
inline Status contactsStatus(fs::FS &fs, const char *path, unsigned limit, bool requireDigest = false) {
  auto file = fs.open(path, "r");
  if (!file) return Status::Unreadable;
  if (file.size() > limit * ContactBytes + 32) return Status::Invalid;
  const size_t size = file.size();
  // Older applications may rewrite legacy records or clear all contacts after rollback.
  const bool legacy = size % ContactBytes == 0;
  if (legacy && (requireDigest || !strcmp(path, "/contacts3-writing"))) return Status::Invalid;
  if (!legacy && size % ContactBytes != 32) return Status::Invalid;
  SHA256 hash; uint8_t buffer[128], expected[32], actual[32];
  size_t remaining = legacy ? size : size - 32;
  while (remaining) {
    const size_t count = std::min(remaining, sizeof(buffer));
    if (file.read(buffer, count) != count) return Status::Unreadable;
    hash.update(buffer, count); remaining -= count;
  }
  if (legacy) return Status::Valid;
  if (file.read(expected, 32) != 32) return Status::Unreadable;
  hash.finalize(actual, 32);
  return !memcmp(actual, expected, 32) ? Status::Valid : Status::Invalid;
}
inline bool contactsValid(fs::FS &fs, const char *path, unsigned limit) {
  return contactsStatus(fs, path, limit) == Status::Valid;
}
inline bool contactsCurrent(fs::FS &fs, unsigned limit) {
  // Load legacy records after a downgrade, then add the digest on the next flush.
  return contactsStatus(fs, "/contacts3", limit, true) == Status::Valid;
}
inline bool validAdvert(const uint8_t *bytes, uint8_t length) {
  if (length < 100) return false;
  mesh::Packet packet{};
  if (!packet.readFrom(bytes, length) || packet.getRawLength() != length ||
      packet.getPayloadVer() != PAYLOAD_VER_1 || packet.getPayloadType() != PAYLOAD_TYPE_ADVERT ||
      packet.payload_len < 100 || packet.payload_len > 100 + MAX_ADVERT_DATA_SIZE) return false;
  const size_t dataSize = packet.payload_len - 100;
  uint8_t message[36 + MAX_ADVERT_DATA_SIZE]{};
  memcpy(message, packet.payload, 36); memcpy(message + 36, packet.payload + 100, dataSize);
  mesh::Identity identity(packet.payload);
  AdvertDataParser advert(packet.payload + 100, dataSize);
  if (!identity.verify(packet.payload + 36, message, 36 + dataSize) ||
      !advert.isValid() || !advert.hasName()) return false;
  return true;
}
inline Status blobStatus(fs::FS &fs, const char *path, uint8_t *bytes, uint8_t &size) {
  size = 0;
  auto file = fs.open(path, "r");
  if (!file) return Status::Unreadable;
  if (file.size() < 100 || file.size() > 255) return Status::Invalid;
  const uint8_t length = file.size();
  if (file.read(bytes, length) != length) return Status::Unreadable;
  if (!validAdvert(bytes, length)) return Status::Invalid;
  size = length;
  return Status::Valid;
}
inline uint8_t blobRead(fs::FS &fs, const char *path, uint8_t *bytes) {
  uint8_t size;
  blobStatus(fs, path, bytes, size);
  return size;
}
class CheckedStream final : public Stream {
  File *file_ = nullptr;
  uint8_t block_[512];
  size_t used_ = 0;
  void drain() {
    if (used_ && !failed) failed = file_->write(block_, used_) != used_;
    used_ = 0;
  }
  bool append(const uint8_t *bytes, size_t size) {
    while (size && !failed) {
      const size_t n = std::min(size, sizeof(block_) - used_);
      memcpy(block_ + used_, bytes, n);
      bytes += n; used_ += n; size -= n;
      if (used_ == sizeof(block_)) drain();
    }
    return !failed;
  }
public:
  SHA256 hash;
  size_t written = 0;
  bool failed = false;
  int firstRead = -1, lastRead = -1;
  CheckedStream() = default; // Measure the serialized bytes without opening a file for writing.
  explicit CheckedStream(File &file) : file_(&file) {}
  size_t write(uint8_t byte) override { return write(&byte, 1); }
  size_t write(const uint8_t *bytes, size_t size) override {
    if (file_ && !append(bytes, size)) return 0;
    hash.update(bytes, size); written += size;
    return size;
  }
  int read() override {
    if (!file_) return -1;
    const bool pending = file_->available() > 0;
    const int value = file_->read();
    failed = failed || (pending && value < 0);
    if (value >= 0 && value != ' ' && value != '\r' && value != '\n' && value != '\t') {
      if (firstRead < 0) firstRead = value;
      lastRead = value;
    }
    return value;
  }
  int available() override { return file_ ? file_->available() : 0; }
  int peek() override { return -1; }
  void flush() override {
    if (!file_) return;
    drain();
    file_->flush();
  }
};
inline bool matches(fs::FS &fs, const char *path, size_t size, const uint8_t expected[32]) {
  auto file = fs.open(path, "r");
  if (!file || file.size() != size) return false;
  SHA256 hash; uint8_t bytes[128], digest[32];
  while (size) {
    const size_t count = std::min(size, sizeof(bytes));
    if (file.read(bytes, count) != count) return false;
    hash.update(bytes, count); size -= count;
  }
  hash.finalize(digest, sizeof(digest));
  return !memcmp(digest, expected, sizeof(digest));
}
template<class Prefs> bool prefsCurrent(fs::FS &fs, Prefs &prefs, bool requireBackup = false) {
  CheckedStream stream;
  if (!prefs.saveSerial(stream) || !stream.written) return false;
  uint8_t digest[32];
  stream.hash.finalize(digest, sizeof(digest));
  return matches(fs, "/prefs.json", stream.written, digest) &&
         (!requireBackup || matches(fs, "/prefs.json-prev", stream.written, digest));
}
template<class Prefs> Status prefsStatus(fs::FS &fs, const char *path) {
  auto file = fs.open(path, "r");
  if (!file) return Status::Unreadable;
  if (file.size() < 2) return Status::Invalid;
  Prefs check;
  CheckedStream stream(file);
  const bool valid = check.loadSerial(stream);
  if (stream.failed) return Status::Unreadable;
  return valid && stream.firstRead == '{' && stream.lastRead == '}' ? Status::Valid : Status::Invalid;
}
inline Status channelsStatus(fs::FS &fs, const char *path, unsigned limit) {
  auto file = fs.open(path, "r");
  if (!file) return Status::Unreadable;
  constexpr size_t ChannelBytes = 68;
  if (file.size() % ChannelBytes || file.size() > limit * ChannelBytes) return Status::Invalid;
  uint8_t bytes[ChannelBytes];
  for (size_t remaining = file.size(); remaining; remaining -= sizeof(bytes))
    if (file.read(bytes, sizeof(bytes)) != sizeof(bytes)) return Status::Unreadable;
  return Status::Valid;
}
inline void previousPath(const char *path, char (&previous)[72]) {
  // The scoped ESP32 primary is already 30 characters; SPIFFS permits 31 plus NUL.
  if (!strncmp(path, "/bl/", 4)) snprintf(previous, sizeof(previous), "/bp/%s", path + 4);
  else snprintf(previous, sizeof(previous), "%s-prev", path);
}
template<class Inspect> bool publish(fs::FS &fs, const char *stage, const char *path, Inspect inspect) {
  if (inspect(stage) != Status::Valid) return false;
  char previous[72]; previousPath(path, previous);
  if (fs.exists(path)) {
    const Status status = inspect(path);
    if (status == Status::Unreadable) return false;
    if (status == Status::Valid) {
      if (fs.exists(previous) && !fs.remove(previous)) return false;
      if (!fs.rename(path, previous)) return false;
    } else if (!fs.remove(path)) return false;
  }
  // The prior valid file survives a reset or failure before this rename.
  return fs.rename(stage, path) && inspect(path) == Status::Valid;
}
template<class Prefs> bool savePrefs(fs::FS &fs, Prefs &prefs) {
  constexpr const char *stage = "/prefs-writing";
  auto file = fs.open(stage, "w");
  if (!file) return false;
  CheckedStream stream(file);
  const bool saved = prefs.saveSerial(stream);
  stream.flush(); file.close();
  uint8_t digest[32]; stream.hash.finalize(digest, sizeof(digest));
  return saved && !stream.failed && matches(fs, stage, stream.written, digest) &&
      publish(fs, stage, "/prefs.json", [&](const char *path) { return prefsStatus<Prefs>(fs, path); });
}
inline uint8_t blobGet(fs::FS &fs, const char *path, uint8_t *bytes) {
  uint8_t size = blobRead(fs, path, bytes);
  if (size) return size;
  char previous[72]; previousPath(path, previous);
  return blobRead(fs, previous, bytes);
}
inline bool blobPut(fs::FS &fs, const char *path, const uint8_t *bytes, uint8_t size) {
  if (!validAdvert(bytes, size)) return false;
  uint8_t check[255], length;
  char previous[72]; previousPath(path, previous);
  const Status status = blobStatus(fs, path, check, length);
  if (status == Status::Unreadable && fs.exists(path)) return false;
  const bool rotate = status == Status::Valid;
  if (rotate) {
    if (length == size && !memcmp(bytes, check, size))
      return !fs.exists(previous) || fs.remove(previous);
    // Readers already fall back to the signed copy at /bp/ if the primary
    // is absent or incomplete. Keep it until the replacement reads back.
    if (fs.exists(previous) && !fs.remove(previous)) return false;
    if (!fs.rename(path, previous)) return false;
  }
  auto file = fs.open(path, "w");
  const bool written = file && file.write(bytes, size) == size;
  if (file) { file.flush(); file.close(); }
  if (!written) {
    if (rotate) {
      if (fs.exists(path) && !fs.remove(path)) return false;
      fs.rename(previous, path);
    }
    return false;
  }
  if (blobRead(fs, path, check) != size || memcmp(bytes, check, size)) return false;
  return (!rotate && !fs.exists(previous)) || fs.remove(previous);
}
inline void blobDelete(fs::FS &fs, const char *path) {
  fs.remove(path);
  char previous[72]; previousPath(path, previous); fs.remove(previous);
}
} // namespace companion_persistence
} // namespace onchip
