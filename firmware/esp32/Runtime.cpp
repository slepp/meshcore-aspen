// SPDX-License-Identifier: Apache-2.0
#include "Runtime.h"
#include "AdvertChecks.h"
#include "CheckpointTask.h"
#include "FlushCheck.h"
#if MESHCORE_NODE_BACKUP
#include "NodeBackup.h"
#include "EspNodeBackup.h"
#endif
#include "Capacity.h"
#include "CompanionSessions.h"
#include "Config.h"
#include "Observer.h"
#include "Management.h"
#include "ServiceName.h"
#include "Syslog.h"
#if defined(ARDUINO_ARCH_ESP32) && MESHCORE_ONCHIP_BOT
#include "EspPacketPrograms.h"
#endif
#if defined(MESHCORE_CLOUD_ROOM) && MESHCORE_CLOUD_ROOM
#include "CloudRoomLifecycle.h"
#include "CloudRoomService.h"
#endif
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
#include "CommandBot.h"
#endif
#include <atomic>
#include <algorithm>
#include <freertos/queue.h>
#include <freertos/task.h>
#ifdef ARDUINO_ARCH_ESP32
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_timer.h>
#endif

namespace onchip {
static_assert(CompanionSessions::MaxClients == ONCHIP_COMPANION_MAX_CLIENTS,
              "Companion server and combined capacity profile disagree");
struct Diagnostic {
  uint64_t uptimeMs;
  uint32_t utc;
  char message[DiagnosticMessageCapacity];
  DiagnosticSubsystem subsystem;
  bool companion;
  bool remote;
};
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
static_assert(sizeof(Diagnostic::message) >= CommandBot::DiagnosticCapacity,
              "Command diagnostic must fit without truncation");
#endif
static_assert(sizeof(Diagnostic) == 400, "Diagnostics queue record budget changed");
static std::atomic<QueueHandle_t> diagnosticQueue{nullptr};
static std::atomic<uint32_t> droppedDiagnostics{0};
static std::atomic<uint32_t> usbDropped{0}, completedDiagnostics{0};
#ifdef ARDUINO_ARCH_ESP32
static StaticQueue_t diagnosticQueueControl;
static uint8_t *diagnosticQueueStorage;
static TaskHandle_t diagnosticTask;
static uint32_t samples, peakUs, gapUs, over10ms, over50ms;
static uint32_t loopPeakUs = 0, loopGapPeakUs = 0, previousLoopStart = 0;
static uint32_t slowLoops, stalledLoops, stepPeak[unsigned(DispatchStep::Count)];
static uint32_t saveMs[3];
#endif
// Only dispatch updates or reports a sample. Background saves can already
// be in progress when an explicit flush starts.
struct SaveTimes {
  uint32_t total = 0, adverts = 0, table = 0, bot = 0, verify = 0, finalMs = 0, count = 0;
};
static SaveTimes saving, lastSave;
static uint32_t saveStarted, botStarted, verifyStarted;
static bool timingSave;
void recordContactSave(uint32_t adverts, uint32_t table, uint32_t count) {
  if (!timingSave) return;
  saving.adverts += adverts;
  saving.table += table;
  saving.count += count;
}
static Observer observer;
static Management management;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
static CommandBot commandBot;
#ifdef BOT_HOST_RUNNER
static CommandBot *replayCommandBot;
bool bindCommandBotForReplay(CommandBot *bot) {
  if (bot && replayCommandBot && replayCommandBot != bot) return false;
  replayCommandBot = bot;
  return true;
}
CommandBot &commandBotService() { return replayCommandBot ? *replayCommandBot : commandBot; }
#else
CommandBot &commandBotService() { return commandBot; }
#endif
bool uncachedCompanionAdvert(const uint8_t *hash, unsigned &cursor,
                             uint8_t *key, uint8_t *advert, uint8_t &size) {
  return companionContactAdvert(hash, cursor, key, advert, size, [](const uint8_t *candidate) {
    return commandBotService().hasContact(candidate);
  });
}
#endif
static RadioDashboard::RoleStatus botStatus;
static RoleProfile bootProfile;
static WifiKissMultiplexer *roleMux;
static bool observerActive;
bool packetSystemSnapshot(packet_engine::SystemInfo &info) {
  info = {};
  info.uptimeMs = millis();
  uint32_t lower = 0, upper = 0;
  if (trustedNetworkTime(lower, upper)) {
    info.unixTime = lower; info.flags |= packet_engine::TrustedTime;
  }
#ifdef ARDUINO_ARCH_ESP32
  info.freeInternalBytes = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  info.freePsramBytes = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  info.flags |= packet_engine::HeapMeasured;
#endif
  info.enabledRoles = bootProfile.enabled;
  for (unsigned i = 0; i < 3; ++i) {
    RadioDashboard::RoleStatus status;
    roleStatus(static_cast<Role>(i), status);
    if (status.ready && rolePhase(static_cast<Role>(i)) == RolePhase::Running)
      info.readyRoles |= 1u << i;
  }
  if (observerActive) {
    RadioDashboard::RoleStatus status;
    observer.dashboardStatus(status);
    if (status.ready) info.readyRoles |= RoleProfile::Observer;
  }
  return roleMux != nullptr;
}
packet_engine::Fault repeaterComposePacket(const packet_engine::ComposeRequest &,
    const uint8_t *, uint16_t, uint8_t *, uint16_t &);
packet_engine::Fault roomComposePacket(const packet_engine::ComposeRequest &,
    const uint8_t *, uint16_t, uint8_t *, uint16_t &);
packet_engine::Fault companionComposePacket(const packet_engine::ComposeRequest &,
    const uint8_t *, uint16_t, uint8_t *, uint16_t &);
packet_engine::Fault nativeRoleComposePacket(Role role, const packet_engine::ComposeRequest &request,
    const uint8_t *data, uint16_t length, uint8_t *output, uint16_t &capacity) {
  using packet_engine::Fault;
  using Composer = Fault (*)(const packet_engine::ComposeRequest &, const uint8_t *,
                            uint16_t, uint8_t *, uint16_t &);
  const Composer compose[] = {repeaterComposePacket, roomComposePacket, companionComposePacket};
  if (unsigned(role) >= 3 || lifecycleBusy(role) || rolePhase(role) != RolePhase::Running)
    return Fault::Unavailable;
  RadioDashboard::RoleStatus status;
  roleStatus(role, status);
  if (!status.ready || !status.has_identity || memcmp(status.public_key, request.identity, 32))
    return Fault::Unavailable;
  return compose[unsigned(role)](request, data, length, output, capacity);
}
packet_engine::Fault packetComposeOwned(const packet_engine::ComposeRequest &request,
    const uint8_t *data, uint16_t length, uint8_t *output, uint16_t &capacity) {
  using packet_engine::Fault;
  if (!roleMux) return Fault::Unavailable;
  const auto *key = management.publicKey();
  if (key && !memcmp(key, request.identity, 32))
    return management.composePacket(request, data, length, output, capacity);
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  key = commandBot.publicKey();
  if (key && !memcmp(key, request.identity, 32))
    return commandBot.composePacket(request, data, length, output, capacity);
#endif
  for (unsigned i = 0; i < 3; ++i) {
    const auto role = static_cast<Role>(i);
    RadioDashboard::RoleStatus status;
    roleStatus(role, status);
    if (rolePhase(role) == RolePhase::Running && status.ready && status.has_identity &&
        !memcmp(status.public_key, request.identity, 32))
      return nativeRoleComposePacket(role, request, data, length, output, capacity);
  }
  return Fault::Unavailable;
}
bool sharedRadioReadCommand(const LocalRadio &radio, const char *command, char *reply, size_t capacity) {
  const bool cad = !strcmp(command, "get cad");
  const bool threshold = !strcmp(command, "get int.thresh");
  const bool agc = !strcmp(command, "get agc.reset.interval");
  const bool rxBoost = !strcmp(command, "get rxboost");
  if (!cad && !threshold && !agc && !rxBoost) return false;
  const auto *mux = radio.sharedRadio();
  if (!mux) {
    snprintf(reply, capacity, "Error: shared-radio settings unavailable");
  } else if (cad) {
    snprintf(reply, capacity, "> %s", mux->cadEnabled() ? "on" : "off");
  } else if (threshold) {
    snprintf(reply, capacity, "> %d", mux->interferenceThreshold());
  } else if (agc) {
    snprintf(reply, capacity, "> %u", unsigned(mux->agcResetIntervalSeconds()));
  } else if (!mux->rxBoostAvailable()) {
    snprintf(reply, capacity, "Error: shared-radio RX boost unavailable");
  } else {
    snprintf(reply, capacity, "> %s", mux->rxBoostEnabled() ? "on" : "off");
  }
  return true;
}
void observerStatistics(char *reply, size_t capacity) {
  if (observerActive) observer.statistics(reply, capacity);
  else snprintf(reply, capacity, "Error: observer is not running");
}
bool observerToken(const char *audience, char *output, size_t capacity, char *error, size_t errorCapacity) {
  if (!observerActive) {
    snprintf(error, errorCapacity, "Observer role unavailable; enable it and inspect mqtt status");
    return false;
  }
  return observer.mintToken(audience, output, capacity, error, errorCapacity);
}
bool repeaterName(char name[32]);
bool roomName(char name[32]);
bool companionName(char name[32]);
bool repeaterSetName(const char *name);
bool roomSetName(const char *name);
bool companionSetName(const char *name);
RolePasswordUpdate repeaterSetPassword(const char *password);
RolePasswordUpdate roomSetPassword(const char *password);
bool repeaterAdvertise(bool zeroHop);
bool roomAdvertise(bool zeroHop);
bool companionAdvertise(bool zeroHop);

bool kissName(char name[32]) {
  if (!botStatus.has_identity) return loadServiceName(NamedService::Kiss, name);
  strcpy(name, botStatus.name);
  return true;
}
bool setKissName(const char *name) {
  if (!saveServiceName(NamedService::Kiss, name)) return false;
  strcpy(botStatus.name, name);
  return true;
}
bool nativeRoleAdvertise(Role role, bool zeroHop) {
  if (lifecycleBusy(role)) return false;
  switch (role) {
  case Role::Repeater: return repeaterAdvertise(zeroHop);
  case Role::Room: return roomAdvertise(zeroHop);
  case Role::Companion: return companionAdvertise(zeroHop);
  }
  return false;
}

bool nativeRoleName(Role role, char name[32]) {
  if (lifecycleBusy(role)) return false;
  switch (role) {
  case Role::Repeater: return repeaterName(name);
  case Role::Room: return roomName(name);
  case Role::Companion: return companionName(name);
  }
  return false;
}
bool setNativeRoleName(Role role, const char *name) {
  if (!validRuntimeName(name) || lifecycleBusy(role)) return false;
  switch (role) {
  case Role::Repeater: return repeaterSetName(name);
  case Role::Room: return roomSetName(name);
  case Role::Companion: return companionSetName(name);
  }
  return false;
}
RolePasswordUpdate setNativeRolePassword(Role role, const char *password) {
  if (!password || !password[0] || strlen(password) > 15 || lifecycleBusy(role))
    return RolePasswordUpdate::Unavailable;
  for (const auto *p = reinterpret_cast<const unsigned char *>(password); *p; ++p)
    if (*p < 32 || *p > 126) return RolePasswordUpdate::Unavailable;
  switch (role) {
  case Role::Repeater: return repeaterSetPassword(password);
  case Role::Room: return roomSetPassword(password);
  default: return RolePasswordUpdate::Unavailable;
  }
}

struct NativePresenceKeys {
  static constexpr uint8_t Capacity = 3 + queued_tx::ROLE_COUNT
#if defined(MESHCORE_CLOUD_ROOM) && MESHCORE_CLOUD_ROOM
    + cloudroom::AliasLimit
#endif
    ;
  uint8_t keys[Capacity][queued_tx::ROLE_KEY_SIZE]{};
  uint8_t count = 0;
  bool add(const uint8_t *key) {
    if (count == Capacity) {
      Serial.println("On-chip native identity report capacity exceeded");
      return false;
    }
    memcpy(keys[count++], key, queued_tx::ROLE_KEY_SIZE);
    return true;
  }
};

static bool refreshRolePresence() {
  if (!roleMux) return true;
  NativePresenceKeys keys;
  const uint8_t *managementKey = management.publicKey();
  if (!managementKey || !keys.add(botStatus.public_key) ||
      !keys.add(managementKey))
    return false;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  if (commandBot.publicKey() && !keys.add(commandBot.publicKey())) return false;
#endif
  uint8_t active = 0;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  uint8_t ready = 0;
#endif
  for (uint8_t i = 0; i < 3; ++i) {
    RadioDashboard::RoleStatus status;
    roleStatus(static_cast<Role>(i), status);
    if (rolePhase(static_cast<Role>(i)) != RolePhase::Running ||
        !status.has_identity || status.source_slot < 0)
      continue;
    active |= 1u << i;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
    if (status.ready && !(i == 2 && companionSessions().stats().nativeFault))
      ready |= 1u << i;
#endif
    if (!keys.add(status.public_key)) return false;
  }
  if (observerActive) {
    RadioDashboard::RoleStatus status;
    observer.dashboardStatus(status);
    if (status.has_identity) {
      active |= RoleProfile::Observer;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
      if (status.ready) ready |= RoleProfile::Observer;
#endif
      if (!keys.add(status.public_key)) return false;
    }
  }
#if defined(MESHCORE_CLOUD_ROOM) && MESHCORE_CLOUD_ROOM
  for (unsigned alias = 0; alias < cloudRoomAliases(); ++alias)
    if (!keys.add(cloudRoomPublicKey(alias))) return false;
#endif
  if (!roleMux->setNativeRolePresence(bootProfile.enabled, &keys.keys[0][0],
                                      keys.count))
    return false;
  roleMux->setActiveRolePresence(active);
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  commandBot.setNodeRoles(bootProfile.enabled, ready);
#endif
  return true;
}

static bool queueDiagnostic(const char *message, bool companion, bool remote = false,
                            DiagnosticSubsystem subsystem = DiagnosticSubsystem::System) {
  Diagnostic entry{};
  uint32_t earliest = 0, latest = 0;
  if (trustedNetworkTime(earliest, latest))
    entry.utc = uint32_t((uint64_t(earliest) + latest) / 2);
#ifdef ARDUINO_ARCH_ESP32
  entry.uptimeMs = uint64_t(esp_timer_get_time()) / 1000;
#else
  entry.uptimeMs = millis();
#endif
  entry.subsystem = subsystem;
  const int size = message ? snprintf(entry.message, sizeof(entry.message), "%s", message) : -1;
  if (size <= 0 || size_t(size) >= sizeof(entry.message)) {
    ++droppedDiagnostics;
    return false;
  }
  entry.companion = companion;
  entry.remote = remote;
  const auto queue = diagnosticQueue.load();
  if (!queue || xQueueSend(queue, &entry, 0) != pdTRUE) {
    droppedDiagnostics.fetch_add(1);
    return false;
  }
  return true;
}
static void companionDiagnostic(const char *message) {
  queueDiagnostic(message, true, true, DiagnosticSubsystem::Companion);
}
bool diagnosticEvent(const char *message, DiagnosticSubsystem subsystem) {
#if defined(ARDUINO_ARCH_ESP32) && (!defined(MESHCORE_MAST_ADMIN) || !MESHCORE_MAST_ADMIN)
  if (!diagnosticQueue && message && *message) {
    Serial.println(message);
    return true;
  }
#endif
  return queueDiagnostic(message, false, true, subsystem);
}
#ifdef ARDUINO_ARCH_ESP32
uint32_t measureStep(DispatchStep step, uint32_t start) {
  const uint32_t end = micros();
  auto &peak = stepPeak[unsigned(step)];
  peak = std::max(peak, end - start);
  return end;
}
void dispatchCounters(uint32_t &peak, uint32_t &gap, uint32_t &slow, uint32_t &stalled) {
  peak = loopPeakUs; gap = loopGapPeakUs; slow = slowLoops; stalled = stalledLoops;
}
#endif
void diagnosticLoopSample(uint32_t started, uint32_t finished) {
#ifdef ARDUINO_ARCH_ESP32
  peakUs = std::max(peakUs, uint32_t(finished - started));
  loopPeakUs = std::max(loopPeakUs, peakUs);
  if (previousLoopStart) {
    const uint32_t gap = started - previousLoopStart;
    ++samples;
    if (gap >= 10000) ++over10ms;
    if (gap >= 50000) { ++over50ms; ++slowLoops; }
    if (gap >= 250000) ++stalledLoops;
    gapUs = std::max(gapUs, gap);
    loopGapPeakUs = std::max(loopGapPeakUs, gap);
  }
  previousLoopStart = started;
#endif
}
bool diagnosticsCommand(const char *command, char *reply, size_t capacity) {
  if (!strcmp(command, "get diagnostics")) {
    snprintf(reply, capacity, "Diagnostics completed=%u dropped=%u USB-dropped=%u; since boot",
             completedDiagnostics.load(), droppedDiagnostics.load(), usbDropped.load());
  } else if (!strcmp(command, "stats save")) {
    snprintf(reply, capacity, "save_ms total=%u adverts=%u table=%u bot=%u verify=%u final=%u count=%u",
             lastSave.total, lastSave.adverts, lastSave.table, lastSave.bot,
             lastSave.verify, lastSave.finalMs, lastSave.count);
#ifdef ARDUINO_ARCH_ESP32
  } else if (!strcmp(command, "stats loop")) {
    snprintf(reply, capacity, "since_read loops=%u peak_us=%u gap_us=%u gaps_ge_10ms=%u gaps_ge_50ms=%u",
             samples, peakUs, gapUs, over10ms, over50ms);
    samples = peakUs = gapUs = over10ms = over50ms = 0;
  } else if (!strcmp(command, "stats work")) {
    snprintf(reply, capacity, "peak_us input=%u mgmt=%u roles=%u room=%u bot=%u radio=%u maint=%u save_ms=%u/%u/%u",
             stepPeak[0], stepPeak[1], stepPeak[2], stepPeak[3], stepPeak[4], stepPeak[5], stepPeak[6],
             saveMs[0], saveMs[1], saveMs[2]);
    memset(stepPeak, 0, sizeof(stepPeak));
#endif
  } else if (!strcmp(command, "stats system")) {
#ifdef ARDUINO_ARCH_ESP32
    snprintf(reply, capacity, "reset=%u loop_peak_us=%u loop_gap_peak_us=%u diag_stack_free_bytes=%u queue_psram=%u",
             unsigned(esp_reset_reason()), loopPeakUs, loopGapPeakUs,
             diagnosticTask ? unsigned(uxTaskGetStackHighWaterMark(diagnosticTask)) : 0,
             diagnosticQueueStorage != nullptr);
#else
    snprintf(reply, capacity, "Error: device task measurements unavailable");
#endif
  } else return false;
  return true;
}

static void diagnosticWorker(void *argument) {
  const auto queue = static_cast<QueueHandle_t>(argument);
  Diagnostic entry;
  for (;;) {
    if (xQueueReceive(queue, &entry, portMAX_DELAY) != pdTRUE)
      continue;
#if MESHCORE_NODE_BACKUP
    nodeBackup().work();
#endif
    char line[DiagnosticMessageCapacity + 16];
    const int size = snprintf(line, sizeof(line), "%s%s%s",
                              entry.companion ? "Companion: " : "", entry.message,
                              entry.message[0] && entry.message[strlen(entry.message) - 1] == '\n' ? "" : "\n");
#ifdef ARDUINO_ARCH_ESP32
    if (size > 0 && size_t(size) < sizeof(line) && Serial && Serial.availableForWrite() >= size)
      Serial.write(reinterpret_cast<const uint8_t *>(line), size);
    else ++usbDropped;
#else
    if (size > 0 && size_t(size) < sizeof(line))
      Serial.write(reinterpret_cast<const uint8_t *>(line), size);
#endif
    if (entry.remote) sendSyslog(entry.message, entry.subsystem, entry.utc, entry.uptimeMs);
    ++completedDiagnostics;
  }
}

bool beginDiagnostics() {
  if (diagnosticQueue) return true;
  QueueHandle_t queue = nullptr;
#ifdef ARDUINO_ARCH_ESP32
  diagnosticQueueStorage = static_cast<uint8_t *>(heap_caps_malloc(
      8 * sizeof(Diagnostic), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (diagnosticQueueStorage)
    queue = xQueueCreateStatic(8, sizeof(Diagnostic), diagnosticQueueStorage, &diagnosticQueueControl);
  else Serial.println("Diagnostics PSRAM unavailable; using internal queue storage");
  if (!queue && diagnosticQueueStorage) {
    heap_caps_free(diagnosticQueueStorage);
    diagnosticQueueStorage = nullptr;
    Serial.println("Diagnostics PSRAM queue creation failed; using internal queue storage");
  }
#endif
  if (!queue) queue = xQueueCreate(8, sizeof(Diagnostic));
  if (!queue)
    return false;
  beginSyslog();
  if (xTaskCreate(diagnosticWorker, "mesh-diagnostics",
#if MESHCORE_NODE_BACKUP
                  8192,
#else
                  4096,
#endif
                  queue, 1,
#ifdef ARDUINO_ARCH_ESP32
                  &diagnosticTask
#else
                  nullptr
#endif
                  ) != pdPASS) {
    vQueueDelete(queue);
#ifdef ARDUINO_ARCH_ESP32
    heap_caps_free(diagnosticQueueStorage);
    diagnosticQueueStorage = nullptr;
#endif
    return false;
  }
  diagnosticQueue.store(queue);
#if MESHCORE_NODE_BACKUP
  beginEspNodeBackup();
#endif
  return true;
}
#if MESHCORE_NODE_BACKUP
bool backupWorkerReady() { return diagnosticQueue.load() != nullptr; }
void wakeBackupWorker() { diagnosticEvent("Node backup preparation requested", DiagnosticSubsystem::Backup); }
#endif
CompanionSessions &companionSessions() {
#ifdef COMPANION_SESSIONS_HOST
  static CompanionSessions sessions(0, 10000, companionDiagnostic);
#else
  static CompanionSessions sessions(ONCHIP_COMPANION_PORT, 10000,
                                    companionDiagnostic);
#endif
  return sessions;
}
static_assert(KISS_LOCAL_SOURCES >= 4,
              "Combined firmware needs three roles and a management source");
bool begin(WifiKissMultiplexer &mux, const mesh::Identity &bot_identity) {
  if (!publicProvisioningReady()) {
    Serial.println("Public setup unavailable; refusing on-chip role startup");
    return false;
  }
#if defined(MESHCORE_PUBLIC_PROVISIONING) && MESHCORE_PUBLIC_PROVISIONING
  if (!initializePublicRuntimePreferences()) return false;
#endif
#ifdef ARDUINO_ARCH_ESP32
  if (!beginAdvertChecks()) {
    Serial.println("Advert verification task unavailable");
    return false;
  }
#endif
  reloadAutomaticAdverts();
  if (!loadServiceName(NamedService::Kiss, botStatus.name)) return false;
  if (!loadRoleProfile(bootProfile)) {
    Serial.println("On-chip role profile unavailable; refusing role startup");
    return false;
  }
  if (!bootProfile.bootableWith(adminPassword(), roomPassword())) {
    Serial.println(
        "On-chip roles require an administrator password of 1-15 bytes");
    return false;
  }
#if defined(MESHCORE_CLOUD_ROOM) && MESHCORE_CLOUD_ROOM
  // A converted room is served by the shared-room service, so the local Room role stays
  // stopped for this boot. Only the running copy of the profile changes; the saved profile
  // keeps its Room bit and the room returns after an unlink.
  bool roomShared = false;
#if ONCHIP_CLOUD_ROOM_LINK
  if (bootProfile.has(Role::Room) && cloudRoomOwnsLocalRoom()) {
    bootProfile.enabled = uint8_t(bootProfile.enabled & ~RoleProfile::Room);
    roomShared = true;
    Serial.println("Room role is served by the shared-room service; local Room role stays off");
  }
#endif
  cloudRoomReportRoom(roomShared ? CloudRoomRoomMode::Cloud
                      : bootProfile.has(Role::Room) ? CloudRoomRoomMode::Local : CloudRoomRoomMode::Off);
#endif
  if (!management.begin(mux, operatorPublicKey()))
    return false;
  bool needDiagnostics = bootProfile.has(Role::Companion);
#if defined(ARDUINO_ARCH_ESP32) && defined(MESHCORE_MAST_ADMIN) && MESHCORE_MAST_ADMIN
  needDiagnostics = true;
#endif
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  bool commandEnabled = false;
  if (loadBotEnabled(commandEnabled)) needDiagnostics |= commandEnabled;
#endif
  if (needDiagnostics) {
    if (!beginDiagnostics()) {
      Serial.println("On-chip diagnostic worker startup failed");
      if (bootProfile.has(Role::Companion)) return false;
    }
  }
  if (bootProfile.has(Role::Companion)) {
    if (!companionSessions().begin()) {
      Serial.println("On-chip companion listener startup failed");
      return false;
    }
    companionSessions().disable();
  }
  beginClocks(bootProfile);
#if defined(MESHCORE_MAST_ADMIN) && MESHCORE_MAST_ADMIN
  beginNetworkClock(true);
#else
  if (bootProfile.enabled &
      (RoleProfile::Repeater | RoleProfile::Room | RoleProfile::Companion))
    beginNetworkClock();
#endif
  const RoleCallbacks callbacks[] = {
      {repeaterBegin, repeaterFlush, repeaterStop, repeaterEraseStep,
       repeaterLoop, nullptr},
      {roomBegin, roomFlush, roomStop, roomEraseStep, roomLoop, nullptr},
      {companionBegin, companionFlush, companionStop, companionEraseStep,
       companionLoop, companionRequestFailed}};
  beginLifecycles(mux, callbacks, bootProfile);
  strcpy(botStatus.role, "bot");
  memcpy(botStatus.public_key, bot_identity.pub_key,
         sizeof(botStatus.public_key));
  botStatus.has_identity = true;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  static_assert(KISS_LOCAL_SOURCES >= 5, "Command bot needs a fifth local radio source");
  if (diagnosticQueue)
    commandBot.setDiagnosticSink([](const char *text) {
      const bool metrics = !strncmp(text, "Command VM: ", 12) ||
          !strncmp(text, "Command phases: ", 16) || !strncmp(text, "Command task: ", 14) ||
          !strncmp(text, "Wasm pool=", 10) || !strncmp(text, "Command LittleFS source read: ", 29) ||
          !strncmp(text, "Command SPIFFS source read: ", 27);
      const bool audit = !strncmp(text, "Bot audit ", 10);
      return queueDiagnostic(text, false, metrics || audit,
                             audit ? DiagnosticSubsystem::Bot : DiagnosticSubsystem::BotVm);
    });
  commandBot.setContactLookup(uncachedCompanionAdvert);
  if (!commandBot.begin(mux)) {
    Serial.println("On-chip command bot failed; existing services remain available");
  } else if (commandBot.publicKey() &&
             !(bootProfile.enabled &
               (RoleProfile::Repeater | RoleProfile::Room | RoleProfile::Companion))) {
    beginNetworkClock(true);
  }
#if ONCHIP_BOT_HTTPS
  if (!commandBot.ensureNativeHttps())
    Serial.println("Native HTTPS worker unavailable; telemetry remains configurable");
#endif
#endif
  observerActive = bootProfile.observer() && observer.begin(mux);
  if (bootProfile.observer() && !observerActive) {
    Serial.println("On-chip observer unavailable; native roles remain active");
  }
  roleMux = &mux;
#if defined(ARDUINO_ARCH_ESP32) && MESHCORE_ONCHIP_BOT && MESHCORE_MAST_ADMIN
  if (!beginPacketPrograms(mux))
    Serial.println("Packet program controller unavailable; inspect boot diagnostics");
  commandBot.setPacketReportReader(packetProgramReport);
#endif
#if defined(MESHCORE_CLOUD_ROOM) && MESHCORE_CLOUD_ROOM
  static_assert(KISS_LOCAL_SOURCES >= 6, "Cloud room needs one source beside the five native services");
#if ONCHIP_CLOUD_ROOM_LINK
  // The service starts without an alias too, so the lifecycle verbs can link the first one.
  if (!beginCloudRoom(mux,commandBot))
    Serial.println("Cloud-room driver or HTTPS worker unavailable; service disabled");
#else
  if (cloudRoomConfiguration() && !beginCloudRoom(mux,commandBot))
    Serial.println("Cloud-room driver or HTTPS worker unavailable; service disabled");
#endif
#endif
  if (!refreshRolePresence()) {
    Serial.println("On-chip role presence reporting unavailable");
    return false;
  }
  Serial.printf("On-chip boot role mask: 0x%02x (changes require reboot)\n",
                bootProfile.enabled);
  Serial.printf("On-chip network capacity upper bound: %u of %u SDK sockets; "
                "KISS %u, companion %u, HTTP %u\n",
                NETWORK_SOCKET_BUDGET, CONFIG_LWIP_MAX_SOCKETS,
                KISS_MAX_TCP_CLIENTS, CompanionSessions::MaxClients,
                unsigned(RadioDashboard::HTTP_CLIENTS));
  Serial.printf(
      "On-chip role lifecycle service started; companion TCP %u, clients %u; "
      "free heap %u\n",
      ONCHIP_COMPANION_PORT, CompanionSessions::MaxClients, ESP.getFreeHeap());
#ifdef ARDUINO_ARCH_ESP32
  char boot[96];
  snprintf(boot, sizeof(boot), "Boot roles=%u reset=%u heap_free=%u heap_min=%u",
           bootProfile.enabled, unsigned(esp_reset_reason()), ESP.getFreeHeap(), ESP.getMinFreeHeap());
  diagnosticEvent(boot);
#endif
  return true;
}
bool localTransmitSource(uint8_t slot, uint32_t generation,
                         RadioDashboard::RoleStatus &status) {
  RadioDashboard::RoleStatus candidate;
  const auto matches = [&]() {
    if (!candidate.has_identity || candidate.source_slot != slot ||
        candidate.source_generation != generation)
      return false;
    status = candidate;
    return true;
  };
  for (unsigned i = 0; i < 3; ++i) {
    roleStatus(static_cast<Role>(i), candidate);
    if (matches()) return true;
  }
  management.dashboardStatus(candidate);
  if (matches()) return true;
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  commandBotService().dashboardStatus(candidate);
  if (matches()) return true;
#endif
  return false;
}
void dashboardStatus(RadioDashboard::RadioStatus &status, bool kiss_listening) {
  strcpy(status.device_name, botStatus.name);
  status.role_count = RadioDashboard::ROLE_CAPACITY;
  for (unsigned i = 0; i < 3; ++i)
    roleStatus(static_cast<Role>(i), status.roles[i]);
  const auto companionStats = companionSessions().stats();
  auto &tcp = status.companion;
  static_assert(CompanionSessions::MaxClients <= RadioDashboard::COMPANION_CLIENT_CAPACITY,
                "Companion clients exceed dashboard capacity");
  tcp.listening = companionStats.listening;
  tcp.port = companionStats.port;
  tcp.connected = companionStats.connectedClients;
  tcp.capacity = CompanionSessions::MaxClients;
  tcp.rejected = companionStats.rejectedClients;
#if defined(ARDUINO_ARCH_ESP32) && MESHCORE_ONCHIP_BOT && MESHCORE_MAST_ADMIN
  for (unsigned i = 0; i < packet_engine::EngineLimit; ++i)
    status.packet_report_available[i] = packetProgramReport(i, status.packet_reports[i]);
#endif
  for (unsigned i = 0; i < tcp.capacity; ++i) {
    const auto &source = companionStats.clients[i];
    auto &client = tcp.clients[i];
    client.connected = source.connected;
    client.address = source.address;
    client.port = source.port;
    client.generation = source.generation;
    client.protocol_version = source.version;
    client.app_started = source.appStarted;
    memcpy(client.app_name, source.appName, sizeof(client.app_name));
  }
  if (bootProfile.has(Role::Companion) && companionStats.nativeFault) {
    auto &companion = status.roles[2];
    companion.ready = false;
    strcpy(companion.state, "fault");
    strcpy(companion.fault, "Companion session bridge fault");
  }
  if (bootProfile.observer())
    observer.dashboardStatus(status.roles[3]);
  else {
    auto &entry = status.roles[3];
    strcpy(entry.role, "observer");
    strcpy(entry.name, ONCHIP_OBSERVER_NAME);
    strcpy(entry.state, "disabled");
  }
  status.roles[4] = botStatus;
  auto &bot = status.roles[4];
  bot.ready = kiss_listening && status.wifi_connected && !status.fault;
  strcpy(bot.state, status.fault            ? "fault"
                    : !kiss_listening       ? "fault"
                    : status.wifi_connected ? "running"
                                            : "waiting-network");
  if (status.fault)
    strcpy(bot.fault, "Shared radio unavailable");
  else if (!kiss_listening)
    strcpy(bot.fault, "KISS listener unavailable");
  management.dashboardStatus(status.roles[5]);
  companionDashboardContacts(status);
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  static_assert(RadioDashboard::ROLE_CAPACITY >= 7, "Command bot needs a dashboard identity slot");
  commandBot.dashboardStatus(status.roles[6]);
#endif
  if (bootProfile.observer())
    observer.observeRoles(status);
}
namespace { char flushError[96]{}; }
const char *runtimeFlushError() { return flushError; }
bool runtimeFlushFailed(const char *affected) {
  if (!flushError[0]) snprintf(flushError, sizeof(flushError), "%s", affected);
  return false;
}
bool companionPrepareFlush(bool start);
namespace {
CheckpointTask<FlushCheck> verification;
FlushCheck verified;
bool verifiedReady = false, inFlush = false;
}
const FlushCheck *preparedFlush() {
  return inFlush && verifiedReady && verified.revision == ScopedFS::revision() ? &verified : nullptr;
}
bool runtimeFlushReady() {
  static bool waitingForCompanion = false, waitingForBot = false;
  const bool companion = bootProfile.has(Role::Companion) &&
                         rolePhase(Role::Companion) == RolePhase::Running;
  if (verification.busy()) {
    verification.finish(false, [](const FlushCheck &result, bool ok) {
      saving.verify += millis() - verifyStarted;
      if (ok) verified = result;
      verifiedReady = ok;
    });
    if (verification.busy()) return false;
    // An advert can arrive while the bot writes or the worker reads files.
    // Use the same single catch-up allowance, then verify the new snapshot.
    waitingForCompanion = companion && !companionPrepareFlush(false);
    return !waitingForCompanion;
  }
  verifiedReady = false;
  // The same advert updates both contact tables. Snapshot the smaller
  // bot table last so it includes refreshes during a long companion save.
  if (!waitingForCompanion && !waitingForBot) {
    saving = {};
    saveStarted = millis();
    timingSave = true;
  }
  if (!waitingForBot) {
    waitingForCompanion = companion && !companionPrepareFlush(!waitingForCompanion);
    if (waitingForCompanion) return false;
    botStarted = millis();
  }
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  waitingForBot = !commandBotService().prepareLearnedFlush(!waitingForBot);
  if (waitingForBot) return false;
#endif
  verifyStarted = millis();
  saving.bot += verifyStarted - botStarted;
  // A failed worker allocation falls through to normal synchronous checks.
  return !verification.start(allocateRoleStorage<FlushCheck>("state readback", bootProfile));
}
bool flushRuntimeState() {
  inFlush = true;
  const uint32_t started = millis();
  flushError[0] = 0;
#ifdef ARDUINO_ARCH_ESP32
  memset(saveMs, 0, sizeof(saveMs));
#endif
  bool ok = true;
  for (unsigned i = 0; i < 3; ++i) {
    const auto role = static_cast<Role>(i);
    if (!bootProfile.has(role)) continue;
    const char *name = role == Role::Repeater ? "repeater" : role == Role::Room ? "room" : "companion";
    if (rolePhase(role) != RolePhase::Running) { runtimeFlushFailed(name); ok = false; continue; }
#ifdef ARDUINO_ARCH_ESP32
    const uint32_t roleStart = millis();
#endif
    const bool saved = role == Role::Repeater ? repeaterFlush() :
                       role == Role::Room ? roomFlush() : companionFlush();
#ifdef ARDUINO_ARCH_ESP32
    saveMs[i] = millis() - roleStart;
#endif
    if (!saved) runtimeFlushFailed(name);
    ok = saved && ok;
  }
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  if (!commandBotService().flushLearnedState()) { runtimeFlushFailed("bot learned contacts; inspect bot contacts"); ok = false; }
#endif
  inFlush = verifiedReady = false;
  const uint32_t finished = millis();
  lastSave = timingSave ? saving : SaveTimes{};
  lastSave.finalMs = finished - started;
  lastSave.total = timingSave ? finished - saveStarted : lastSave.finalMs;
  timingSave = false;
  if (!ok) {
    char message[160];
    snprintf(message, sizeof(message), "State save failed: %s elapsed_ms=%u", flushError,
             unsigned(uint32_t(millis() - started)));
    diagnosticEvent(message);
  }
  return ok;
}
void loop() {
#ifdef ARDUINO_ARCH_ESP32
  uint32_t step = micros();
#endif
  loopClocks();
#if defined(ARDUINO_ARCH_ESP32) && MESHCORE_ONCHIP_BOT && MESHCORE_MAST_ADMIN
  servicePacketPrograms();
#endif
#ifdef ARDUINO_ARCH_ESP32
  static uint32_t lastClockCheck = 0;
  static bool clockKnown = false, clockTrusted = false;
  if (uint32_t(millis() - lastClockCheck) >= 1000) {
    lastClockCheck = millis();
    uint32_t lower = 0, upper = 0;
    const bool trusted = trustedNetworkTime(lower, upper);
    if (!clockKnown || trusted != clockTrusted) {
      diagnosticEvent(trusted ? "UTC synchronized" : "UTC unavailable; inspect get sntp.current",
                      DiagnosticSubsystem::Clock);
      clockKnown = true;
      clockTrusted = trusted;
    }
  }
#endif
  management.loop();
#ifdef ARDUINO_ARCH_ESP32
  step = measureStep(DispatchStep::Management, step);
#endif
  loopLifecycles();
#ifdef ARDUINO_ARCH_ESP32
  step = measureStep(DispatchStep::Roles, step);
#endif
#if defined(MESHCORE_CLOUD_ROOM) && MESHCORE_CLOUD_ROOM
  loopCloudRoom();
#ifdef ARDUINO_ARCH_ESP32
  step = measureStep(DispatchStep::CloudRoom, step);
#endif
#endif
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  commandBot.loop();
#endif
  if (!refreshRolePresence())
    Serial.println("On-chip role presence reporting unavailable");
#ifdef ARDUINO_ARCH_ESP32
  measureStep(DispatchStep::Bot, step);
#endif
}
uint8_t managementPathWidth() { return management.pathWidth(); }
bool setNativeRolePathWidth(uint8_t width) {
  if (width < 1 || width > 3) return false;
  bool active = management.pathWidth() != 0;
  for (uint8_t i = 0; i < 3; ++i) {
    const auto role = static_cast<Role>(i);
    if (!bootProfile.has(role)) continue;
    if (rolePhase(role) != RolePhase::Running) return false;
    active = true;
  }
  if (!active) return false;
  const bool manager = management.setPathWidth(width);
  const bool repeater = !bootProfile.has(Role::Repeater) || repeaterSetPathWidth(width);
  const bool room = !bootProfile.has(Role::Room) || roomSetPathWidth(width);
  const bool companion = !bootProfile.has(Role::Companion) || companionSetPathWidth(width);
  if (!manager || !repeater || !room || !companion)
    Serial.println("Native role path save failed; partial persistent changes possible");
  return manager && repeater && room && companion;
}
#ifdef COMPANION_SESSIONS_HOST
void stopManagementForTest() {
#if defined(ARDUINO_ARCH_ESP32) && MESHCORE_ONCHIP_BOT && MESHCORE_MAST_ADMIN
  stopPacketPrograms();
#endif
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
  commandBot.stop();
#endif
  management.stop();
  botStatus = {};
  roleMux = nullptr;
}
#endif
} // namespace onchip
