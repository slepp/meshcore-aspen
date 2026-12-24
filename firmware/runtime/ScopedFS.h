// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <FS.h>
#include <FSImpl.h>
#include <errno.h>
#include <atomic>
#include <memory>
#ifdef ARDUINO_ARCH_ESP32
#include <SPIFFS.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace onchip {

// All scoped writers, including the checkpoint worker, invalidate any
// outstanding readback. No live role object is shared across cores.
inline std::atomic<uint32_t> &scopedRevision() {
  static std::atomic<uint32_t> revision{0};
  return revision;
}

struct ScopedIOState {
  bool failed = false;
  int error = 0;
  void remember(int code) { if (!error && code) error = code; }
};
class ScopedRecord : public fs::FileImpl {
public:
  boolean isDirectory() override { return false; }
  fs::FileImplPtr openNextFile(const char *) override { return {}; }
  boolean seekDir(long) override { return false; }
  String getNextFileName() override { return {}; }
  String getNextFileName(bool *dir) override {
    *dir = false;
    return {};
  }
  void rewindDirectory() override {}
};

class ScopedFile final : public ScopedRecord {
  File file;
  std::shared_ptr<ScopedIOState> state;

public:
  ScopedFile(File value, std::shared_ptr<ScopedIOState> status)
      : file(value), state(status) {}
  size_t write(const uint8_t *p, size_t n) override {
    errno = 0;
    const size_t written = file.write(p, n);
    const int code = errno;
    if (written != n) {
      state->failed = true;
      state->remember(code);
    }
    return written;
  }
  size_t read(uint8_t *p, size_t n) override { return file.read(p, n); }
  void flush() override {
    errno = 0;
    file.flush();
    state->remember(errno);
  }
  bool seek(uint32_t p, SeekMode m) override { return file.seek(p, m); }
  size_t position() const override { return file.position(); }
  size_t size() const override { return file.size(); }
  bool setBufferSize(size_t n) override { return file.setBufferSize(n); }
  void close() override {
    errno = 0;
    file.close();
    state->remember(errno);
  }
  time_t getLastWrite() override { return file.getLastWrite(); }
  const char *path() const override { return file.path(); }
  const char *name() const override { return file.name(); }
  operator bool() override { return bool(file); }
};

#ifdef ARDUINO_ARCH_ESP32
// Arduino probes the path several times before opening a file, and also
// tries missing records as directories. Each probe can scan the volume.
// Scoped records are always files on the default SPIFFS.begin() mount.
constexpr char SpiffsMount[] = "/spiffs";
class SpiffsRecord final : public ScopedRecord {
  std::shared_ptr<ScopedIOState> state;
  FILE *stream = nullptr;
  char filename[96];
  size_t length = 0;
  time_t modified = 0;

  void fail() {
    state->failed = true;
    state->remember(errno ? errno : EIO);
  }

public:
  SpiffsRecord(const char *full, const char *mode, std::shared_ptr<ScopedIOState> io)
      : state(io) {
    snprintf(filename, sizeof(filename), "%s", full + sizeof(SpiffsMount) - 1);
    stream = fopen(full, mode);
    if (!stream) {
      if (*mode != 'r' || strchr(mode, '+')) fail();
      return;
    }
    struct stat info{};
    if (fstat(fileno(stream), &info) || info.st_size < 0 || S_ISDIR(info.st_mode)) {
      fail();
      close();
      return;
    }
    length = info.st_size;
    modified = info.st_mtime;
  }
  ~SpiffsRecord() override { close(); }
  operator bool() override { return stream != nullptr; }
  size_t write(const uint8_t *p, size_t n) override {
    const size_t written = fwrite(p, 1, n, stream);
    if (written != n) fail();
    const long end = ftell(stream);
    if (end < 0) fail();
    else if (size_t(end) > length) length = end;
    return written;
  }
  size_t read(uint8_t *p, size_t n) override {
    const size_t bytes = fread(p, 1, n, stream);
    if (bytes < n && ferror(stream)) fail();
    return bytes;
  }
  void flush() override {
    // The ESP-IDF 4 SPIFFS driver has no fsync callback. Flush stdio,
    // check close and verify the published bytes on that driver.
    if (fflush(stream) || (fsync(fileno(stream)) && errno != ENOSYS)) fail();
  }
  bool seek(uint32_t p, SeekMode m) override { return !fseek(stream, p, int(m)); }
  size_t position() const override { return ftell(stream); }
  size_t size() const override { return length; }
  bool setBufferSize(size_t n) override { return !setvbuf(stream, nullptr, _IOFBF, n); }
  void close() override {
    if (stream && fclose(stream)) fail();
    stream = nullptr;
  }
  time_t getLastWrite() override { return modified; }
  const char *path() const override { return filename; }
  const char *name() const override { return strrchr(filename, '/') + 1; }
};
#endif

class ScopedFSImpl final : public fs::FSImpl {
  fs::FS &base;
  const char *prefix;
  std::shared_ptr<ScopedIOState> state;
  bool path(const char *input, char (&output)[96], const char *mount = "") const {
    if (!input || input[0] != '/' || strstr(input, ".."))
      return false;
    const int n = snprintf(output, sizeof(output), "%s%s%s", mount, prefix, input);
    return n > 0 && size_t(n) < sizeof(output);
  }

