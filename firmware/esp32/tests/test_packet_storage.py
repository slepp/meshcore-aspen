# SPDX-License-Identifier: Apache-2.0
"""Check inactive-slot writes with the firmware's file implementation."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]


class PacketStorageTests(unittest.TestCase):
    def test_reused_slot_short_write_and_readback(self):
        fixture = r'''
#include <cassert>
#include <cstring>
#include <vector>
#include "DeploymentFile.h"
#include "TransferBlock.h"
void delay(unsigned long) {}
int main() {
  using namespace onchip;
  using namespace filesystem_test;
  const char *path = "/packet-0-2.bin";
  files[path].resize(2 * TransferBytes, 42);
  uint8_t block[TransferBytes]{1};
  assert(writeDeploymentBlock(path, 0, block, sizeof(block)));
  assert(verifyDeploymentBlock(path, 0, block, sizeof(block)));
  assert(files[path].size() == TransferBytes);
  writeLimit = 7;
  assert(!writeDeploymentBlock(path, TransferBytes, block, 48));
  assert(!verifyDeploymentBlock(path, TransferBytes, block, 48));
  writeLimit = 48;
  assert(writeDeploymentBlock(path, TransferBytes, block, 48));
  assert(verifyDeploymentBlock(path, TransferBytes, block, 48));
  assert(verifyDeploymentBlock(path, 0, block, sizeof(block), false));
  files[path].back() ^= 1;
  assert(!verifyDeploymentBlock(path, TransferBytes, block, 48));
  failOpen = true;
  assert(!writeDeploymentBlock(path, 0, block, 48));
}
'''
        with tempfile.TemporaryDirectory(prefix='packet-storage.') as temporary:
            cpp = Path(temporary) / 'storage.cpp'
            binary = Path(temporary) / 'storage'
            cpp.write_text(fixture)
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-I', ROOT / 'firmware/esp32/tests/seams',
                            '-I', ROOT / 'firmware/runtime', str(cpp), '-o', str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True)
