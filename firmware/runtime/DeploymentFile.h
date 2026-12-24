// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <SPIFFS.h>
#ifdef ARDUINO_ARCH_ESP32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace onchip {
// Callers supply internal inactive-slot names only. Write a complete block
// through the mounted VFS without Arduino's stat probes or stdio buffering.
// An interrupted block can leave a tail beyond the journal's offset.
inline bool writeDeploymentBlock(const char *path, size_t offset, const uint8_t *data, size_t size) {
#ifdef ARDUINO_ARCH_ESP32
  char name[48];
  if (snprintf(name, sizeof(name), "/spiffs%s", path) >= int(sizeof(name))) return false;
  int fd = open(name, O_WRONLY | (offset ? 0 : O_CREAT | O_TRUNC), 0600);
  if (fd < 0) return false;
  const bool ok = (!offset || lseek(fd, offset, SEEK_SET) == off_t(offset)) &&
                  write(fd, data, size) == ssize_t(size);
  return close(fd) == 0 && ok;
#else
  auto file = SPIFFS.open(path, offset ? "r+" : "w");
  if (!file || (offset && !file.seek(offset))) return false;
  const bool ok = file.write(data, size) == size;
  file.flush();
  file.close();
  return ok;
#endif
}

inline bool verifyDeploymentBlock(const char *path, size_t offset, const uint8_t *data, size_t size,
                                  bool requireEnd = true) {
  auto file = SPIFFS.open(path, "r");
  if (!file || (requireEnd && file.size() != offset + size) || (offset && !file.seek(offset))) return false;
  uint8_t check[256];
  while (size) {
    const size_t n = size < sizeof(check) ? size : sizeof(check);
    if (file.read(check, n) != n || memcmp(check, data, n)) return false;
    data += n;
    size -= n;
  }
  return true;
}
} // namespace onchip