  const char *mount() const {
#ifdef ARDUINO_ARCH_ESP32
    if (&base == &SPIFFS) return SpiffsMount;
#endif
    return "";
  }
public:
  ScopedFSImpl(fs::FS &fs, const char *p, std::shared_ptr<ScopedIOState> status)
      : base(fs), prefix(p), state(status) {}
  fs::FileImplPtr open(const char *p, const char *mode, bool create) override {
    char full[96];
    if (!path(p, full, mount())) {
      state->failed = true;
      state->remember(EINVAL);
      return {};
    }
    errno = 0;
    if (mode[0] != 'r' || strchr(mode, '+')) ++scopedRevision();
#ifdef ARDUINO_ARCH_ESP32
    if (&base == &SPIFFS) {
      auto record = std::make_shared<SpiffsRecord>(full, mode, state);
      return *record ? record : fs::FileImplPtr{};
    }
#endif
    auto f = base.open(full, mode, create);
    const int code = errno;
    // ESP32 SPIFFS can return a directory for a missing path. A scoped
    // record must be a file, even when a valid empty file means "cleared".
    if (f && f.isDirectory()) {
      f.close();
      if (mode[0] != 'r' || strchr(mode, '+')) {
        state->failed = true;
        state->remember(EISDIR);
      }
      return {};
    }
    if (!f && (mode[0] != 'r' || strchr(mode, '+'))) {
      state->failed = true;
      state->remember(code);
    }
    return f ? fs::FileImplPtr(new ScopedFile(f, state)) : fs::FileImplPtr{};
  }
  bool exists(const char *p) override {
    char full[96];
    if (!path(p, full, mount())) return false;
#ifdef ARDUINO_ARCH_ESP32
    if (&base == &SPIFFS) {
      struct stat info{};
      return !::stat(full, &info) && !S_ISDIR(info.st_mode);
    }
#endif
    return base.exists(full);
  }
  bool remove(const char *p) override {
    char full[96];
    ++scopedRevision();
    if (!path(p, full, mount())) return false;
#ifdef ARDUINO_ARCH_ESP32
    if (&base == &SPIFFS) return !::unlink(full);
#endif
    return base.remove(full);
  }
  bool rename(const char *a, const char *b) override {
    char from[96], to[96];
    ++scopedRevision();
    if (!path(a, from, mount()) || !path(b, to, mount())) return false;
#ifdef ARDUINO_ARCH_ESP32
    if (&base == &SPIFFS) return !::rename(from, to);
#endif
    return base.rename(from, to);
  }
  bool mkdir(const char *p) override {
    char full[96];
    return path(p, full) && base.mkdir(full);
  }
  bool rmdir(const char *p) override {
    char full[96];
    return path(p, full) && base.rmdir(full);
  }
};

class ScopedFS final : public fs::FS {
  std::shared_ptr<ScopedIOState> state;
  ScopedFS(fs::FS &base, const char *prefix,
           std::shared_ptr<ScopedIOState> status)
      : fs::FS(fs::FSImplPtr(new ScopedFSImpl(base, prefix, status))),
        state(status) {}

public:
  ScopedFS(fs::FS &base, const char *prefix)
      : ScopedFS(base, prefix, std::make_shared<ScopedIOState>()) {}
  static uint32_t revision() { return scopedRevision().load(); }
  void clearErrors() { state->failed = false; state->error = 0; }
  bool failed() const { return state->failed; }
  int error() const { return state->error; }
};

class ScopedErase {
  fs::FS &base;
  const char *prefix;
  File directory;

public:
  ScopedErase(fs::FS &fs, const char *scope) : base(fs), prefix(scope) {}
  bool step(bool &done) {
    done = false;
    if (!directory) {
      directory = base.open("/");
      if (!directory || !directory.isDirectory()) {
        Serial.println("Role erase could not open the filesystem directory");
        directory.close();
        return false;
      }
    }
    for (unsigned n = 0; n < 8; ++n) {
      errno = 0;
      File file = directory.openNextFile();
      if (!file) {
        const int traversalError = errno;
        directory.close();
        if (traversalError) {
          Serial.println("Role erase directory traversal failed");
          return false;
        }
        done = true;
        return true;
      }
      const char *path = file.path();
      if (!path) {
        file.close();
        directory.close();
        Serial.println("Role erase received an invalid file path");
        return false;
      }
      const size_t scopeLength = strlen(prefix);
      if (strncmp(path, prefix, scopeLength) == 0 && path[scopeLength] == '/') {
        char owned[96];
        const int length = snprintf(owned, sizeof(owned), "%s", path);
        file.close();
        directory.close();
        if (length < 0 || size_t(length) >= sizeof(owned) ||
            !base.remove(owned)) {
          Serial.println("Role erase failed to remove an owned file");
          return false;
        }
        return true;
      }
      file.close();
    }
    return true;
  }
};
} // namespace onchip
