// SPDX-License-Identifier: Apache-2.0
#include "../EspFieldUpdate.h"
#include "../EspUpdate.h"
#include <cassert>
#include <iostream>
#include <thread>
extern "C" bool verifyRollbackLater();
std::string hex(const uint8_t *p, size_t n) {
  std::string result;
  for (size_t i = 0; i < n; ++i) { char b[3]; snprintf(b, sizeof(b), "%02x", p[i]); result += b; }
  return result;
}
httpd_req_t candidate(uint8_t chip = 9, bool includeTarget = true) {
  httpd_req_t r;
  r.data.resize(8193, 0x55); r.data[0] = 0xe9; r.data[12] = chip; r.data[13] = 0;
  const char marker[] = "meshcore-esp-target-v1:xiao-esp32s3:";
  // Exercise target-marker detection across receive-buffer boundaries.
  if (includeTarget) memcpy(r.data.data() + 4080, marker, sizeof(marker));
  r.content_len = r.data.size();
  uint8_t hash[32], seed[32]{}, signature[64];
  mbedtls_sha256_context h; mbedtls_sha256_init(&h); mbedtls_sha256_starts_ret(&h, 0);
  mbedtls_sha256_update_ret(&h, r.data.data(), r.data.size()); mbedtls_sha256_finish_ret(&h, hash); mbedtls_sha256_free(&h);
  r.headers["X-Mast-Target"] = "xiao-esp32s3"; r.headers["X-Mast-SHA256"] = hex(hash, 32);
  auto message = std::string("meshcore-esp-update-v1\nesp32s3\nxiao-esp32s3\n") +
    std::to_string(r.content_len) + "\n" + hex(hash, 32) + "\n";
  auto *key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed, 32);
  auto *ctx = EVP_MD_CTX_new(); size_t n = 64;
  assert(EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1);
  assert(EVP_DigestSign(ctx, signature, &n, reinterpret_cast<const uint8_t *>(message.data()), message.size()) == 1);
  EVP_MD_CTX_free(ctx); EVP_PKEY_free(key);
  r.headers["X-Mast-Signature"] = hex(signature, 64);
  return r;
}
void rejected(httpd_req_t r, bool preflight = false) {
  const unsigned before = begins;
  assert(onchip::uploadEspUpdate(&r) == ESP_OK);
  assert(r.response.find("\"state\":\"failed\"") != std::string::npos);
  assert(!onchip::espUpdateBusy() && switches == 0 && ESP.restarts == 0);
  if (preflight) assert(begins == before);
  httpd_req_t reboot; onchip::rebootEspUpdate(&reboot);
  assert(reboot.status == "409 Conflict");
}
void duringWrite() {
  std::thread contender([] {
    const char *error = nullptr;
    assert(!onchip::reserveEspForceRestart(error) && error);
    auto second = candidate(); onchip::uploadEspUpdate(&second);
    assert(second.status == "409 Conflict");
  });
  contender.join();
}
int main(int argc, char **argv) {
  const bool unsupported = argc > 1 && !strcmp(argv[1], "unsupported-bootloader");
  const bool recover = argc > 1 && !strcmp(argv[1], "recovery");
  const bool rollbackError = argc > 1 &&
    (!strcmp(argv[1], "rollback-error") || !strcmp(argv[1], "automatic-rollback-error"));
  const bool automaticRecovery = argc > 1 &&
    (!strcmp(argv[1], "automatic-recovery") || !strcmp(argv[1], "automatic-rollback-error"));
  failRollback = rollbackError;
  const bool runningHash = argc > 1 && !strcmp(argv[1], "running-hash");
  const bool runningHashError = argc > 1 && !strcmp(argv[1], "running-hash-error");
  const auto runningCandidate = candidate();
  runningImage = runningCandidate.data;
  if (runningHash || runningHashError) {
    failRead = runningHashError;
    httpd_req_t status;
    if (runningHashError) {
      noRunningPartition = true;
      onchip::statusEspUpdate(&status);
      assert(status.response.find("\"running_sha256\":\"\"") != std::string::npos);
      assert(status.response.find("\"running_size\":0") != std::string::npos);
      assert(status.response.find("Running application partition unavailable") != std::string::npos);
      noRunningPartition = false;
    }
    onchip::statusEspUpdate(&status);
    if (runningHash) {
      assert(status.response.find("\"running_sha256\":\"" + runningCandidate.headers.at("X-Mast-SHA256") + "\"") != std::string::npos);
      assert(status.response.find("\"sha256\":\"\"") != std::string::npos);
      assert(status.response.find("\"running_size\":8193") != std::string::npos);
    } else {
      assert(status.response.find("\"running_sha256\":\"\"") != std::string::npos);
      assert(status.response.find("\"running_size\":0") != std::string::npos);
      assert(status.response.find("Running application SHA256 read failed") != std::string::npos);
      failRead = false; onchip::statusEspUpdate(&status);
      assert(status.response.find("\"running_sha256\":\"" + runningCandidate.headers.at("X-Mast-SHA256") + "\"") != std::string::npos);
    }
    std::cout << "ESP post-reboot raw running-image digest readback passed\n"; return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "transfer-buffer")) {
    // The 4 KiB scratch buffer exists only while a digest or upload runs.
    httpd_req_t status;
    failTransferAllocation = true;
    onchip::statusEspUpdate(&status);
    assert(status.response.find("\"running_sha256\":\"\"") != std::string::npos);
    assert(status.response.find("Running application SHA256 needs 4 KiB of free internal memory") != std::string::npos);
    auto refused = candidate(); const unsigned before = begins;
    assert(onchip::uploadEspUpdate(&refused) == ESP_OK);
    assert(refused.status == "503 Service Unavailable" && begins == before && switches == 0);
    assert(!onchip::espUpdateBusy() && transferAllocations == 0);
    failTransferAllocation = false;
    onchip::statusEspUpdate(&status);
    assert(status.response.find("\"running_sha256\":\"" + runningCandidate.headers.at("X-Mast-SHA256") + "\"") != std::string::npos);
    auto accepted = candidate(); onchip::uploadEspUpdate(&accepted);
    assert(accepted.status == "200 OK" && switches == 0 && onchip::espUpdateBusy());
    assert(transferAllocations == transferReleases && transferAllocations >= 2);
    std::cout << "ESP update scratch buffer: allocation failure, retry and release passed\n"; return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "force-restart")) {
    const char *error = nullptr;
    failTimerCreate = true;
    assert(!onchip::reserveEspForceRestart(error) && !onchip::espUpdateBusy());
    failTimerCreate = false; failTimerStart = true;
    onTimerCreate = [] {
      std::thread contender([] {
        auto racingUpload = candidate(); onchip::uploadEspUpdate(&racingUpload);
        assert(racingUpload.status == "409 Conflict" && !begins);
      });
      contender.join();
    };
    assert(!onchip::reserveEspForceRestart(error) && !onchip::espUpdateBusy());
    failTimerStart = false; onTimerCreate = nullptr;
    auto ticket = onchip::reserveEspForceRestart(error);
    assert(ticket && onchip::espUpdateBusy());
    assert(!onchip::reserveEspForceRestart(error));
    auto blocked = candidate(); onchip::uploadEspUpdate(&blocked);
    assert(blocked.status == "409 Conflict" && !begins);
    advanceEspTimers(30000); // No reply acknowledgement: independently release the reservation.
    assert(!onchip::espUpdateBusy() && !ESP.restarts);
    assert(!onchip::acknowledgeEspForceRestart(ticket, true));
    ticket = onchip::reserveEspForceRestart(error);
    assert(!onchip::acknowledgeEspForceRestart(ticket, false));
    advanceEspTimers(30000);
    assert(!onchip::espUpdateBusy() && !ESP.restarts);
    ticket = onchip::reserveEspForceRestart(error);
    testMillis += 30000; // Expiry task has not run yet; a late ACK must still be rejected.
    assert(!onchip::acknowledgeEspForceRestart(ticket, true) && !onchip::espUpdateBusy());
    ticket = onchip::reserveEspForceRestart(error);
    failTimerStart = true;
    assert(!onchip::acknowledgeEspForceRestart(ticket, true));
    failTimerStart = false;
    assert(!onchip::espUpdateBusy() && !ESP.restarts);
    onWrite = duringWrite;
    auto image = candidate(); onchip::uploadEspUpdate(&image); onWrite = nullptr;
    assert(image.status == "200 OK" && switches == 0 && onchip::espUpdateBusy());
    unsigned flushes = 0;
    static unsigned *flushCount; flushCount = &flushes;
    onchip::setEspUpdateFlush([] { ++*flushCount; return false; });
    httpd_req_t normal; onchip::rebootEspUpdate(&normal);
    onchip::serviceEspUpdate(true, true, true);
    onchip::checkpointReady = false;
    testMillis += 1500; onchip::serviceEspUpdate(true, true, true);
    assert(!flushes && !ESP.restarts && !switches);
    onchip::checkpointReady = true;
    onchip::serviceEspUpdate(true, true, true);
    assert(flushes == 1 && !ESP.restarts && switches == 0); // Cancelled reboot leaves the running slot selected.
    ticket = onchip::reserveEspForceRestart(error);
    assert(ticket && !onchip::acknowledgeEspForceRestart(ticket, false) && onchip::espUpdateBusy());
    ticket = onchip::reserveEspForceRestart(error);
    httpd_req_t status; onchip::statusEspUpdate(&status);
    assert(status.response.find("\"force_restart_supported\":true") != std::string::npos);
    assert(status.response.find("\"force_restart_pending\":true") != std::string::npos);
    const auto before = status.response;
    assert(onchip::acknowledgeEspForceRestart(ticket, true));
    assert(!onchip::acknowledgeEspForceRestart(ticket, true));
    advanceEspTimers(1499); assert(!ESP.restarts && flushes == 1);
    advanceEspTimers(1); assert(ESP.restarts == 1 && flushes == 1 && switches == 1 && !rollbacks);
    advanceEspTimers(60000); assert(ESP.restarts == 1);
    onchip::statusEspUpdate(&status);
    assert(status.response == before); // Selected image and boot identity did not change in the returning mock.
    std::cout << "ESP forced restart: independent timer, save bypass, OTA fence and cancellation passed\n";
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "boot-selection")) {
    // A failed boot selection cancels the reboot and the retry selects once.
    auto image = candidate(); onchip::uploadEspUpdate(&image);
    assert(image.status == "200 OK" && switches == 0);
    failSwitch = true;
    httpd_req_t reboot; onchip::rebootEspUpdate(&reboot);
    onchip::serviceEspUpdate(true, true, true); testMillis += 1500;
    onchip::serviceEspUpdate(true, true, true);
    assert(ESP.restarts == 0 && switches == 0 && onchip::espUpdateBusy());
    httpd_req_t status; onchip::statusEspUpdate(&status);
    assert(status.response.find("Application boot selection failed; reboot cancelled") != std::string::npos);
    assert(status.response.find("\"state\":\"verified\"") != std::string::npos);
    failSwitch = false;
    // The staged slot is kept, so the retry selects it and restarts once.
    onchip::rebootEspUpdate(&reboot);
    onchip::serviceEspUpdate(true, true, true); testMillis += 1500;
    onchip::serviceEspUpdate(true, true, true);
    assert(ESP.restarts == 1 && switches == 1);
    std::cout << "ESP deferred boot selection cancel passed\n"; return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "rollback-record")) {
    // The reason is written before the rollback call and read on the next boot.
    bootState = ESP_OTA_IMG_PENDING_VERIFY;
    onchip::serviceEspUpdate(false, false, true);
    testMillis += 300000; onchip::serviceEspUpdate(false, false, true);
    assert(rollbacks == 1 && ESP.restarts == 1);
    httpd_req_t status; onchip::statusEspUpdate(&status);
    assert(status.response.find("\"last_rollback\":\"radio, role or HTTP startup was not ready after ") != std::string::npos);
    assert(status.response.find("wifi not connected") != std::string::npos);
    httpd_req_t again; onchip::statusEspUpdate(&again);
    assert(again.response.find("\"last_rollback\":\"radio") != std::string::npos);
    std::cout << "ESP rollback reason record passed\n"; return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "wifi-outage")) {
    bootState = ESP_OTA_IMG_PENDING_VERIFY;
    onchip::serviceEspUpdate(true, false, true); testMillis += 599999;
    onchip::serviceEspUpdate(true, false, true); assert(confirms == 0);
    testMillis += 1; onchip::serviceEspUpdate(true, false, true); assert(confirms == 1);
    std::cout << "ESP bounded WiFi-outage confirmation passed\n"; return 0;
  }
  runningImage[400] ^= 1;
  assert(verifyRollbackLater()); assert(confirms == 0);
  auto r = candidate(); r.headers.erase("X-Mast-Signature"); rejected(r, true);
  r = candidate(); r.headers["X-Mast-Target"] = "another-board"; rejected(r, true);
  r = candidate(); r.headers["X-Mast-Signature"][0] ^= 1; rejected(r, true);
  r = candidate(); inactive.size = 4096; rejected(r, true); inactive.size = 0x330000;
  r = candidate(); r.stop = 5000; rejected(r); assert(aborts);
  r = candidate(); r.data[200] ^= 1; rejected(r);
  rejected(candidate(0));
  rejected(candidate(9, false));
  failImage = true; rejected(candidate()); failImage = false;
  failWrite = true; rejected(candidate()); failWrite = false;
  failLength = true; rejected(candidate()); failLength = false;
  if (recover || automaticRecovery || rollbackError) {
    bootState = ESP_OTA_IMG_PENDING_VERIFY;
    r = candidate(); const auto before = begins; onchip::uploadEspUpdate(&r);
    assert(r.status == "409 Conflict" && begins == before && switches == 0);
    onchip::espUpdateRecovery("Startup failed");
    onchip::serviceEspUpdate(false, false, true);
    if (automaticRecovery) {
      testMillis += 299999; onchip::serviceEspUpdate(false, false, true);
      assert(ESP.restarts == 0 && confirms == 0);
      testMillis += 1; onchip::serviceEspUpdate(false, false, true);
      assert(rollbacks == 1 && ESP.restarts == unsigned(!rollbackError) && confirms == 0 && switches == 0);
      onchip::serviceEspUpdate(false, false, true);
      assert(rollbacks == 1);
      if (rollbackError) {
        httpd_req_t status; onchip::statusEspUpdate(&status);
        assert(status.response.find("Automatic application rollback failed; use retained USB recovery") != std::string::npos);
      }
      std::cout << "ESP bounded unhealthy-role rollback passed\n"; return 0;
    }
    httpd_req_t rollback; rollback.headers["X-Mast-Rollback"] = "previous";
    onchip::rebootEspUpdate(&rollback); assert(rollback.status == "200 OK");
    onchip::serviceEspUpdate(false, false, true); testMillis += 1500;
    onchip::serviceEspUpdate(false, false, true);
    assert(rollbacks == 1 && ESP.restarts == unsigned(!rollbackError) && confirms == 0 && switches == 0);
    if (rollbackError) {
      onchip::serviceEspUpdate(false, false, true);
      assert(rollbacks == 1 && ESP.restarts == 0);
      httpd_req_t status; onchip::statusEspUpdate(&status);
      assert(status.response.find("Application rollback failed; use retained USB recovery") != std::string::npos);
    }
    std::cout << "ESP explicit pending-image recovery rollback passed\n"; return 0;
  }
  onWrite = duringWrite;
  r = candidate(); assert(onchip::uploadEspUpdate(&r) == ESP_OK);
  onWrite = nullptr;
  assert(r.response.find("\"state\":\"verified\"") != std::string::npos);
  assert(switches == 0 && ESP.restarts == 0 && onchip::espUpdateBusy());
  auto second = candidate(); onchip::uploadEspUpdate(&second); assert(second.status == "409 Conflict");
  httpd_req_t status; onchip::statusEspUpdate(&status); assert(status.response.find("\"received\":8193") != std::string::npos);
  assert(status.response.find("\"sha256\":\"" + r.headers.at("X-Mast-SHA256") + "\"") != std::string::npos);
  assert(status.response.find("\"running_sha256\":\"" + r.headers.at("X-Mast-SHA256") + "\"") == std::string::npos);
  if (!unsupported) bootState = ESP_OTA_IMG_PENDING_VERIFY;
  const auto priorReads = bootReads;
  onchip::serviceEspUpdate(false, true, true); assert(confirms == 0);
  onchip::serviceEspUpdate(true, false, true); testMillis += 360000;
  onchip::serviceEspUpdate(true, false, true); assert(confirms == 0 && ESP.restarts == 0);
  onchip::serviceEspUpdate(true, true, true); testMillis += 30000;
  // A selected-source fault breaks the continuous health window even with HTTP up.
  onchip::serviceEspUpdate(false, true, true); assert(confirms == 0);
  testMillis += 30000;
  onchip::serviceEspUpdate(false, true, true); assert(confirms == 0);
  onchip::serviceEspUpdate(true, true, true); testMillis += 29999;
  onchip::serviceEspUpdate(true, true, true); assert(confirms == 0);
  testMillis += 1;
  onchip::serviceEspUpdate(true, true, true); assert(confirms == unsigned(!unsupported));
  assert(bootReads == priorReads + 1);
  onchip::statusEspUpdate(&status);
  assert(status.response.find(unsupported ? "\"rollback_supported\":false" : "\"rollback_supported\":true") != std::string::npos);
  httpd_req_t reboot; reboot.failSend = true;
  assert(onchip::rebootEspUpdate(&reboot) == -1);
  onchip::serviceEspUpdate(true, true, true); testMillis += 2000;
  onchip::serviceEspUpdate(true, true, true); assert(ESP.restarts == 0);
  reboot.failSend = false; onchip::rebootEspUpdate(&reboot);
  onchip::serviceEspUpdate(true, true, true); assert(ESP.restarts == 0);
  testMillis += 1500; onchip::serviceEspUpdate(true, true, true); assert(ESP.restarts == 1 && switches == 1);
  std::cout << "ESP authenticated manifest/stream/boot-health tests passed\n";
}
