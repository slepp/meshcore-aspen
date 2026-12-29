// SPDX-License-Identifier: Apache-2.0
#if defined(MESHCORE_ONCHIP_BOT) && MESHCORE_ONCHIP_BOT
#include "CommandBot.h"
#include "OwnedPacket.h"
#include "BotSignal.h"
#include "BotHttpsProbe.h"
#include "BotRegistry.h"
#include "AdaptiveAdmission.h"
#include "Config.h"
#include "BuildClock.h"
#ifndef ONCHIP_PRODUCT_VERSION
#define ONCHIP_PRODUCT_VERSION ""
#endif
#include "RoleStorage.h"
#include "ReplyRouting.h"
#include "BotLearnedState.h"
#include "CheckpointTask.h"
#include "MastAdmin.h"
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/SimpleMeshTables.h>
#include <helpers/SensorManager.h>
#include <cmath>
#include <algorithm>
#include <cstdarg>
#include <cassert>
#include <memory>
#if !defined(NRF52_PLATFORM) && !(defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE)
#include "RoleProfile.h"
#endif
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
#include <ctime>
#endif
#ifdef ARDUINO_ARCH_ESP32
#include <WiFi.h>
#endif
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST) || defined(NRF52_PLATFORM)
#include <target.h>
#endif

namespace onchip {
namespace {
CommandBot *instance;
constexpr unsigned BotPacketCapacity = 4;
constexpr char AdaptivePolicyFault[] = "Adaptive policy unreadable; bot adaptive off";
static_assert(sizeof(AdaptivePolicyFault) <= sizeof(RadioDashboard::RoleStatus::fault),
              "Adaptive policy fault must fit dashboard status");
constexpr uint8_t NativeTelemetryRequest = 0x03;
// Repeater aliases and group names: a lowercase letter, then lowercase letters,
// digits, '-' or '_', 1..16 bytes in all.
bool repeaterName(const char *name) {
  const size_t length = strlen(name);
  if (!length || length > 16 || name[0] < 'a' || name[0] > 'z') return false;
  for (size_t i = 1; i < length; ++i)
    if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') ||
          name[i] == '-' || name[i] == '_')) return false;
  return true;
}
// Appends to a fixed buffer with snprintf truncation: `length` counts every
// byte offered, and the buffer holds the first `capacity - 1` of them.
struct TextOut {
  char *buffer;
  size_t capacity, length = 0;
  void add(const char *text, size_t limit = SIZE_MAX) {
    for (; *text && limit; ++text, --limit, ++length)
      if (length + 1 < capacity) buffer[length] = *text;
  }
  void finish() { if (capacity) buffer[length < capacity ? length : capacity - 1] = 0; }
};
// Comma-separated aliases of the targets a group selects.
void addGroupMembers(TextOut &out, const BotRepeaterPolicy &policy, const BotRepeaterPolicy::Group &group) {
  const size_t start = out.length;
  for (unsigned i = 0; i < BotRepeaterLimit; ++i)
    if (group.members & (1u << i)) {
      if (out.length != start) out.add(",");
      out.add(policy.targets[i].alias);
    }
}
constexpr size_t ReadMarkerSize = 7;
void readMarker(char *output, const uint8_t *request) {
  snprintf(output, ReadMarkerSize + 1, "[q:%02x] ", request[0]);
}
namespace bot_pool {
#define ONCHIP_PACKET_CAPACITY BotPacketCapacity
#include "support/PacketPool.h"
#include "support/PacketPool.inc"
#undef ONCHIP_PACKET_CAPACITY
}
struct BotPackets : bot_pool::StaticPoolPacketManager {
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
  struct Scheduled {
    const mesh::Packet *packet = nullptr;
    uint32_t due = 0;
  } scheduled[BotPacketCapacity]{};
  void queueInbound(mesh::Packet *packet, uint32_t due) override {
    Scheduled *slot = nullptr;
    for (auto &entry : scheduled) if (!entry.packet) { slot = &entry; break; }
    assert(slot);
    *slot = {packet, due};
    StaticPoolPacketManager::queueInbound(packet, due);
  }
  mesh::Packet *getNextInbound(uint32_t now) override {
    auto *packet = StaticPoolPacketManager::getNextInbound(now);
    for (auto &entry : scheduled) if (entry.packet == packet) entry = {};
    return packet;
  }
  uint32_t nextInboundWait(uint32_t now) const {
    uint32_t wait = UINT32_MAX;
    for (const auto &entry : scheduled) if (entry.packet) botEarlier(wait, now, entry.due);
    return wait;
  }
#endif
  AdaptiveAdmission *admission = nullptr;
  struct Reception {
    const mesh::Packet *packet = nullptr;
    float rssi = 0, snr = 0;
  } receptions[BotPacketCapacity]{};
  BotPackets() : StaticPoolPacketManager(BotPacketCapacity) {}
  bool capture(const mesh::Packet *packet, float rssi, float snr) {
    for (auto &entry : receptions)
      if (!entry.packet) {
        entry = {packet, rssi, snr};
        return true;
      }
    return false;
  }
  const Reception *reception(const mesh::Packet *packet) const {
    for (const auto &entry : receptions)
      if (entry.packet == packet) return &entry;
    return nullptr;
  }
  void free(mesh::Packet *packet) override {
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
    for (auto &entry : scheduled) if (entry.packet == packet) entry = {};
#endif
    if (admission) admission->released(millis(), packet);
    for (auto &entry : receptions)
      if (entry.packet == packet) entry = {};
    StaticPoolPacketManager::free(packet);
  }
};
struct Tables : SimpleMeshTables {
  bool wasSeen(const mesh::Packet *packet) override {
    // Multi-test needs copies arriving along different paths. Authentication
    // and bounded request-level dedup still run for every addressed text copy.
    return packet->getPayloadType() == PAYLOAD_TYPE_TXT_MSG ||
                   packet->getPayloadType() == PAYLOAD_TYPE_GRP_TXT
               ? false : SimpleMeshTables::wasSeen(packet);
  }
};
void wipe(void *memory, size_t size) {
  auto *bytes = static_cast<volatile uint8_t *>(memory);
  while (size--) *bytes++ = 0;
}
bool samePath(const BotPath &a, const BotPath &b) {
  return a.known == b.known && a.width == b.width && a.count == b.count &&
         !memcmp(a.bytes, b.bytes, a.size());
}
const char *commandErrorMessage(const char *error) {
  if (!strncmp(error, "[string \"", 9)) {
    const char *location = strstr(error + 9, "\"]:");
    if (location) {
      const char *line = location + 3;
      const char *end = line;
      while (*end >= '0' && *end <= '9') ++end;
      if (end != line && end[0] == ':' && end[1] == ' ') error = end + 2;
    }
  }
  if (!strcmp(error, "Native TRACE timed out"))
    return "TRACE timed out; no reply received";
  return error;
}
}

struct CommandBot::Core : mesh::Mesh {
  struct Contact;
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
  OwnerSendSink ownerSendSink = nullptr;
  OwnerInboxSink ownerInboxSink = nullptr;
  struct OwnerSend {
    uint8_t id[16]{}, state = 0, flags = 0, reason = 0;
    uint32_t ack = 0, at = 0;
    mesh::Packet *packet = nullptr;
    bool used = false;
  } ownerSends[4];
  struct OwnerSeen {
    uint8_t hash[16]{};
    uint32_t at = 0;
    bool used = false;
  } ownerSeen[64];
  void ownerState(OwnerSend &entry, uint8_t state, uint8_t reason = 0) {
    entry.state = state; entry.reason = reason;
    if (ownerSendSink) ownerSendSink(entry.id, state, entry.flags, reason);
  }
  void ownerTick() {
    for (auto &entry : ownerSends)
      if (entry.used && entry.state < 4 && uint32_t(millis() - entry.at) >= 45000)
        ownerState(entry, 6, 7);
  }
  void ownerMessage(const Contact &sender, mesh::Packet *packet, const uint8_t *data, size_t size);
  void ownerSend(const uint8_t request[16], const uint8_t recipient[32], const uint8_t *text, size_t size);
#endif
  struct Contact {
    mesh::Identity id;
    uint32_t advert = 0, heard = 0;
    uint32_t routeAt = 0, acceptedUtc = 0, heardUtc = 0, routeUtc = 0;
    uint8_t signedAdvert[255]{}, signedSize = 0;
    bool learnedRoute = false;
    bool loginKnown = false;
    uint8_t loginPermissions = 0;
    bool used = false;
    char name[33]{};
    uint32_t observedAt = 0;
    uint8_t observedWidth = 0, observedHops = 0;
    bool local = false, measured = false, observed = false;
    bool ackSent = false;
    uint32_t ackAt = 0;
    uint8_t ackHash[4]{};
    float rssi = 0, snr = 0;
    PeerRoute route;
  } contacts[16];
  BotLearnedState learned;
#if !defined(NRF52_PLATFORM)
  ContactRefresh localAdverts;
#endif
  uint16_t learnedRemaining = 0;
  bool learnedClockBlocked = false, learnedMore = false;
  uint32_t liveFrequency = 0, liveBandwidth = 0;
  uint8_t liveSf = 0, liveCr = 0;
  bool livePhyKnown = false;
  uint32_t contactRecoveryAt = 0, contactsRecovered = 0, contactRecoveryRejected = 0;
  bool contactRecoveryStarted = false;
  uint8_t matches[16]{};
  struct Seen {
    uint8_t request[16]{};
    uint32_t at = 0, ackAt = 0;
    bool used = false;
  } seen[64];
  struct Credit {
    uint32_t at = 0, airtime = 0;
    bool used = false;
  } credit[62];
  Credit noticeCredit{};
  // One-byte peer-hash collisions must not turn our reflected ciphertext into caller input.
  struct Sent {
    uint8_t digest[16]{};
    uint32_t at = 0;
    bool used = false;
  } sent[32];
  unsigned nextSent = 0;
  struct Forwarded {
    uint8_t digest[16]{};
    uint32_t at = 0;
    bool used = false;
  } forwarded[16];
  BotForwardPolicy forwarding;
  uint32_t forwardGrant = 1;
  BotMeshPolicy meshPolicy;
  uint32_t meshGrant = 1;
  BotRepeaterPolicy repeaterPolicy;
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST) || defined(BOT_HOST_RUNNER)
  struct FloodSave {
    BotRepeaterPolicy policy;
    uint32_t elapsed = 0;
    bool write() {
      const uint32_t start = millis();
      const bool ok = saveBotRepeaterPolicy(policy);
      elapsed = millis() - start;
      return ok;
    }
  };
  CheckpointTask<FloodSave> floodWriter;
#endif
  struct RepeaterState {
    BotRepeaterSnapshot snapshot{};
    uint64_t sampledMs = 0, requestedMs = 0;
    uint32_t requestedUtc = 0;
    uint32_t due = 0, floodAt = 0, loginTimestamp = 0;
    uint8_t failures = 0;
    bool flooded = false;
  } repeaters[BotRepeaterLimit];
  uint32_t repeaterGrant = 1;
  uint32_t repeaterCliSequence = 0;
  mesh::Packet *adminReplyPacket = nullptr;
  uint32_t adminReplyTicket = 0;
  BotReminderDispatch reminder{};
  mesh::Packet *reminderPacket = nullptr;
  uint32_t reminderDeadline = 0;
  bool reminderActive = false;
  ReplyRouting routing;
  BotRadioPolicy policy;
  BotTargetAliases targetAliases;
  AdaptiveAdmission adaptive;
  const char *capacityError = nullptr;
  // Set when the last capacity() refusal clears by itself: the estimate fits an empty budget.
  bool capacityTransient = false;
  bool replyWaiting = false;
  static constexpr uint32_t DeferredReplyMs = 60000, DeferredReplyRetryMs = 250;
  mesh::GroupChannel channels[BotRadioPolicy::ChannelLimit]{};
  const char *lastAdmission = "none";
  uint32_t admissionAt = 0, admissionWait = 0, noticeAt = 0;
  bool noticeSent = false;
  Tables tables;
  BotPackets packets;
  CommandBot &owner;
  Counters stats{};
  struct Invocation {
    struct BestPaths {
      struct Candidate {
        PeerRoute route;
        uint32_t elapsed = 0;
        uint8_t attempts = 0, received = 0;
        const char *name = nullptr;
      } candidates[3];
      PeerRoute original;
      uint32_t until = 0, probeAt = 0;
      uint8_t count = 0, next = 0;
    } best;
    bool used = false, collecting = false, deferred = false, cancelled = false, suppressReply = false;
    uint32_t job = 0, collectionStart = 0;
    uint32_t notBefore = 0, adminTicket = 0;
#if MESHCORE_MAST_ADMIN && !defined(NRF52_PLATFORM)
    uint32_t replayTicket = 0;
#endif
    uint8_t dmTarget[32]{};
    BotEvent event{};
    uint8_t secret[32]{};
    mesh::GroupChannel groupChannel{};
    PeerRoute route, returnRoute;
    BotIoRequest io{};
    BotIoResult result{};
    mesh::Packet *outbound = nullptr;
    uint32_t deadline = 0, expectedAck = 0, rxAckAt = 0, traceTag = 0, traceAuth = 0;
    bool ioPending = false, ackExpected = false, acked = false, overflow = false;
    bool findPathWaiting = false;
    // A finished command whose reply waits for TX airtime budget; the slot stays reserved meanwhile.
    bool replyDeferred = false;
    BotAction replyAction{};
    uint32_t replyRetryAt = 0, replyUntil = 0;
    bool waitingForCooldown = false;
    bool repeaterCommandWaiting = false;
    bool repeaterCommandRepair = false, repeaterCommandRepaired = false;
    char repeaterCliPrefix[3]{};
    struct Received {
      BotPacketInfo info{};
      char text[BotReplyLimit + 1]{};
      uint8_t digest[16]{};
      uint32_t at = 0;
    } received[BotReceiveLimit], offered;
    uint8_t hashes[BotReceiveDedupLimit][16]{};
    unsigned rxCount = 0, hashCount = 0;
    uint32_t nextPacket = 0, traceAt = 0, traceJob = 0, lastRadioJob = 0;
    uint8_t traceRoute[BotTraceLimit]{}, traceSize = 0, traceWidth = 0;
    BotTraceInfo traceResult{};
    bool traceActive = false, traceReady = false, traceTransmitted = false;
    bool lastQueued = false, lastTransmitted = false;
    uint32_t repeaterTag = 0;
    int8_t repeaterIndex = -1;
    bool repeaterResponse = false, pathReady = false;
  } invocations[BotJobLimit];
  uint32_t nextJob = 0, sentTimestamp = 0;
  bool sourceResultReady = false,
       initializing = true, initialized = false, administratorBlocked = false, sharedState = false,
       homeAccess = false;
  uint32_t lastAdvert = 0, lastRxDropped = 0;
  uint32_t initializationRetryAt = 0;
  unsigned initializationRetries = 0;
  BotWorker::Result sourceResult{};
  void audit(const BotEvent &event, uint32_t job, const char *phase, const char *outcome) {
#if !ONCHIP_BOT_COMPACT_PROFILE
    if (event.kind != BotEvent::Command) return;
    const auto quoted = [](const char *text, char (&out)[67]) {
      size_t size = 0;
      out[size++] = '"';
      for (unsigned i = 0; i < 32 && text[i]; ++i) {
        const unsigned char byte = text[i];
        if (byte == '"' || byte == '\\') out[size++] = '\\';
        out[size++] = byte >= 32 && byte <= 126 ? char(byte) : '?';
      }
      out[size++] = '"'; out[size] = 0;
    };
    char actor[67]{}, channel[67]{};
    if (event.authenticated) {
      for (unsigned i = 0; i < 32; ++i)
        snprintf(actor + 2 * i, sizeof(actor) - 2 * i, "%02x", event.sender[i]);
    } else quoted(event.nickname, actor);
    quoted(event.channel, channel);
    owner.diagnostic("Bot audit phase=%s job=%u command=%s method=%s carrier=%s auth=%u targeted=%u actor=%s channel=%s outcome=%s\n",
                     phase, job, botThreadName(event.name, strlen(event.name)) ? event.name : "invalid",
                     event.channelVerified ? "channel" : "dm",
                     event.local ? "reflection" : event.engineOrigin ? "engine" : "rf",
                     unsigned(event.authenticated), unsigned(event.targeted), actor, channel, outcome);
#endif
  }
  uint32_t eventAt = 0, startupGeneration[2]{}, sampledGeneration = 0;
  uint32_t scheduledGeneration = 0, scheduledAt = 0;
  bool discovery = false, discoverySent = false;
  uint32_t discoveryAt = 0;
  bool scheduledDeferred = false;
  bool eventRateSet = false, connectivityKnown = false, nodeKnown = false;
  BotNodeSnapshot previousEventNode{};
  Seen eventSeen[16]{};

  explicit Core(CommandBot &bot)
      : Mesh(bot.radio_, bot.millis_, bot.rng_, bot.rtc_, packets, tables), owner(bot) {
    packets.admission = &adaptive;
  }
  static const uint8_t *principal(const BotEvent &event) {
    static const uint8_t service[32]{};
    return event.authenticated ? event.sender : event.channelVerified ? event.channelId : service;
  }
  bool sampleAdmission() {
    mesh::QueuedRadioStats queue;
    if (!owner.radio_.getQueuedRadioStats(queue)) return false;
    adaptive.sample(millis(), queue.generation, queue.aggregate_rf_ms,
                    owner.radio_.receivedAirtimeMs(), queue.aggregate_queued);
    return true;
  }
  AdaptiveAdmission::Reason admitWork(const BotEvent &event) {
    unsigned active = 0, own = 0;
    for (const auto &job : invocations) if (job.used) {
      ++active;
      if (!memcmp(principal(job.event), principal(event), 32)) ++own;
    }
    active = std::max(active, owner.worker_.jobsInUse());
    const unsigned addresses = event.channelVerified ? 1 : 2;
    const uint32_t quantum = owner.radio_.getEstAirtimeFor(2 + addresses + CIPHER_MAC_SIZE + CIPHER_BLOCK_SIZE);
    return adaptive.work(millis(), principal(event), sampleAdmission(), active, own, quantum);
  }
  void reject(const char *message) {
    ++stats.rejected;
    owner.fault(message);
  }
  bool canInvoke(const BotEvent &event) const {
    unsigned collecting = 0, custom = 0;
    for (const auto &invocation : invocations) if (invocation.collecting || invocation.deferred) {
      ++collecting;
      if (!botReservedCommand(invocation.event.name)) ++custom;
    }
    return owner.worker_.canInvoke(event, collecting, custom);
  }
  bool emit(BotEvent &event) {
    const unsigned bit = 1u << (unsigned(event.kind) - 1);
    if (!(owner.worker_.eventMask() & bit) || !initialized || administratorBlocked || sourceResultReady)
      return false;
    const uint32_t now = millis();
    if ((eventRateSet && uint32_t(now - eventAt) < 1000) || nextJob == UINT32_MAX) {
      ++stats.eventsDropped; return false;
    }
    owner.nodeSnapshot(event.node);
    event.sharedState = sharedState;
    event.homeAccess = event.forwardAccess = event.reminderAccess = false;
    policy.bindStorage(event);
    if (!(event.policyFlags & BotRadioPolicy::BareExecute)) { ++stats.eventsDropped; return false; }
    Invocation *scheduled = nullptr;
    if (event.kind == BotEvent::Scheduled) {
      for (auto &job : invocations) if (!job.used) { scheduled = &job; break; }
      if (!scheduled) { ++stats.eventsDropped; return false; }
    }
    if (admitWork(event) != AdaptiveAdmission::Allowed ||
        !canInvoke(event) || !owner.worker_.invoke(event, nextJob + 1)) { ++stats.eventsDropped; return false; }
    if (scheduled) {
      *scheduled = {};
      scheduled->used = true; scheduled->job = nextJob + 1; scheduled->event = event;
    }
    ++nextJob; ++stats.eventsQueued; eventRateSet = true; eventAt = now; return true;
  }
  void messageEvent(mesh::Packet *packet, const BotEvent &original, const char *text, size_t size) {
    if (!(owner.worker_.eventMask() & 4) || original.local || !size || size > BotTextLimit) return;
    for (size_t i = 0; i < size; ++i) if (text[i] < 32 || text[i] > 126) return;
    const uint32_t now = millis();
    Seen *slot = nullptr;
    for (auto &seen : eventSeen) {
      if (seen.used && uint32_t(now - seen.at) < 120000) {
        if (!memcmp(seen.request, original.request, 16)) return;
      } else if (!slot) slot = &seen;
    }
    if (!slot) { ++stats.eventsDropped; return; }
    BotEvent event = original;
#ifdef MESH_PACKET_ENGINE_API
    event.engineOrigin = packet->_engineOrigin;
    event.reflectionOrigin = packet->_reflectionOrigin;
#endif
    event.kind = BotEvent::Message;
    memcpy(event.message, text, size); event.message[size] = 0;
    event.routeType = packet->getRouteType();
    if (packet->isRouteFlood()) {
      event.path.known = true; event.path.width = packet->getPathHashSize();
      event.path.count = packet->getPathHashCount();
      memcpy(event.path.bytes, packet->path, event.path.size());
    }
    const auto *signal = packets.reception(packet);
    event.signal = signal && std::isfinite(signal->rssi) && std::isfinite(signal->snr) &&
        signal->rssi >= -150 && signal->rssi <= 0 && signal->snr >= -32 && signal->snr <= 32;
    if (event.signal) { event.rssi = signal->rssi; event.snr = signal->snr; }
    const auto configuration = owner.radio_.configuration();
    event.frequency = configuration.freq_hz; event.bandwidth = configuration.bw_hz;
    event.sf = configuration.sf; event.cr = configuration.cr;
    if (emit(event)) {
      *slot = {};
      slot->used = true; slot->at = now; memcpy(slot->request, original.request, 16);
    }
  }
  bool scheduledActive() const {
    for (const auto &job : invocations)
      if (job.used && job.event.kind == BotEvent::Scheduled) return true;
    return false;
  }
  void statusEvents() {
    if (!initialized || initializing || administratorBlocked || sourceResultReady) return;
    if (sampledGeneration != owner.worker_.sourceGeneration()) {
      sampledGeneration = owner.worker_.sourceGeneration();
      connectivityKnown = nodeKnown = false;
    }
    BotEvent event;
    owner.nodeSnapshot(event.node);
    const auto snapshot = event.node;
    if (scheduledGeneration != owner.worker_.runtimeGeneration(BotWorker::Lua)) {
      scheduledGeneration = owner.worker_.runtimeGeneration(BotWorker::Lua);
      scheduledAt = millis(); scheduledDeferred = false;
    }
    const uint32_t seconds = owner.worker_.scheduleSeconds();
    // A radio request can outlive the period. Leave one tick due until
    // the event releases its slot, then resume from the actual start.
    if (seconds && uint32_t(millis() - scheduledAt) >= seconds * 1000) {
      if (scheduledActive()) {
        if (!scheduledDeferred) ++stats.scheduledDeferred;
        scheduledDeferred = true;
        return;
      }
      scheduledDeferred = false;
      scheduledAt = millis();
      event.kind = BotEvent::Scheduled;
      event.runtimeMask = 1u << BotWorker::Lua;
      emit(event);
      return;
    }
    for (auto runtime : {BotWorker::Lua, BotWorker::Wasm}) {
      if ((owner.worker_.eventMask(runtime) & 1) &&
          startupGeneration[runtime] != owner.worker_.runtimeGeneration(runtime)) {
        event.kind = BotEvent::Startup;
        event.runtimeMask = 1u << runtime;
        if (emit(event)) startupGeneration[runtime] = owner.worker_.runtimeGeneration(runtime);
        return;
      }
    }
    if ((owner.worker_.eventMask() & 2) &&
        (!connectivityKnown || snapshot.wifiKnown != previousEventNode.wifiKnown ||
         snapshot.wifiConnected != previousEventNode.wifiConnected)) {
      event.kind = BotEvent::Connectivity;
      if (emit(event)) {
        connectivityKnown = true; previousEventNode.wifiKnown = snapshot.wifiKnown;
        previousEventNode.wifiConnected = snapshot.wifiConnected;
      }
      return;
    }
    if ((owner.worker_.eventMask() & 8) &&
        (!nodeKnown || snapshot.ready != previousEventNode.ready || snapshot.fault != previousEventNode.fault ||
         snapshot.rolesKnown != previousEventNode.rolesKnown || snapshot.selectedRoles != previousEventNode.selectedRoles ||
         snapshot.readyRoles != previousEventNode.readyRoles)) {
      event.kind = BotEvent::NodeStatus;
      if (emit(event)) {
        nodeKnown = true; previousEventNode.ready = snapshot.ready; previousEventNode.fault = snapshot.fault;
        previousEventNode.rolesKnown = snapshot.rolesKnown; previousEventNode.selectedRoles = snapshot.selectedRoles;
        previousEventNode.readyRoles = snapshot.readyRoles;
      }
    }
  }
  bool messageTimestamp(uint32_t &value) {
    const auto now = getRTCClock()->getCurrentTime();
    if (sentTimestamp == UINT32_MAX) { reject("Bot message timestamp exhausted"); return false; }
    value = now > sentTimestamp ? now : sentTimestamp + 1;
    sentTimestamp = value;
    return true;
  }
  bool allowPacketForward(const mesh::Packet *) override { return false; }
  int searchChannelsByHash(const uint8_t *hash, mesh::GroupChannel dest[], int maximum) override {
    int count = 0;
    for (unsigned i = 0; i < BotRadioPolicy::ChannelLimit && count < maximum; ++i)
      if (policy.membership(i).name[0] && hash[0] == channels[i].hash[0])
        dest[count++] = channels[i];
    return count;
  }
  void rememberOutbound(const mesh::Packet *packet) {
    if (packet->getPayloadType() != PAYLOAD_TYPE_TXT_MSG &&
        packet->getPayloadType() != PAYLOAD_TYPE_GRP_TXT) return;
    auto &entry = sent[nextSent++ % 32];
    mesh::Utils::sha256(entry.digest, sizeof(entry.digest), packet->payload, packet->payload_len);
    entry.at = millis(); entry.used = true;
  }
  void logRx(mesh::Packet *packet, int, float) override {
    // This hook runs before native flood deferral; pool release clears the
    // snapshot so a recycled packet cannot inherit another reception's signal.
    if (!packets.capture(packet, owner.radio_.getLastRSSI(), owner.radio_.getLastSNR()))
      owner.fault("Bot receive metadata capacity exhausted");
  }
  mesh::DispatcherAction onRecvPacket(mesh::Packet *p) override {
    const unsigned type = p->getPayloadType();
    if (p->getPayloadVer() != PAYLOAD_VER_1 ||
        !mesh::Packet::isValidPathLen(p->path_len)) {
      // Any node on the PHY can send these; count them without replacing a real fault.
      ++stats.malformed;
      return ACTION_RELEASE;
    }
    // Reject malformed ciphertext before entering the pinned native decoder.
    if (type == PAYLOAD_TYPE_ADVERT) {
      if (p->payload_len < 32 + 4 + 64 || p->payload_len > 132) {
        ++stats.malformed;
        return ACTION_RELEASE;
      }
    } else if (type == PAYLOAD_TYPE_TXT_MSG || type == PAYLOAD_TYPE_PATH || type == PAYLOAD_TYPE_REQ ||
               type == PAYLOAD_TYPE_RESPONSE ||
               type == PAYLOAD_TYPE_GRP_TXT) {
      const unsigned overhead = type == PAYLOAD_TYPE_GRP_TXT ? 3 : 4;
      if (p->payload_len < overhead + 16 || p->payload_len > MAX_PACKET_PAYLOAD ||
          (p->payload_len - overhead) % 16) {
        ++stats.malformed;
        return ACTION_RELEASE;
      }
      if (type == PAYLOAD_TYPE_TXT_MSG || type == PAYLOAD_TYPE_GRP_TXT) {
        uint8_t digest[16];
        mesh::Utils::sha256(digest, sizeof(digest), p->payload, p->payload_len);
        for (const auto &entry : sent)
          if (entry.used && uint32_t(millis() - entry.at) < 120000 &&
              !memcmp(entry.digest, digest, sizeof(digest))) return ACTION_RELEASE;
      }
    } else if (type == PAYLOAD_TYPE_TRACE) {
      if (!p->isRouteDirect() || p->payload_len < 9 || p->payload_len > MAX_PACKET_PAYLOAD ||
          p->path_len >= MAX_PATH_SIZE || p->payload[8] > 3 ||
          (p->payload_len - 9) % (1u << p->payload[8])) {
        ++stats.malformed; return ACTION_RELEASE;
      }
    } else if (type == PAYLOAD_TYPE_ACK) {
      // A local copy must not occupy the RF ACK dedup entry.
      if (p->_localReflection) return ACTION_RELEASE;
      if (p->payload_len < 4 || p->payload_len > MAX_PACKET_PAYLOAD) {
        ++stats.malformed; return ACTION_RELEASE;
      }
    } else {
      return ACTION_RELEASE;
    }
    return Mesh::onRecvPacket(p);
  }
  uint32_t learnedUtc() const {
    uint32_t earliest = 0, latest = 0;
    return trustedNetworkTime(earliest, latest) ? earliest : 0;
  }
  void heardContact(Contact &contact, bool refresh = false) {
    contact.heard = millis(); contact.heardUtc = learnedUtc();
    learned.changed(millis(), refresh);
  }
  void learnedPath(Contact &contact) {
    contact.learnedRoute = true;
    if (!contact.acceptedUtc) contact.acceptedUtc = learnedUtc();
    contact.routeAt = millis(); contact.routeUtc = learnedUtc();
    heardContact(contact);
  }
  bool signedContact(Contact &contact, const uint8_t *raw, uint8_t size) {
    mesh::Packet packet{};
    if (!size || !packet.readFrom(raw, size) || packet.getPayloadVer() != PAYLOAD_VER_1 ||
        packet.getPayloadType() != PAYLOAD_TYPE_ADVERT ||
        !mesh::Packet::isValidPathLen(packet.path_len) || packet.payload_len < 100 ||
        packet.payload_len > 100 + MAX_ADVERT_DATA_SIZE ||
        memcmp(packet.payload, contact.id.pub_key, 32)) return false;
    const size_t dataSize = packet.payload_len - 100;
    uint8_t message[36 + MAX_ADVERT_DATA_SIZE]{};
    memcpy(message, packet.payload, 36); memcpy(message + 36, packet.payload + 100, dataSize);
    AdvertDataParser advert(packet.payload + 100, dataSize);
    if (!contact.id.verify(packet.payload + 36, message, 36 + dataSize) ||
        !advert.isValid() || !advert.hasName()) return false;
    contact.advert = queued_tx::get32(packet.payload + 32);
    memcpy(contact.signedAdvert, raw, size); contact.signedSize = size;
    snprintf(contact.name, sizeof(contact.name), "%.32s", advert.getName());
    for (char *p = contact.name; *p; ++p)
      if (static_cast<unsigned char>(*p) < 32 || static_cast<unsigned char>(*p) > 126) *p = '?';
    return true;
  }
  bool learnedPhy() const {
    const auto profile = owner.radio_.configuration();
    return learned.data.frequency == profile.freq_hz && learned.data.bandwidth == profile.bw_hz &&
           learned.data.sf == profile.sf && learned.data.cr == profile.cr;
  }
  void restoreLearned() {
    learned.load(self_id.pub_key);
    learnedRemaining = UINT16_MAX;
    expireLearned();
  }
  void expireLearned(bool drain = false) {
    const auto profile = owner.radio_.configuration();
    if (livePhyKnown && (liveFrequency != profile.freq_hz || liveBandwidth != profile.bw_hz ||
        liveSf != profile.sf || liveCr != profile.cr)) {
      for (auto &contact : contacts) if (contact.used && contact.learnedRoute) {
        contact.route = {}; contact.routeUtc = 0; contact.learnedRoute = false;
        learned.changed(millis());
      }
    }
    liveFrequency = profile.freq_hz; liveBandwidth = profile.bw_hz;
    liveSf = profile.sf; liveCr = profile.cr; livePhyKnown = true;
    for (auto &contact : contacts) if (contact.used && contact.learnedRoute &&
        uint32_t(millis() - contact.routeAt) >= BotLearnedState::RouteSeconds * 1000) {
      contact.route = {}; contact.routeUtc = 0; contact.learnedRoute = false;
      learned.changed(millis());
    }
    const uint32_t utc = learnedUtc();
    // Keep the original receipt times while UTC is unavailable. A reboot never renews cache age.
    learnedMore = false;
    learnedClockBlocked = !utc && learnedRemaining;
    if (!utc) return;
    if (learnedRemaining) {
      // Check at most one signature per dispatch. Only future receipts wait
      // for the clock. Never retry a rejected signature on an unrelated tick.
      bool checkedAdvert = false;
      static_assert(sizeof(learned.data.entries) / sizeof(learned.data.entries[0]) == 16,
                    "One pending bit per saved contact");
      for (unsigned i = 0; i < 16; ++i) {
        const uint16_t bit = 1u << i;
        if (!(learnedRemaining & bit)) continue;
        const auto &entry = learned.data.entries[i];
        if (!entry.advertSize && entry.routeLength == 0xff) { learnedRemaining &= ~bit; continue; }
        if (utc < entry.acceptedUtc) { learnedClockBlocked = true; continue; }
        if (!drain && checkedAdvert && entry.advertSize) { learnedMore = true; continue; }
        learnedRemaining &= ~bit;
        if (!entry.acceptedUtc || utc - entry.acceptedUtc >= BotLearnedState::ContactSeconds) continue;
        Contact *slot = nullptr; bool known = false;
        for (auto &contact : contacts) {
          if (contact.used && contact.id.matches(entry.key)) { known = true; break; }
          if (!contact.used && !slot) slot = &contact;
        }
        if (known || !slot) continue;
        if (entry.advertSize) checkedAdvert = true;
        Contact candidate{}; candidate.id = mesh::Identity(entry.key);
        if (candidate.id.matches(self_id.pub_key) ||
            (entry.advertSize ? !signedContact(candidate, entry.advert, entry.advertSize) :
                              repeaterIndex(entry.key) < 0)) { ++learned.rejected; continue; }
        candidate.used = true; candidate.acceptedUtc = entry.acceptedUtc;
        candidate.heardUtc = entry.heardUtc; candidate.routeUtc = entry.routeUtc;
        candidate.heard = millis() - (BotLearnedState::FreshRouteSeconds * 1000);
        if (learnedPhy() && entry.routeLength != 0xff && entry.routeUtc && utc >= entry.routeUtc &&
            utc - entry.routeUtc < BotLearnedState::RouteSeconds && entry.heardUtc &&
            utc >= entry.heardUtc && utc - entry.heardUtc < BotLearnedState::RouteSeconds) {
          candidate.route.learn(entry.route, entry.routeLength); candidate.route.scoped = entry.scope;
          candidate.learnedRoute = true;
          candidate.routeAt = millis() - (utc - entry.routeUtc) * 1000;
          candidate.heard = millis() - (utc - entry.heardUtc) * 1000;
        }
        *slot = candidate; ++learned.restored;
      }
    }
    for (auto &contact : contacts) if (contact.used) {
      if (!contact.acceptedUtc && contact.observed && uint32_t(millis() - contact.observedAt) < (BotLearnedState::FreshRouteSeconds * 1000)) {
        contact.acceptedUtc = utc - uint32_t(millis() - contact.observedAt) / 1000;
        contact.heardUtc = utc - uint32_t(millis() - contact.heard) / 1000;
        if (contact.learnedRoute && !contact.routeUtc && uint32_t(millis() - contact.routeAt) < (BotLearnedState::FreshRouteSeconds * 1000))
          contact.routeUtc = utc - uint32_t(millis() - contact.routeAt) / 1000;
        learned.changed(millis());
      }
      if (contact.learnedRoute && contact.routeUtc && utc < contact.routeUtc) {
        contact.route = {}; contact.routeUtc = 0; contact.learnedRoute = false;
        learned.changed(millis());
      }
      if (contact.acceptedUtc && utc >= contact.acceptedUtc &&
          utc - contact.acceptedUtc >= BotLearnedState::ContactSeconds) {
        contact = {}; learned.changed(millis());
      }
    }
  }
  using Save = BotLearnedState::Save;
  bool checkpointLearned(Save mode = Save::Periodic) {
    learned.finish(mode == Save::Flush);
    if (!learned.dirty || learned.busy() ||
        (mode == Save::Periodic && learned.wait(millis(), owner.deploymentBusy_))) return true;
    if (learnedRemaining) return mode != Save::Flush; // Never replace a partially restored snapshot.
    const auto profile = owner.radio_.configuration();
    learned.data.frequency = profile.freq_hz; learned.data.bandwidth = profile.bw_hz;
    learned.data.sf = profile.sf; learned.data.cr = profile.cr;
    for (unsigned i = 0; i < 16; ++i) {
      auto &entry = learned.data.entries[i]; entry = {};
      const auto &contact = contacts[i];
      if (!contact.used || !contact.acceptedUtc || (!contact.signedSize && !contact.learnedRoute)) continue;
      memcpy(entry.key, contact.id.pub_key, 32);
      entry.advertSize = contact.signedSize; memcpy(entry.advert, contact.signedAdvert, contact.signedSize);
      entry.acceptedUtc = contact.acceptedUtc; entry.heardUtc = contact.heardUtc;
      if (contact.learnedRoute) {
        memcpy(entry.route, contact.route.bytes, MAX_PATH_SIZE);
        entry.routeLength = contact.route.length; entry.scope = contact.route.scoped;
        entry.routeUtc = contact.routeUtc;
      }
    }
    return learned.save(millis(), mode);
  }
  void onAdvertRecv(mesh::Packet *packet, const mesh::Identity &id,
                    uint32_t timestamp, const uint8_t *data, size_t size) override {
    AdvertDataParser advert(data, size);
    if (!advert.isValid() || !advert.hasName()) return;
    Contact *slot = nullptr;
    for (auto &contact : contacts) {
      if (contact.used && contact.id.matches(id)) {
        if (timestamp < contact.advert || (timestamp == contact.advert && contact.observed)) return;
        slot = &contact; break;
      }
      if (!slot && !contact.used) slot = &contact;
    }
    // Only recycle a contact when no matching identity or unused slot exists.
    if (!slot) {
      for (auto &contact : contacts) {
        if (contactActive(contact) || repeaterIndex(contact.id.pub_key) >= 0) continue;
        if (contact.observed &&
            uint32_t(millis() - contact.heard) < BotLearnedState::FreshRouteSeconds * 1000) continue;
        slot = &contact;
        break;
      }
    }
    // Any node can advertise a new identity, so a full table counts without taking the fault slot.
    if (!slot) { ++stats.rejected; return; }
    if (!slot->used || !slot->id.matches(id)) *slot = {};
    bool refresh = false;
#if !defined(NRF52_PLATFORM)
    refresh = localAdverts.observe(*packet, slot->used);
#endif
    slot->used = true;
    slot->observed = true;
    slot->id = id; slot->advert = timestamp; heardContact(*slot, refresh);
    slot->acceptedUtc = learnedUtc();
    slot->signedSize = packet->writeTo(slot->signedAdvert);
    snprintf(slot->name, sizeof(slot->name), "%.32s", advert.getName());
    for (char *p = slot->name; *p; ++p)
      if (static_cast<unsigned char>(*p) < 32 || static_cast<unsigned char>(*p) > 126) *p = '?';
    slot->observedAt = millis(); slot->local = packet->_localReflection;
    slot->observedWidth = packet->isRouteFlood() ? packet->getPathHashSize() : 0;
    slot->observedHops = packet->isRouteFlood() ? packet->getPathHashCount() : 0;
    const auto *signal = packets.reception(packet);
    slot->measured = !slot->local && signal && std::isfinite(signal->rssi) && std::isfinite(signal->snr);
    if (slot->measured) { slot->rssi = signal->rssi; slot->snr = signal->snr; }
  }
  bool ownerKey(const BotEvent &event) const {
#if defined(MESHCORE_MAST_ADMIN) && MESHCORE_MAST_ADMIN
    auto *admin = MastAdmin::service();
    return admin && admin->ready() && event.authenticated && !event.local && !event.channel[0] &&
           admin->trusted(event.sender);
#else
    return false;
#endif
  }
  void adminAcknowledged(uint32_t ticket, bool transmitted) {
#if defined(MESHCORE_MAST_ADMIN) && MESHCORE_MAST_ADMIN
    if (ticket && MastAdmin::service()) MastAdmin::service()->acknowledged(ticket, transmitted);
#endif
  }
  void neighbors(unsigned page, char *text, size_t capacity) const {
    unsigned count = 0;
    const uint32_t now = millis();
    const Contact *seen[sizeof(contacts) / sizeof(contacts[0])];
    // Insert the small contact cache in order, keeping ties in slot order.
    // Local reflections carry no RF measurement and follow over-air adverts.
    for (const auto &contact : contacts) {
      if (!contact.used || !contact.observed) continue;
      unsigned i = count++;
      while (i) {
        const auto &prev = *seen[i - 1];
        if (prev.local != contact.local ? contact.local :
            now - prev.observedAt <= now - contact.observedAt) break;
        seen[i] = &prev;
        --i;
      }
      seen[i] = &contact;
    }
    if (!count && page == 1) { snprintf(text, capacity, "No adverts heard"); return; }
    if (!page || page > count) { snprintf(text, capacity, "Error: neighbors has %u pages", count); return; }
    const auto &c = *seen[page - 1];
    char key[9], rx[16] = "direct", route[20] = "unknown", signal[44] = "RF unmeasured";
    for (unsigned i = 0; i < 4; ++i) snprintf(key + 2 * i, 3, "%02x", c.id.pub_key[i]);
    if (c.observedWidth) snprintf(rx, sizeof(rx), "%u hops", c.observedHops);
    if (c.route.length != 0xff)
      snprintf(route, sizeof(route), "%u hops", c.route.length & 63);
    if (c.local) strcpy(signal, "local reflection");
    else if (c.measured) snprintf(signal, sizeof(signal), "RSSI %.0f dBm; SNR %.2g dB", double(c.rssi), double(c.snr));
    char next[32]{};
    if (page < count) snprintf(next, sizeof(next), "; !neighbors %u", page + 1);
    const int size = snprintf(text, capacity, "Seen %u/%u %.20s %s; age %us; heard %s; route %s; %s%s",
             page, count, c.name, key, unsigned(now - c.observedAt) / 1000,
             rx, route, signal, next);
    if (size >= int(capacity))
      snprintf(text, capacity, "Seen %u/%u %s; age %us; heard %s; route %s%s",
               page, count, key, unsigned(now - c.observedAt) / 1000, rx, route, next);
  }
  bool recoverContacts(const uint8_t *hash) {
    if (!owner.contactLookup_ ||
        (contactRecoveryStarted && uint32_t(millis() - contactRecoveryAt) < 1000)) return false;
    contactRecoveryStarted = true;
    contactRecoveryAt = millis();
    unsigned cursor = 0;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
      uint8_t key[32]{}, raw[255]{}, size = 0;
      const unsigned previous = cursor;
      if (!owner.contactLookup_(hash, cursor, key, raw, size)) return true;
      if (cursor <= previous) {
        ++contactRecoveryRejected;
        owner.fault("Bot contact recovery failed: companion lookup cursor did not advance");
        return false;
      }
      mesh::Identity id(key);
      if (!id.isHashMatch(hash)) {
        ++contactRecoveryRejected;
        owner.fault("Bot contact recovery rejected companion key: peer hash mismatch");
        continue;
      }
      if (self_id.matches(key)) continue;
      bool known = false;
      Contact *slot = nullptr, *recyclable = nullptr;
      for (auto &contact : contacts) {
        if (contact.used && contact.id.matches(key)) { known = true; break; }
        if (!slot && !contact.used) slot = &contact;
        if (!recyclable && !contact.observed && !contact.id.isHashMatch(hash) &&
            !contactActive(contact) && repeaterIndex(contact.id.pub_key) < 0)
          recyclable = &contact;
      }
      if (known) continue;
      if (!slot) slot = recyclable;
      if (!slot) {
        ++contactRecoveryRejected;
        owner.fault("Bot contact recovery failed: contact table full (16)");
        return false;
      }
      Contact recovered{}; recovered.id = id;
      if (!signedContact(recovered, raw, size)) {
        ++contactRecoveryRejected;
        owner.fault("Bot contact recovery rejected companion advert: invalid signed advert");
        continue;
      }
      recovered.used = true; recovered.acceptedUtc = learnedUtc();
      *slot = recovered; learned.changed(millis());
      ++contactsRecovered;
    }
    return false;
  }
#ifdef MESH_PACKET_ENGINE_API
  int recoverPeersByHash(const uint8_t *hash) override {
    const auto before = contactsRecovered;
    recoverContacts(hash);
    return contactsRecovered == before ? 0 : searchPeersByHash(hash);
  }
#endif
  int searchPeersByHash(const uint8_t *hash) override {
#ifndef MESH_PACKET_ENGINE_API
    recoverContacts(hash);
#endif
    int count = 0;
    for (unsigned i = 0; i < 16; ++i)
      if (contacts[i].used && contacts[i].id.isHashMatch(hash))
        matches[count++] = i;
    return count;
  }
  void getPeerSharedSecret(uint8_t *secret, int index) override {
    self_id.calcSharedSecret(secret, contacts[matches[index]].id);
  }
  bool onPeerPathRecv(mesh::Packet *packet, int index, const uint8_t *secret,
                      uint8_t *path, uint8_t length, uint8_t extraType,
                      uint8_t *extra, uint8_t extraSize) override {
    if (packet->_localReflection || !mesh::Packet::isValidPathLen(length) ||
        2u + (length & 63u) * ((length >> 6) + 1u) > unsigned(packet->payload_len - 4))
      return false;
    auto &contact = contacts[matches[index]];
    if (extraType == PAYLOAD_TYPE_RESPONSE &&
        findPathResponse(packet, contact, extra, extraSize, path, length)) return false;
    // While a probe is pending, uncorrelated PATH packets cannot replace its
    // fallback or promote the guest login's provisional route.
    for (const auto &job : invocations)
      if (job.used && job.ioPending && routeSearchIo(job) &&
          contact.id.matches(job.io.principal)) {
        if (extraType == PAYLOAD_TYPE_ACK && extraSize >= 4) {
          uint32_t ack = 0; memcpy(&ack, extra, 4); onAckRecv(packet, ack);
        }
        return false;
      }
    const bool monitored = repeaterIndex(contact.id.pub_key) >= 0;
    if (monitored) {
      if (extraType != PAYLOAD_TYPE_RESPONSE || !repeaterResponse(packet, contact, extra, extraSize))
        return false;
    }
    // Only a pending tagged operation may learn from response PATHs. Late
    // guest login/telemetry replies cannot replace a completed probe's cache.
    if (!monitored && extraType == PAYLOAD_TYPE_RESPONSE) return false;
    contact.route.learn(path, length);
    contact.route.scoped = routing.scope(packet);
    learnedPath(contact);
    if (monitored) {
      if (packet->isRouteFlood()) {
        auto *reply = makeReturnPath(contact, secret, packet->path, packet->path_len,
                                     contact.route, contact.id.pub_key);
        if (reply) sendDirect(reply, path, length, 500);
      }
      return false;
    }
    if (extraType == PAYLOAD_TYPE_ACK && extraSize >= 4) {
      uint32_t ack;
      memcpy(&ack, extra, 4);
      onAckRecv(packet, ack);
    }
    return true;
  }
  mesh::Packet *makeReturnPath(const Contact &contact, const uint8_t *secret,
                               const uint8_t *path, uint8_t length,
                               const PeerRoute &outbound, const uint8_t *account) {
    auto *reply = createPathReturn(contact.id, secret, path, length, 0, nullptr, 0);
    if (!reply) { owner.fault("Return path packet capacity exhausted"); return nullptr; }
    if (!capacity(replyAirtime(reply, outbound), true, false, reply, account)) {
      releasePacket(reply);
      owner.fault("Return path not sent: bot airtime budget exhausted");
      return nullptr;
    }
    return reply;
  }
  bool sendFindPathReturn(Invocation &job) {
    if (job.returnRoute.length == 0xff) return false;
    // Keep the login TX owner until its completion, then send the reciprocal
    // PATH before the next request, which otherwise outranks PATH packets.
    if (job.outbound) return true;
    auto *contact = findPathContact(job);
    if (!contact || !owner.worker_.ioCurrent(job.io.token) || !routeSearchCurrent(job) ||
        int32_t(millis() - job.deadline) >= 0) {
      finishRadio(job, "Return path cancelled or deadline expired"); return true;
    }
    PeerRoute outbound;
    outbound.learn(job.io.route, uint8_t((job.io.routeWidth - 1) << 6 |
                                        (job.io.routeSize / job.io.routeWidth)));
    uint8_t secret[32]{}; self_id.calcSharedSecret(secret, contact->id);
    auto *reply = makeReturnPath(*contact, secret, job.returnRoute.bytes,
                                job.returnRoute.length, outbound, principal(job.event));
    wipe(secret, sizeof(secret));
    if (!reply) { finishRadio(job, "Route return path could not be queued"); return true; }
    job.returnRoute.length = 0xff;
    job.outbound = reply; job.result.transmitted = false;
    sendDirect(reply, outbound.bytes, outbound.length, 500);
    return true;
  }
  int repeaterIndex(const uint8_t *key) const {
    for (unsigned i = 0; i < BotRepeaterLimit; ++i)
      if (repeaterPolicy.targets[i].used && !memcmp(key, repeaterPolicy.targets[i].key, 32))
        return int(i);
    return -1;
  }
  int repeaterIndexByAlias(const char *alias) const {
    for (unsigned i = 0; i < BotRepeaterLimit; ++i)
      if (repeaterPolicy.targets[i].used && !strcmp(alias, repeaterPolicy.targets[i].alias)) return int(i);
    return -1;
  }
  void cooldownFailed() {
    owner.fault("Repeater discovery cooldown could not be saved; active cooldown still applies");
  }
  bool savingCooldown() {
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST) || defined(BOT_HOST_RUNNER)
    floodWriter.finish(false, [&](const FloodSave &save, bool ok) {
      ++stats.cooldownWrites;
      stats.cooldownPeakMs = std::max(stats.cooldownPeakMs, save.elapsed);
      if (!ok) cooldownFailed();
    });
    return floodWriter.busy();
#else
    return false;
#endif
  }
  bool prepareFlood(Invocation &job, unsigned index, uint32_t tag) {
    if (savingCooldown()) {
      failRepeater(job, BotRepeaterError::Busy, "Previous discovery cooldown still saving");
      return false;
    }
    repeaterPolicy.targets[index].lastFloodUtc = tag;
    repeaters[index].flooded = true; repeaters[index].floodAt = millis();
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST) || defined(BOT_HOST_RUNNER)
    auto *copy = allocateRoleStorage<FloodSave>("repeater discovery cooldown");
    if (copy) copy->policy = repeaterPolicy;
    if (floodWriter.start(copy)) {
      // No packet or airtime reservation until the write has completed.
      job.io.grant = repeaterGrant;
      job.repeaterTag = tag;
      memcpy(job.io.principal, repeaterPolicy.targets[index].key, 32);
      job.waitingForCooldown = true;
      return false;
    }
    cooldownFailed();
#else
    if (!saveBotRepeaterPolicy(repeaterPolicy)) cooldownFailed();
#endif
    return true;
  }
  BotRepeaterSnapshot repeaterSnapshot(unsigned index) const {
    auto snapshot = repeaters[index].snapshot;
    const auto &target = repeaterPolicy.targets[index];
    snapshot.configured = target.used;
    snprintf(snapshot.alias, sizeof(snapshot.alias), "%s", target.alias);
    if (snapshot.available)
      snapshot.ageSeconds = uint32_t(std::min<uint64_t>(
          (owner.node_.uptimeMs - repeaters[index].sampledMs) / 1000, UINT32_MAX));
    snapshot.fresh = snapshot.available && snapshot.error == BotRepeaterError::None &&
        snapshot.ageSeconds <= repeaterPolicy.intervalSeconds * 2;
    const auto &state = repeaters[index];
    const int32_t remainingMs = int32_t(state.due - millis());
    snapshot.nextPollSeconds = remainingMs > 0 ? (uint32_t(remainingMs) + 999) / 1000 : 0;
    snapshot.wait = snapshot.nextPollSeconds ? BotRepeaterWait::Interval : BotRepeaterWait::Ready;
    uint32_t earliest = 0, latest = 0;
    const bool clock = trustedNetworkTime(earliest, latest);
    if (clock && target.lastFloodUtc && uint64_t(earliest) <
        uint64_t(target.lastFloodUtc) + repeaterPolicy.discoverySeconds) {
      snapshot.nextDiscoverySeconds = uint32_t(std::min<uint64_t>(repeaterPolicy.discoverySeconds,
          uint64_t(target.lastFloodUtc) + repeaterPolicy.discoverySeconds - earliest));
    } else if (!clock) snapshot.wait = BotRepeaterWait::Clock;
    const uint32_t discoveryMs = repeaterPolicy.discoverySeconds * 1000;
    const uint32_t sinceFlood = uint32_t(millis() - state.floodAt);
    if (state.flooded && sinceFlood < discoveryMs)
      snapshot.nextDiscoverySeconds = std::max(snapshot.nextDiscoverySeconds,
          (discoveryMs - sinceFlood + 999) / 1000);
    if (clock && snapshot.nextDiscoverySeconds && repeaterNeedsFlood(index)) {
      snapshot.nextPollSeconds = std::max(snapshot.nextPollSeconds, snapshot.nextDiscoverySeconds);
      snapshot.wait = BotRepeaterWait::Discovery;
    }
    if (!repeaterPolicy.enabled || !repeaterPolicy.targetEnabled(index)) {
      snapshot.error = BotRepeaterError::Disabled; snapshot.fresh = false;
      snapshot.wait = BotRepeaterWait::Disabled;
    }
    else if (target.frequencyHz && target.frequencyHz != owner.radio_.configuration().freq_hz) {
      snapshot.error = BotRepeaterError::Frequency; snapshot.fresh = false;
      snapshot.wait = BotRepeaterWait::Frequency;
    }
    return snapshot;
  }
  bool repeaterNeedsFlood(unsigned index) const {
    const auto &target = repeaterPolicy.targets[index];
    if (repeaters[index].failures >= 3) return true;
    for (const auto &contact : contacts)
      if (contact.used && contact.id.matches(target.key)) return contact.route.length == 0xff;
    return !target.path.known;
  }
  bool repeaterAuthority(const Invocation &job) const {
    return repeaterPolicy.enabled && (job.repeaterIndex < 0 ||
        repeaterPolicy.targetEnabled(unsigned(job.repeaterIndex))) &&
        ((job.event.kind == BotEvent::Scheduled && (owner.worker_.eventAccess() & 16) &&
          job.io.eventEpoch == owner.worker_.eventEpoch()) ||
         ownerKey(job.event));
  }
  bool repeaterIo(const Invocation &job) const {
    return job.io.kind == BotIoRequest::RepeaterStatus || job.io.kind == BotIoRequest::RepeaterLogin;
  }
  bool routeSearchIo(const Invocation &job) const {
    return job.io.kind == BotIoRequest::FindPath || job.io.kind == BotIoRequest::FindBestPath ||
        (job.io.kind == BotIoRequest::RepeaterCommand && job.repeaterCommandRepair);
  }
  bool repeaterRadioIo(const Invocation &job) const {
    return repeaterIo(job) || routeSearchIo(job) ||
        job.io.kind == BotIoRequest::RepeaterCommand;
  }
  void failRepeater(Invocation &job, BotRepeaterError code, const char *message) {
    job.result.repeater.error = code;
    if (job.repeaterIndex >= 0) {
      auto &state = repeaters[unsigned(job.repeaterIndex)];
      state.snapshot.error = code;
      ++state.snapshot.failures;
      state.failures = std::min<unsigned>(state.failures + 1, 6);
      state.due = millis() + std::max(repeaterPolicy.intervalSeconds,
          std::min(repeaterPolicy.discoverySeconds,
                   repeaterPolicy.intervalSeconds << state.failures)) * 1000;
      job.result.repeater = repeaterSnapshot(unsigned(job.repeaterIndex));
    }
    finishRadio(job, message);
  }
  bool repeaterReady(unsigned index) const {
    const auto &target = repeaterPolicy.targets[index];
    const auto &state = repeaters[index];
    return repeaterPolicy.targetEnabled(index) && (!target.frequencyHz || target.frequencyHz == owner.radio_.configuration().freq_hz) &&
        int32_t(millis() - state.due) >= 0;
  }
  bool contactActive(const Contact &contact) const {
    for (const auto &job : invocations)
      if (job.used && ((job.event.authenticated && contact.id.matches(job.event.sender)) ||
                      contact.id.matches(job.dmTarget) ||
                      (job.ioPending && contact.id.matches(job.io.principal)))) return true;
    return false;
  }
  Contact *routeContactSlot(const uint8_t *key) {
    Contact *slot = nullptr;
    for (auto &contact : contacts) {
      if (contact.used && contact.id.matches(key)) return &contact;
      if (!contact.used && !slot) slot = &contact;
    }
    if (slot) return slot;
    for (auto &contact : contacts) {
      if (repeaterIndex(contact.id.pub_key) >= 0 || contactActive(contact)) continue;
      if (!slot || (slot->observed && !contact.observed) ||
          (slot->observed == contact.observed &&
           uint32_t(millis() - contact.heard) > uint32_t(millis() - slot->heard)))
        slot = &contact;
    }
    return slot;
  }
  Contact *repeaterContact(unsigned index) {
    const auto &target = repeaterPolicy.targets[index];
    Contact *slot = routeContactSlot(target.key);
    if (!slot) return nullptr;
    if (slot->used && slot->id.matches(target.key)) return slot;
    *slot = {};
    slot->used = true; slot->id = mesh::Identity(target.key);
    snprintf(slot->name, sizeof(slot->name), "%s", target.alias);
    slot->heard = millis();
    if (target.path.known) {
      slot->route.learn(target.path.bytes, uint8_t((target.path.width - 1) << 6 | target.path.count));
      slot->routeAt = millis();
    }
    return slot;
  }
  // Refuses the whole selection and lists what the owner can choose from.
  void unknownRepeaterTarget(Invocation &job, const char *name) {
    char text[sizeof(job.result.error)];
    TextOut out{text, sizeof(text)};
    out.add("Unknown repeater ");
    out.add(name, 16);
    out.add("; configured: ");
    const size_t aliasesAt = out.length;
    for (const auto &target : repeaterPolicy.targets)
      if (target.used) {
        if (out.length != aliasesAt) out.add(",");
        out.add(target.alias);
      }
    if (out.length == aliasesAt) out.add("none");
    const size_t groupsAt = out.length;
    for (const auto &group : repeaterPolicy.groups)
      if (group.name[0]) {
        out.add(out.length == groupsAt ? "; groups: " : ",");
        out.add(group.name);
      }
    // A selection too long for the error text ends in "...".
    if (out.length >= sizeof(text)) { out.length = sizeof(text) - 4; out.add("..."); }
    out.finish();
    finishRadio(job, text);
  }
  // Expands owner-defined groups in a comma-separated target list to distinct
  // configured aliases. An unknown name refuses the selection before any RF.
  void resolveRepeaterTargets(Invocation &job) {
    char input[BotIoTextLimit + 1]{};
    snprintf(input, sizeof(input), "%s", job.io.value);
    char *cursor = nullptr, output[BotIoTextLimit + 1]{};
    size_t used = 0;
    const char *failure = nullptr;
    auto add = [&](const char *alias) {
      const size_t length = strlen(alias);
      for (const char *at = output; *at;) {
        const char *end = strchr(at, ',');
        const size_t existing = end ? size_t(end - at) : strlen(at);
        if (existing == length && !strncmp(at, alias, length)) return;
        at += existing + (end ? 1 : 0);
        if (!end) break;
      }
      if (used + length + (used ? 1 : 0) >= sizeof(output)) { failure = "Target list exceeds the command bound"; return; }
      if (used) output[used++] = ',';
      memcpy(output + used, alias, length + 1); used += length;
    };
    for (char *token = strtok_r(input, ",", &cursor); token && !failure; token = strtok_r(nullptr, ",", &cursor)) {
      for (char *c = token; *c; ++c) if (*c >= 'A' && *c <= 'Z') *c = char(*c + 32);
      const BotRepeaterPolicy::Group *group = nullptr;
      for (const auto &entry : repeaterPolicy.groups) if (entry.name[0] && !strcmp(entry.name, token)) group = &entry;
      if (!group) {
        if (repeaterIndexByAlias(token) < 0) { unknownRepeaterTarget(job, token); return; }
        add(token); continue;
      }
      for (unsigned i = 0; i < BotRepeaterLimit && !failure; ++i)
        if (group->members & (1u << i)) add(repeaterPolicy.targets[i].alias);
    }
    if (!failure && !used) failure = "Select configured repeater aliases or groups, separated by commas";
    if (failure) { finishRadio(job, failure); return; }
    memcpy(job.result.value, output, used + 1);
    finishRadio(job);
  }
  void startRepeater(Invocation &job) {
    const bool prepared = job.waitingForCooldown;
    job.waitingForCooldown = false;
    for (const auto &waiting : invocations)
      if (waiting.used && waiting.ioPending && (waiting.findPathWaiting || waiting.repeaterCommandWaiting)) {
        if (job.io.kind == BotIoRequest::RepeaterNext) finishRadio(job);
        else failRepeater(job, BotRepeaterError::NotDue, "An interactive route command is waiting");
        return;
      }
    if (!repeaterPolicy.enabled) {
      failRepeater(job, BotRepeaterError::Disabled,
                   "Repeater monitor disabled; inspect bot repeaters status and storage");
      return;
    }
    if (!repeaterAuthority(job)) {
      failRepeater(job, BotRepeaterError::Permission, "Repeater polling requires the owner grant and a scheduled event or owner DM");
      return;
    }
    if (job.io.kind == BotIoRequest::RepeaterNext) {
      for (const auto &other : invocations)
        if (&other != &job && other.used && other.ioPending && repeaterRadioIo(other)) {
          finishRadio(job); return;
        }
      unsigned next = BotRepeaterLimit;
      for (unsigned i = 0; i < BotRepeaterLimit; ++i) if (repeaterReady(i)) {
        if (next == BotRepeaterLimit || int32_t(repeaters[i].due - repeaters[next].due) < 0) next = i;
      }
      if (next != BotRepeaterLimit) {
        snprintf(job.result.value, sizeof(job.result.value), "%s", repeaterPolicy.targets[next].alias);
        job.result.found = true;
      }
      finishRadio(job); return;
    }
    int index = -1;
    for (unsigned i = 0; i < BotRepeaterLimit; ++i)
      if (repeaterPolicy.targets[i].used && !strcmp(job.io.key, repeaterPolicy.targets[i].alias))
        index = int(i);
    if (index < 0) { failRepeater(job, BotRepeaterError::Unavailable, "Repeater alias is not configured by the owner"); return; }
    if (prepared && (memcmp(job.io.principal, repeaterPolicy.targets[index].key, 32) ||
                     job.repeaterTag != repeaterPolicy.targets[index].lastFloodUtc)) {
      failRepeater(job, BotRepeaterError::Cancelled, "Repeater changed during discovery save"); return;
    }
    job.result.repeater = repeaterSnapshot(unsigned(index));
    if (!repeaterPolicy.targetEnabled(unsigned(index))) {
      finishRadio(job, "Repeater target disabled; enable it with bot repeaters enable ALIAS on"); return;
    }
    if (!repeaterReady(unsigned(index))) {
      failRepeater(job, job.result.repeater.error == BotRepeaterError::Frequency ?
                   BotRepeaterError::Frequency : BotRepeaterError::NotDue,
                   "Repeater frequency differs from the modem or its next poll is not due"); return;
    }
    for (const auto &other : invocations)
      if (&other != &job && other.used && other.ioPending &&
          repeaterRadioIo(other)) {
        failRepeater(job, BotRepeaterError::Busy, "Another repeater request is pending"); return;
      }
    if (!owner.radio_.queuedReady() || owner.radio_.hasPendingWork()) {
      failRepeater(job, BotRepeaterError::Busy, "Shared modem is busy; repeater request was not sent"); return;
    }
    uint32_t tag = prepared ? job.repeaterTag : 0;
    uint32_t earliest = 0, latest = 0;
    if (!trustedNetworkTime(earliest, latest) || (!prepared && !messageTimestamp(tag))) {
      failRepeater(job, BotRepeaterError::Clock, "Repeater polling requires a trusted clock"); return;
    }
    auto *contact = repeaterContact(unsigned(index));
    if (!contact || contact->id.matches(self_id.pub_key)) {
      failRepeater(job, BotRepeaterError::Unavailable, "Repeater identity is unavailable or belongs to this bot"); return;
    }
    auto &state = repeaters[unsigned(index)];
    const bool flood = repeaterNeedsFlood(unsigned(index));
    const uint32_t discoveryMs = repeaterPolicy.discoverySeconds * 1000;
    if (flood && !prepared && state.flooded && uint32_t(millis() - state.floodAt) < discoveryMs) {
      state.due = state.floodAt + discoveryMs;
      failRepeater(job, BotRepeaterError::NotDue, "Repeater flood discovery cooldown is not due"); return;
    }
    const uint32_t lastFlood = repeaterPolicy.targets[unsigned(index)].lastFloodUtc;
    if (flood && !prepared && lastFlood && uint64_t(tag) < uint64_t(lastFlood) + repeaterPolicy.discoverySeconds) {
      const uint32_t remaining = uint32_t(std::min<uint64_t>(repeaterPolicy.discoverySeconds,
          uint64_t(lastFlood) + repeaterPolicy.discoverySeconds - tag));
      state.due = millis() + remaining * 1000;
      failRepeater(job, BotRepeaterError::NotDue, "Repeater flood cooldown persists across restarts"); return;
    }
    if (flood && !prepared && !prepareFlood(job, unsigned(index), tag)) return;
    uint8_t secret[32]{}, data[13]{};
    self_id.calcSharedSecret(secret, contact->id);
    memcpy(data, &tag, 4);
    data[4] = job.io.kind == BotIoRequest::RepeaterLogin ? 0 : 1;
    auto *packet = job.io.kind == BotIoRequest::RepeaterLogin ?
        loginRequest(*contact, tag) :
        createDatagram(PAYLOAD_TYPE_REQ, contact->id, secret, data, sizeof(data));
    wipe(secret, sizeof(secret));
    if (!packet) { failRepeater(job, BotRepeaterError::Capacity, "Repeater request packet capacity exhausted"); return; }
    const unsigned pathBytes = flood ? 0 : (contact->route.length & 63) * ((contact->route.length >> 6) + 1);
    if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + pathBytes), true, false,
                  packet, contact->id.pub_key)) {
      releasePacket(packet); failRepeater(job, BotRepeaterError::Capacity, capacityError); return;
    }
    job.repeaterIndex = int8_t(index); job.repeaterTag = tag;
    job.repeaterResponse = false; job.io.grant = repeaterGrant; job.outbound = packet;
    job.result.repeater.error = BotRepeaterError::None;
    ++state.snapshot.attempts;
    state.requestedMs = owner.node_.uptimeMs;
    state.requestedUtc = earliest;
    state.due = millis() + repeaterPolicy.intervalSeconds * 1000;
    if (flood) {
      routing.flood(*this, packet, routing.defaultScope(), policy.pathWidth);
    } else sendDirect(packet, contact->route.bytes, contact->route.length);
  }
  bool repeaterCommandCurrent(const Invocation &job) const {
    if (!ownerKey(job.event) || job.io.grant != repeaterGrant || job.repeaterIndex < 0) return false;
    const auto flags = policy.flags(job.event, "action_send");
    if (!(flags & (job.event.targeted ? BotRadioPolicy::AddressedExecute : BotRadioPolicy::BareExecute))) return false;
    const auto index = unsigned(job.repeaterIndex);
    const auto &target = repeaterPolicy.targets[index];
    return target.used && !strcmp(target.alias, job.io.key) && !memcmp(target.key, job.io.principal, 32) &&
        repeaterPolicy.targetEnabled(index) &&
        (!target.frequencyHz || target.frequencyHz == owner.radio_.configuration().freq_hz);
  }
  void startRepeaterCommand(Invocation &job) {
    if (!ownerKey(job.event)) {
      finishRadio(job, "Repeater CLI requires a currently trusted-owner private DM"); return;
    }
    int index = -1;
    for (unsigned i = 0; i < BotRepeaterLimit; ++i)
      if (repeaterPolicy.targets[i].used && !strcmp(job.io.key, repeaterPolicy.targets[i].alias)) index = int(i);
    if (index < 0) { finishRadio(job, "Repeater alias is not configured by the owner"); return; }
    if (job.repeaterIndex < 0) {
      job.repeaterIndex = int8_t(index); job.io.grant = repeaterGrant;
      memcpy(job.io.principal, repeaterPolicy.targets[unsigned(index)].key, 32);
    }
    if (!repeaterCommandCurrent(job)) {
      finishRadio(job, "Repeater CLI denied by current radio policy, target enable state or frequency"); return;
    }
    const auto *end = static_cast<const char *>(memchr(job.io.value, 0, sizeof(job.io.value)));
    if (!end || end == job.io.value || size_t(end - job.io.value) > BotTextLimit - 3) {
      finishRadio(job, "Repeater CLI command exceeds native text capacity"); return;
    }
    for (const char *p = job.io.value; p != end; ++p) if (*p < 32 || *p > 126) {
      finishRadio(job, "Repeater CLI requires one printable command without line breaks"); return;
    }
    bool busy = false;
    for (const auto &other : invocations) if (&other != &job && other.used && other.ioPending &&
        repeaterRadioIo(other)) {
      if (other.findPathWaiting || other.repeaterCommandWaiting) {
        finishRadio(job, "Another interactive repeater command is waiting"); return;
      }
      busy = true;
    }
    if (busy) { job.repeaterCommandWaiting = true; return; }
    job.repeaterCommandWaiting = false;
    auto *contact = repeaterContact(unsigned(index));
    if (!contact) { finishRadio(job, "Repeater contact capacity exhausted"); return; }
    if (!job.repeaterCommandRepaired && (contact->route.length == 0xff ||
        (contact->loginKnown && (contact->loginPermissions & 3) != 3))) {
      repairRepeaterCommand(job); return;
    }
    if (contact->loginKnown && (contact->loginPermissions & 3) != 3) {
      finishRadio(job, "Repeater login did not grant this bot admin access; command was not sent"); return;
    }
    uint32_t timestamp = 0, earliest = 0, latest = 0;
    if (!trustedNetworkTime(earliest, latest) || !messageTimestamp(timestamp)) {
      finishRadio(job, "Repeater CLI requires a trusted clock"); return;
    }
    if (!owner.radio_.queuedReady()) { finishRadio(job, "Shared modem unavailable; command was not sent"); return; }
    static constexpr char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    if (!repeaterCliSequence) owner.rng_.random(reinterpret_cast<uint8_t *>(&repeaterCliSequence), sizeof(repeaterCliSequence));
    const uint32_t sequence = ++repeaterCliSequence;
    job.repeaterCliPrefix[0] = alphabet[sequence / 62 % 62];
    job.repeaterCliPrefix[1] = alphabet[sequence % 62]; job.repeaterCliPrefix[2] = '|';
    uint8_t data[5 + BotTextLimit]{}, secret[32]{};
    memcpy(data, &timestamp, 4); data[4] = TXT_TYPE_CLI_DATA << 2;
    memcpy(data + 5, job.repeaterCliPrefix, sizeof(job.repeaterCliPrefix));
    const size_t size = size_t(end - job.io.value);
    memcpy(data + 8, job.io.value, size);
    self_id.calcSharedSecret(secret, contact->id);
    auto *packet = createDatagram(PAYLOAD_TYPE_TXT_MSG, contact->id, secret, data, 8 + size);
    wipe(secret, sizeof(secret));
    if (!packet) { finishRadio(job, "Repeater CLI packet capacity exhausted"); return; }
    if (!capacity(replyAirtime(packet, contact->route), true, false, packet, contact->id.pub_key)) {
      releasePacket(packet); finishRadio(job, capacityError); return;
    }
    job.deadline = millis() + job.io.delayMs;
    job.outbound = packet; job.repeaterResponse = false;
    job.io.revision = timestamp;
    rememberOutbound(packet);
    sendDirect(packet, contact->route.bytes, contact->route.length);
  }
  void repeaterCommandResponse(mesh::Packet *packet, Contact &sender, const uint8_t *data, size_t size) {
    if (packet->_localReflection || size < 9) return;
    uint32_t timestamp = 0; memcpy(&timestamp, data, 4);
    for (auto &job : invocations) if (job.used && job.ioPending && job.io.kind == BotIoRequest::RepeaterCommand &&
        !job.repeaterCommandWaiting && !job.repeaterCommandRepair &&
        repeaterCommandCurrent(job) && owner.worker_.ioCurrent(job.io.token) &&
        int32_t(millis() - job.deadline) < 0 &&
        sender.id.matches(repeaterPolicy.targets[unsigned(job.repeaterIndex)].key) &&
        !memcmp(data + 5, job.repeaterCliPrefix, sizeof(job.repeaterCliPrefix)) &&
        timestamp != job.io.revision) {
      const auto *end = static_cast<const uint8_t *>(memchr(data + 8, 0, size - 8));
      const size_t length = end ? size_t(end - data - 8) : size - 8;
      if (!length) return;
      for (size_t i = 0; i < length; ++i)
        if ((data[8 + i] < 32 && data[8 + i] != '\n' && data[8 + i] != '\r') || data[8 + i] > 126) return;
      if (job.repeaterResponse) return;
      sender.loginKnown = true; sender.loginPermissions = 3;
      const size_t copied = std::min(length, size_t(BotIoTextLimit));
      memcpy(job.result.value, data + 8, copied); job.result.value[copied] = 0;
      job.result.truncated = copied != length;
      job.repeaterResponse = true;
      if (job.result.transmitted) finishRadio(job, nullptr, true);
      return;
    }
  }
  Contact *findPathContact(const Invocation &job) {
    for (auto &contact : contacts)
      if (contact.used && contact.id.matches(job.io.principal)) return &contact;
    return nullptr;
  }
  static bool sameRoute(const PeerRoute &a, const PeerRoute &b) {
    return a.length == b.length && (a.length == 0xff ||
        !memcmp(a.bytes, b.bytes, (a.length & 63) * ((a.length >> 6) + 1)));
  }
  void addBestPath(Invocation &job, const PeerRoute &route, const char *name) {
    if (route.length == 0xff || job.best.count == 3) return;
    for (unsigned i = 0; i < job.best.count; ++i)
      if (sameRoute(job.best.candidates[i].route, route)) return;
    auto &candidate = job.best.candidates[job.best.count++];
    candidate.route = route; candidate.name = name;
  }
  bool routeSearchCurrent(const Invocation &job) const {
    if (job.io.kind == BotIoRequest::RepeaterCommand) return repeaterCommandCurrent(job);
    for (const char *action : {job.event.name, "action_trace"}) {
      const auto flags = policy.flags(job.event, action);
      if (!(flags & (job.event.targeted ? BotRadioPolicy::AddressedExecute : BotRadioPolicy::BareExecute))) return false;
    }
    if (job.io.kind != BotIoRequest::FindBestPath) return true;
    if (job.io.grant != repeaterGrant) return false;
    if (job.repeaterIndex < 0) return true;
    const auto &target = repeaterPolicy.targets[unsigned(job.repeaterIndex)];
    return target.used && !memcmp(target.key, job.io.principal, 32) &&
        (!target.frequencyHz || target.frequencyHz == owner.radio_.configuration().freq_hz);
  }
  void confirmedRoute(Contact &contact) {
    learnedPath(contact);
    const int index = repeaterIndex(contact.id.pub_key);
    if (index >= 0) {
      auto &state = repeaters[unsigned(index)];
      state.failures = 0;
      if (int32_t(state.due - millis()) > 30000) state.due = millis() + 30000;
    }
  }
  void finishBestPath(Invocation &job) {
    if (!owner.worker_.ioCurrent(job.io.token) || !routeSearchCurrent(job)) {
      finishRadio(job, "Route comparison cancelled; learned route retained"); return;
    }
    auto *contact = findPathContact(job);
    if (!contact || !sameRoute(contact->route, job.best.original)) {
      finishRadio(job, "Route changed during comparison; learned route retained"); return;
    }
    int selected = -1;
    for (unsigned i = 0; i < job.best.count; ++i) {
      const auto &candidate = job.best.candidates[i];
      if (sameRoute(candidate.route, job.best.original)) selected = int(i);
    }
    const int baseline = selected;
    const bool complete = job.best.next == job.best.count * 2;
    if (complete) for (unsigned i = 0; i < job.best.count; ++i) {
      const auto &candidate = job.best.candidates[i];
      if (!candidate.received || candidate.attempts != 2) continue;
      if (selected < 0) { selected = int(i); continue; }
      const auto &current = job.best.candidates[unsigned(selected)];
      if (candidate.received > current.received ||
          (candidate.received == current.received && candidate.elapsed < current.elapsed)) selected = int(i);
    }
    if (selected >= 0 && baseline >= 0 && selected != baseline) {
      const auto &candidate = job.best.candidates[unsigned(selected)], &current = job.best.candidates[unsigned(baseline)];
      if (candidate.received == current.received &&
          (candidate.received != 2 || uint64_t(candidate.elapsed) * 4 >= uint64_t(current.elapsed) * 3)) selected = baseline;
    }
    const bool changed = selected >= 0 && !sameRoute(job.best.candidates[unsigned(selected)].route, job.best.original);
    if (changed) contact->route = job.best.candidates[unsigned(selected)].route;
    if (complete && selected >= 0 && job.best.candidates[unsigned(selected)].received) confirmedRoute(*contact);
    char detail[96]{};
    for (unsigned i = 0; i < job.best.count; ++i) {
      const auto &candidate = job.best.candidates[i];
      const auto used = strlen(detail);
      snprintf(detail + used, sizeof(detail) - used, "%s%s=%u/%u", i ? " " : "",
               candidate.name, candidate.received, candidate.attempts);
    }
    const size_t capacity = job.event.replyLimit + 1;
    if (selected < 0) {
      snprintf(job.result.value, capacity, "%02x%02x%02x %s; %s", job.io.principal[0],
               job.io.principal[1], job.io.principal[2], complete ? "no route confirmed" : "comparison incomplete; route retained", detail);
    } else {
      const auto &candidate = job.best.candidates[unsigned(selected)];
      const unsigned width = (candidate.route.length >> 6) + 1;
      BotPath route;
      route.known = true; route.width = uint8_t(width); route.count = candidate.route.length & 63;
      memcpy(route.bytes, candidate.route.bytes, route.size());
      char path[3 * MAX_PATH_SIZE + 1]{};
      char average[20] = "unavailable";
      if (candidate.received) snprintf(average, sizeof(average), "%ums", candidate.elapsed / candidate.received);
      formatDisplayPath(route, path, sizeof(path));
      const int size = snprintf(job.result.value, capacity, "%02x%02x%02x %s %s%s; %s; avg=%s", job.io.principal[0],
          job.io.principal[1], job.io.principal[2], changed ? "selected" : candidate.received ? "kept" : "cached", path,
          complete ? "" : " (incomplete)", detail, average);
      if (size >= int(capacity)) snprintf(job.result.value, capacity,
          "%02x%02x%02x %s %u hops (%u-byte)%s; %s; avg=%s", job.io.principal[0], job.io.principal[1],
          job.io.principal[2], changed ? "selected" : candidate.received ? "kept" : "cached", candidate.route.length & 63, width,
          complete ? "" : " (incomplete)", detail, average);
    }
    finishRadio(job, nullptr, true);
  }
  void bestPathProbeDone(Invocation &job) {
    auto &candidate = job.best.candidates[job.best.next % job.best.count];
    if (job.pathReady && job.result.transmitted) {
      ++candidate.received;
      candidate.elapsed += uint32_t(millis() - job.best.probeAt);
    }
    ++job.best.next; job.pathReady = false;
    job.io.revision = 3; job.deadline = job.best.until;
    if (job.best.next == job.best.count * 2) finishBestPath(job);
  }
  void startBestPathProbe(Invocation &job) {
    if (sendFindPathReturn(job)) return;
    if (int32_t(millis() - job.best.until) >= 0) { finishBestPath(job); return; }
    if (!job.best.count) { finishBestPath(job); return; }
    auto &candidate = job.best.candidates[job.best.next % job.best.count];
    job.io.routeWidth = (candidate.route.length >> 6) + 1;
    job.io.routeSize = (candidate.route.length & 63) * job.io.routeWidth;
    memcpy(job.io.route, candidate.route.bytes, job.io.routeSize);
    ++candidate.attempts; job.pathReady = false;
    job.io.revision = 1; job.result.transmitted = false;
    confirmFindPath(job);
  }
  void finishFindPath(Invocation &job, bool fresh) {
    if (job.io.kind == BotIoRequest::RepeaterCommand) {
      if (!fresh) {
        finishRadio(job, job.io.revision == 0 ? "Repeater login/path discovery timed out; command was not retried" :
                    "Repeater route confirmation timed out; command was not retried");
        return;
      }
      job.repeaterCommandRepair = false;
      job.result.transmitted = job.result.queued = false;
      job.pathReady = job.repeaterResponse = false;
      startRepeaterCommand(job); return;
    }
    const auto *contact = findPathContact(job);
    char key[9]{};
    for (unsigned i = 0; i < 4; ++i) snprintf(key + 2 * i, 3, "%02x", job.io.principal[i]);
    const bool cached = !fresh && contact && contact->route.length != 0xff;
    const uint8_t width = fresh ? job.io.routeWidth : cached ? (contact->route.length >> 6) + 1 : 1;
    const unsigned size = fresh ? job.io.routeSize : cached ? (contact->route.length & 63) * width : 0;
    const uint8_t *bytes = fresh ? job.io.route : cached ? contact->route.bytes : nullptr;
    const size_t capacity = job.event.replyLimit + 1;
    const char *timeout = job.io.revision == 0 || job.io.revision == 4 ?
        "no discovery reply" : "route confirmation timed out";
    char fallback[64]{}; snprintf(fallback, sizeof(fallback), "%s; cached", timeout);
    if (!fresh && !cached) {
      snprintf(job.result.value, capacity, "%s %s (10s); no cached route", key, timeout);
    } else {
      BotPath route;
      route.known = true; route.width = width; route.count = size / width;
      if (size) memcpy(route.bytes, bytes, size);
      char path[3 * MAX_PATH_SIZE + 1]{};
      formatDisplayPath(route, path, sizeof(path));
      const int used = snprintf(job.result.value, capacity, "%s %s %s", key,
                               fresh ? (job.io.routeType ? "cached route confirmed" : "fresh") : fallback, path);
      if (used < 0 || size_t(used) >= capacity)
        snprintf(job.result.value, capacity, "%s %s %u hops (%u-byte); route exceeds reply limit", key,
                 fresh ? (job.io.routeType ? "cached route confirmed" : "fresh") : fallback, size / width, unsigned(width));
    }
    // A timeout is a completed probe result, but cancellation still wins.
    finishRadio(job, nullptr, !fresh);
  }
  mesh::Packet *findPathTelemetry(const Contact &contact, uint32_t tag) {
    uint8_t secret[32]{}, data[13]{};
    self_id.calcSharedSecret(secret, contact.id);
    memcpy(data, &tag, 4);
    data[4] = NativeTelemetryRequest; data[5] = uint8_t(~TELEM_PERM_BASE);
    getRNG()->random(data + 9, 4);
    auto *packet = createDatagram(PAYLOAD_TYPE_REQ, contact.id, secret, data, sizeof(data));
    wipe(secret, sizeof(secret));
    return packet;
  }
  mesh::Packet *loginRequest(const Contact &contact, uint32_t tag) {
    uint8_t secret[32]{}, data[5]{};
    self_id.calcSharedSecret(secret, contact.id); memcpy(data, &tag, 4);
    auto *packet = createAnonDatagram(PAYLOAD_TYPE_ANON_REQ, self_id, contact.id, secret, data, sizeof(data));
    wipe(secret, sizeof(secret));
    return packet;
  }
  void repairRepeaterCommand(Invocation &job) {
    auto *contact = findPathContact(job);
    uint32_t tag = 0, earliest = 0, latest = 0;
    if (!contact || !repeaterCommandCurrent(job) || !owner.worker_.ioCurrent(job.io.token)) {
      finishRadio(job, "Repeater repair cancelled; command was not retried"); return;
    }
    if (!trustedNetworkTime(earliest, latest) || !messageTimestamp(tag)) {
      finishRadio(job, "Repeater repair requires a trusted clock; command was not retried"); return;
    }
    if (!owner.radio_.queuedReady()) {
      finishRadio(job, "Shared modem unavailable; command was not retried"); return;
    }
    auto *packet = loginRequest(*contact, tag);
    if (!packet) { finishRadio(job, "Repeater login packet capacity exhausted"); return; }
    if (!capacity(replyAirtime(packet, PeerRoute{}), true, false, packet, contact->id.pub_key)) {
      releasePacket(packet); finishRadio(job, capacityError); return;
    }
    if (!repeaterCommandCurrent(job) || !owner.worker_.ioCurrent(job.io.token)) {
      releasePacket(packet); finishRadio(job, "Repeater repair cancelled; command was not retried"); return;
    }
    job.repeaterCommandRepair = job.repeaterCommandRepaired = true;
    job.io.revision = 0; job.io.routeType = 0; job.io.routeSize = 0; job.io.routeWidth = 1;
    job.returnRoute = {}; job.pathReady = job.repeaterResponse = false;
    job.result.transmitted = job.result.queued = false;
    job.deadline = millis() + 10000; job.outbound = packet;
    routing.flood(*this, packet, routing.defaultScope(), policy.pathWidth);
  }
  void confirmFindPath(Invocation &job) {
    if (sendFindPathReturn(job)) return;
    const bool best = job.io.kind == BotIoRequest::FindBestPath;
    if (job.io.revision != 1 || job.outbound || (!best && !job.result.transmitted)) return;
    auto *session = findPathContact(job);
    if (job.repeaterCommandRepair && session && session->loginKnown && (session->loginPermissions & 3) != 3) {
      finishRadio(job, "Repeater login did not grant this bot admin access; command was not retried"); return;
    }
    if (job.repeaterCommandRepair) {
      if (!session || !repeaterCommandCurrent(job) || !owner.worker_.ioCurrent(job.io.token) ||
          int32_t(millis() - job.deadline) >= 0) {
        finishRadio(job, "Repeater connection repair expired; command was not retried"); return;
      }
      session->route.learn(job.io.route, uint8_t((job.io.routeWidth - 1) << 6 |
                                               (job.io.routeSize / job.io.routeWidth)));
      learnedPath(*session);
      // The command reply confirms delivery; CLI repair needs no telemetry probe.
      finishFindPath(job, true); return;
    }
    if (!owner.worker_.ioCurrent(job.io.token) || int32_t(millis() - job.deadline) >= 0) {
      finishRadio(job, "Route confirmation cancelled or deadline expired; no confirmation sent"); return;
    }
    auto *contact = findPathContact(job);
    if (!contact || !messageTimestamp(job.repeaterTag)) {
      finishRadio(job, "Route confirmation identity/clock unavailable"); return;
    }
    auto *packet = findPathTelemetry(*contact, job.repeaterTag);
    if (!packet) { finishRadio(job, "Route confirmation packet capacity exhausted"); return; }
    if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + job.io.routeSize), true,
                  false, packet, principal(job.event))) {
      releasePacket(packet); finishRadio(job, capacityError); return;
    }
    if (!owner.worker_.ioCurrent(job.io.token) || int32_t(millis() - job.deadline) >= 0) {
      releasePacket(packet);
      finishRadio(job, "Route confirmation cancelled or deadline expired before queue admission"); return;
    }
    job.io.revision = 2; job.outbound = packet;
    job.result.transmitted = false;
    if (best) {
      job.deadline = millis() + companionReplyWait(packet, job.io.routeSize / job.io.routeWidth);
      if (int32_t(job.deadline - job.best.until) > 0) job.deadline = job.best.until;
      job.best.probeAt = millis();
    }
    sendDirect(packet, job.io.route, uint8_t((job.io.routeWidth - 1) << 6 |
                                         (job.io.routeSize / job.io.routeWidth)));
  }
  void startFindPath(Invocation &job) {
    const bool best = job.io.kind == BotIoRequest::FindBestPath;
    const size_t length = strnlen(job.io.value, 65);
    uint8_t prefix[32]{};
    const auto digit = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    if (!length || length > 64) { finishRadio(job, "Use 1..64 hexadecimal key-prefix digits"); return; }
    for (size_t i = 0; i < length; ++i) {
      const int value = digit(job.io.value[i]);
      if (value < 0) { finishRadio(job, "Use a hexadecimal public-key prefix"); return; }
      prefix[i / 2] |= uint8_t(value << (i % 2 ? 0 : 4));
    }
    unsigned count = 0;
    uint8_t selected[32]{};
    char choices[73]{};
    const auto prefixMatches = [&](const uint8_t *key) {
      return !memcmp(prefix, key, length / 2) &&
          (!(length % 2) || (key[length / 2] & 0xf0) == prefix[length / 2]) &&
          !self_id.matches(key);
    };
    const auto match = [&](const uint8_t *key) {
      if (!prefixMatches(key)) return;
      memcpy(selected, key, 32); ++count;
      if (count <= 6) {
        const size_t offset = strlen(choices);
        snprintf(choices + offset, sizeof(choices) - offset, "%s%02x%02x%02x%02x",
                 count == 1 ? "" : ",", key[0], key[1], key[2], key[3]);
      }
    };
    for (const auto &target : repeaterPolicy.targets) if (target.used) match(target.key);
    for (const auto &contact : contacts)
      if (contact.used && repeaterIndex(contact.id.pub_key) < 0) match(contact.id.pub_key);
    // Resolve signed companion contacts without importing every match into the
    // small bot cache. A single nibble spans 16 peer hashes.
    Contact recovered{};
    bool recoverSelected = false;
    if (owner.contactLookup_) {
      const unsigned variants = length == 1 ? 16 : 1;
      for (unsigned i = 0; i < variants; ++i) {
        const uint8_t hash = uint8_t(prefix[0] | i);
        unsigned cursor = 0;
        bool complete = false;
        for (unsigned attempt = 0; attempt < 65; ++attempt) {
          uint8_t key[32]{}, raw[255]{}, size = 0;
          const unsigned previous = cursor;
          if (!owner.contactLookup_(&hash, cursor, key, raw, size)) { complete = true; break; }
          if (cursor <= previous) break;
          if (!mesh::Identity(key).isHashMatch(&hash) || !prefixMatches(key) || repeaterIndex(key) >= 0)
            continue;
          if (owner.hasContact(key)) continue;
          Contact candidate{}; candidate.id = mesh::Identity(key);
          if (!signedContact(candidate, raw, size)) continue;
          match(key); recovered = candidate; recoverSelected = true;
        }
        if (!complete) {
          finishRadio(job, "Companion contact lookup incomplete; no route probe sent"); return;
        }
      }
    }
    if (!count) { finishRadio(job, "No known repeater matches that key prefix"); return; }
    if (count > 1) {
      snprintf(job.result.value, job.event.replyLimit + 1, "%u matches: %s; use a longer prefix", count, choices);
      finishRadio(job); return;
    }
    const int index = repeaterIndex(selected);
    bool knownSession = false;
    if (index >= 0) {
      const auto &target = repeaterPolicy.targets[unsigned(index)];
      if (target.frequencyHz && target.frequencyHz != owner.radio_.configuration().freq_hz) {
        finishRadio(job, "Repeater frequency differs from this modem"); return;
      }
      auto *targetContact = repeaterContact(unsigned(index));
      if (!targetContact) { finishRadio(job, "Bot contact table full"); return; }
      const auto snapshot = repeaterSnapshot(unsigned(index));
      knownSession = snapshot.fresh || (targetContact->loginKnown && (targetContact->loginPermissions & 3));
      // An owner request always runs fresh flood discovery; the monitor's
      // discovery cooldown limits only background polling.
    }
    bool busy = false;
    for (const auto &other : invocations)
      if (&other != &job && other.used && other.ioPending &&
          repeaterRadioIo(other)) {
        if (other.findPathWaiting || other.repeaterCommandWaiting) {
          finishRadio(job, "A route command is already waiting; retry after it completes"); return;
        }
        busy = true;
      }
    if (busy) {
      if (!job.findPathWaiting) {
        job.findPathWaiting = true; job.deadline = millis() + 30000;
      }
      return;
    }
    if (job.findPathWaiting) {
      job.findPathWaiting = false;
      job.deadline = millis() + job.io.delayMs;
    }
    // The command's own ACK may still be queued. Use the normal queued-radio
    // admission rather than rejecting every authenticated DM as busy.
    if (!owner.radio_.queuedReady()) {
      finishRadio(job, "Shared modem unavailable; route probe was not sent"); return;
    }
    uint32_t tag = 0, earliest = 0, latest = 0;
    if (!trustedNetworkTime(earliest, latest) || !messageTimestamp(tag)) {
      finishRadio(job, "Route discovery requires a trusted clock"); return;
    }
    if (recoverSelected) {
      auto *slot = routeContactSlot(selected);
      if (!slot) { finishRadio(job, "Bot contacts busy; retry after active commands complete"); return; }
      recovered.used = true; recovered.acceptedUtc = learnedUtc();
      *slot = recovered; learned.changed(millis()); ++contactsRecovered;
    }
    memcpy(job.io.principal, selected, 32);
    const auto *contact = findPathContact(job);
    if (!contact) { finishRadio(job, "Route discovery contact unavailable"); return; }
    knownSession = knownSession || (contact->loginKnown && (contact->loginPermissions & 3));
    if (best) {
      job.best = {}; job.best.original = contact->route; job.best.until = millis() + 300000;
      job.io.grant = repeaterGrant; job.repeaterIndex = int8_t(index);
      addBestPath(job, contact->route, "current");
      if (index >= 0) {
        const auto &seed = repeaterPolicy.targets[unsigned(index)].path;
        if (seed.known) {
          PeerRoute route; route.learn(seed.bytes, uint8_t((seed.width - 1) << 6 | seed.count));
          addBestPath(job, route, "seed");
        }
      }
      job.deadline = millis() + 30000;
    }
    mesh::Packet *packet = nullptr;
    if (knownSession) {
      packet = findPathTelemetry(*contact, tag);
      job.repeaterTag = tag;
    } else {
      // Establish a session only when neither login nor a prior request succeeded.
      packet = loginRequest(*contact, tag);
    }
    if (!packet) { finishRadio(job, "Route probe packet capacity exhausted"); return; }
    job.io.routeType = 0;
    if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + job.io.routeSize), true,
                  false, packet, principal(job.event))) {
      releasePacket(packet); finishRadio(job, capacityError); return;
    }
    if (!owner.worker_.ioCurrent(job.io.token) || int32_t(millis() - job.deadline) >= 0) {
      releasePacket(packet);
      finishRadio(job, "Route probe cancelled or deadline expired before queue admission"); return;
    }
    // Revision 4 waits for a tagged telemetry PATH from flood discovery.
    job.io.revision = knownSession ? 4 : 0;
    job.pathReady = false; job.outbound = packet;
    routing.flood(*this, packet, routing.defaultScope(), policy.pathWidth);
  }
  bool findPathResponse(mesh::Packet *packet, Contact &contact, const uint8_t *data,
                        size_t size, const uint8_t *path = nullptr, uint8_t length = 0xff) {
    if (packet->_localReflection || size < 5) return false;
    uint32_t tag = 0; memcpy(&tag, data, 4);
    const bool baseTelemetry = size >= 8 && data[4] == TELEM_CHANNEL_SELF &&
        (data[5] == 116 || data[5] == 103);
    for (auto &job : invocations)
      if (job.used && job.ioPending && routeSearchIo(job) &&
          contact.id.matches(job.io.principal) && owner.worker_.ioCurrent(job.io.token) &&
          int32_t(millis() - job.deadline) < 0 && routeSearchCurrent(job)) {
        if (job.io.revision == 0 || job.io.revision == 4) {
          if (job.io.revision == 4) {
            if (!path || tag != job.repeaterTag || !baseTelemetry) return false;
          } else {
            const uint32_t now = owner.rtc_.getCurrentTime();
            if ((!path && !job.io.routeType) || size < 13 || size >= 13 + CIPHER_BLOCK_SIZE || data[4] ||
                uint64_t(tag) + 120 < now || uint64_t(now) + 120 < tag) return false;
            for (size_t i = 13; i < size; ++i) if (data[i]) return false;
            contact.loginKnown = true; contact.loginPermissions = data[7];
            if (!(data[7] & 3) && job.io.kind != BotIoRequest::RepeaterCommand) return false;
          }
          if (path) {
            job.io.routeWidth = uint8_t((length >> 6) + 1);
            job.io.routeSize = uint8_t((length & 63) * job.io.routeWidth);
            memcpy(job.io.route, path, job.io.routeSize);
            if (packet->isRouteFlood()) job.returnRoute.learn(packet->path, packet->path_len);
          }
          if (job.io.kind == BotIoRequest::FindBestPath) {
            PeerRoute route; route.learn(job.io.route, uint8_t((job.io.routeWidth - 1) << 6 |
                                                             (job.io.routeSize / job.io.routeWidth)));
            route.scoped = routing.scope(packet); addBestPath(job, route, "flood");
            job.io.revision = 3; job.deadline = job.best.until;
            sendFindPathReturn(job);
            // A very fast reply can precede the local TX completion. Keep its
            // packet ownership until the terminal receipt arrives.
          } else {
            job.io.revision = 1;
            confirmFindPath(job);
          }
        } else if (job.io.revision == 2 && !path && tag == job.repeaterTag && baseTelemetry) {
          // Base telemetry starts with self voltage (116) or temperature (103).
          // A delayed login has byte 4 == 0 and must never confirm a route,
          // even if its server timestamp happens to equal our request tag.
          // Upstream repeaters answer a direct REQ with plain RESPONSE,
          // using a flood if their reverse route is unknown. Retain the
          // outbound route we actually tested; a PATH cannot replace it here.
          if (job.io.kind == BotIoRequest::FindBestPath) {
            job.pathReady = true;
            if (job.result.transmitted) bestPathProbeDone(job);
            return true;
          }
          contact.route.learn(job.io.route, uint8_t((job.io.routeWidth - 1) << 6 |
                                                   (job.io.routeSize / job.io.routeWidth)));
          contact.route.scoped = routing.scope(packet);
          confirmedRoute(contact);
          job.pathReady = true;
          if (job.result.transmitted) finishFindPath(job, true);
        } else return false;
        return true;
      }
    return false;
  }
  bool repeaterResponse(mesh::Packet *packet, Contact &contact, const uint8_t *data, size_t size) {
    if (packet->_localReflection || size < 4) return false;
    for (auto &job : invocations)
      if (job.used && job.ioPending && repeaterIo(job) && job.repeaterIndex >= 0 &&
          !job.repeaterResponse && contact.id.matches(repeaterPolicy.targets[unsigned(job.repeaterIndex)].key) &&
          job.io.grant == repeaterGrant && repeaterAuthority(job) &&
          owner.worker_.ioCurrent(job.io.token) && int32_t(millis() - job.deadline) < 0) {
        auto &state = repeaters[unsigned(job.repeaterIndex)];
        uint32_t tag = 0; memcpy(&tag, data, 4);
        size_t length = 0;
        if (job.io.kind == BotIoRequest::RepeaterStatus) {
          if (tag != job.repeaterTag) continue;
          length = 60;
        } else {
          const uint32_t now = owner.rtc_.getCurrentTime();
          if (tag <= state.loginTimestamp || uint64_t(tag) + 120 < now || uint64_t(now) + 120 < tag) continue;
          length = 13;
        }
        if (size < length || size >= length + CIPHER_BLOCK_SIZE) {
          failRepeater(job, BotRepeaterError::Malformed, "Repeater response length does not match the native status/login format");
          return false;
        }
        for (size_t i = length; i < size; ++i) if (data[i]) {
          failRepeater(job, BotRepeaterError::Malformed, "Repeater response has nonzero padding"); return false;
        }
        if (job.io.kind == BotIoRequest::RepeaterStatus) {
          BotRepeaterStats stats;
          if (!decodeBotRepeaterStats(data + 4, 56, stats)) {
            failRepeater(job, BotRepeaterError::Malformed, "Repeater status decoding failed"); return false;
          }
          state.snapshot.stats = stats; state.snapshot.available = true;
          state.sampledMs = owner.node_.uptimeMs;
          state.snapshot.sampledUtc = state.requestedUtc +
              uint32_t((state.sampledMs - state.requestedMs) / 1000);
        } else {
          if (data[4] == 0) { contact.loginKnown = true; contact.loginPermissions = data[7]; }
          if (data[4] || !(data[7] & 3)) {
            failRepeater(job, BotRepeaterError::Permission, "Repeater login did not grant read access"); return false;
          }
          state.loginTimestamp = tag; job.result.repeaterPermissions = data[7];
        }
        state.snapshot.error = BotRepeaterError::None; state.failures = 0;
        job.result.repeater = repeaterSnapshot(unsigned(job.repeaterIndex));
        job.repeaterResponse = true;
        if (job.result.transmitted) finishRadio(job);
        return true;
      }
    return false;
  }
  void onAckRecv(mesh::Packet *packet, uint32_t ack) override {
    if (packet->_localReflection) return;
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
    for (auto &entry : ownerSends)
      if (entry.used && entry.state < 5 && entry.ack == ack && uint32_t(millis() - entry.at) < 45000) {
        entry.flags |= 2;
        ownerState(entry, 4);
      }
#endif
    for (auto &invocation : invocations)
      if (invocation.used && invocation.ackExpected && invocation.expectedAck == ack)
        invocation.acked = true;
  }
  mesh::Packet *makeAdvert(bool ownerNotification = false, const uint8_t *key = nullptr) {
    if (!ownerNotification && lastAdvert && uint32_t(millis() - lastAdvert) < 900000) {
      reject("Bot advert rate limited (15 minutes)"); return nullptr;
    }
    uint8_t data[MAX_ADVERT_DATA_SIZE]{};
    AdvertDataBuilder builder(ADV_TYPE_CHAT, meshPolicy.name);
    auto *packet = createAdvert(self_id, data, builder.encodeTo(data));
    if (!packet) { reject("Bot advert packet capacity exhausted"); return nullptr; }
    if (!capacity(owner.radio_.getEstAirtimeFor(packet->getRawLength()), true, false, key ? packet : nullptr, key)) {
      releasePacket(packet); reject(capacityError); return nullptr;
    }
    lastAdvert = millis() ? millis() : 1;
    return packet;
  }
  void onTraceRecv(mesh::Packet *packet, uint32_t tag, uint32_t auth, uint8_t flags,
                   const uint8_t *snrs, const uint8_t *hashes, uint8_t size) override {
    if (packet->_localReflection) return;
    for (auto &job : invocations)
      if (job.used && job.traceActive && !job.traceReady && uint32_t(millis() - job.traceAt) < 30000 &&
          job.traceTag == tag && job.traceAuth == auth && job.traceSize == size &&
          job.traceWidth == (1u << flags) && !memcmp(job.traceRoute, hashes, size) &&
          packet->path_len == size / job.traceWidth) {
        job.traceResult.width = job.traceWidth;
        job.traceResult.count = packet->path_len;
        memcpy(job.traceResult.snr, snrs, job.traceResult.count);
        job.traceReady = true;
        if (job.ioPending && job.io.kind == BotIoRequest::Trace &&
            !job.io.traceSendOnly && job.traceTransmitted) completeTrace(job);
      }
  }
  void completeTrace(Invocation &job) {
    job.result.trace = job.traceResult;
    job.result.found = true;
    job.result.queued = true; job.result.transmitted = job.traceTransmitted;
    job.result.radioJob = job.traceJob;
    job.traceActive = false;
    if (!formatBotTrace(job.traceResult, job.result.value, sizeof(job.result.value),
                        job.event.replyLimit, job.result.truncated)) {
      finishRadio(job, "TRACE measurements exceed the reply size"); return;
    }
    finishRadio(job);
  }
  bool forwardAllowed(const Invocation &job) const {
    return forwarding.enabled() && job.event.forwardAccess && job.event.authenticated &&
        !job.event.channel[0] && !job.event.local && job.event.forwardGrant == forwardGrant &&
        !memcmp(job.event.sender, forwarding.from, 32) &&
        memcmp(self_id.pub_key, forwarding.from, 32) && memcmp(self_id.pub_key, forwarding.to, 32);
  }
  Contact *freshDirectContact(const uint8_t key[32]) {
    for (auto &contact : contacts)
      if (contact.used && contact.id.matches(key) && contact.route.length != 0xff &&
          mesh::Packet::isValidPathLen(contact.route.length) &&
          uint32_t(millis() - contact.routeAt) < (BotLearnedState::FreshRouteSeconds * 1000) &&
          uint32_t(millis() - contact.heard) < (BotLearnedState::FreshRouteSeconds * 1000)) return &contact;
    return nullptr;
  }
  bool routeLoops(const PeerRoute &route) const {
    const unsigned width = (route.length >> 6) + 1u;
    for (unsigned i = 0; i < (route.length & 63u); ++i)
      if (!memcmp(route.bytes + i * width, self_id.pub_key, width)) return true;
    return false;
  }
  bool reminderEligible(const BotReminderDispatch &dispatch) {
    uint32_t earliest, latest;
    auto *contact = freshDirectContact(dispatch.principal);
    return owner.worker_.reminderCurrent(dispatch) && contact && !contact->id.matches(self_id.pub_key) &&
        !routeLoops(contact->route) && trustedNetworkTime(earliest, latest) &&
        earliest >= dispatch.due && earliest - dispatch.due <= BotTimerOverdueSeconds;
  }
  void finishReminder(BotReminderState outcome, const char *error = nullptr) {
    if (!owner.worker_.completeReminder(reminder.id, outcome))
      owner.fault("Reminder completion ownership lost; durable outcome unknown");
    if (error) owner.fault(error);
    reminderActive = false; reminderPacket = nullptr;
  }
  void reminderIo() {
    BotReminderDispatch offer;
    if (owner.worker_.inspectReminder(offer))
      owner.worker_.approveReminder(reminderEligible(offer) && owner.radio_.queuedReady() &&
                                     !owner.radio_.hasPendingWork() && capacity(0, false));
    if (!reminderActive && owner.worker_.takeReminder(reminder)) {
      reminderActive = true; reminderDeadline = millis() + 5000;
      if (!reminderEligible(reminder) || !owner.radio_.queuedReady()) {
        finishReminder(BotReminderState::Unknown, "Reminder claimed but route/time/grant/source unavailable; no replay"); return;
      }
      auto *contact = freshDirectContact(reminder.principal);
      char text[BotReplyLimit + 1];
      const int size = snprintf(text, sizeof(text), "Reminder #%u: %s", reminder.id, reminder.text);
      uint32_t timestamp;
      if (size <= 0 || size > int(BotReplyLimit) || !messageTimestamp(timestamp)) {
        finishReminder(BotReminderState::Unknown, "Reminder timestamp/text unavailable after claim"); return;
      }
      uint8_t plain[5 + BotReplyLimit]{}, secret[32];
      memcpy(plain, &timestamp, 4); memcpy(plain + 5, text, size);
      self_id.calcSharedSecret(secret, contact->id);
      auto *packet = createDatagram(PAYLOAD_TYPE_TXT_MSG, contact->id, secret, plain, size + 5);
      wipe(secret, sizeof(secret));
      if (!packet) { finishReminder(BotReminderState::Unknown, "Reminder native packet capacity exhausted"); return; }
      const auto &route = contact->route;
      const unsigned path = (route.length & 63u) * ((route.length >> 6) + 1u);
      if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + path), true,
                    false, packet, reminder.principal)) {
        releasePacket(packet); finishReminder(BotReminderState::Unknown, capacityError); return;
      }
      reminderPacket = packet;
      rememberOutbound(packet);
      sendDirect(packet, route.bytes, route.length);
      ++stats.replies;
    }
    if (reminderActive && (!owner.worker_.reminderCurrent(reminder) ||
                          int32_t(millis() - reminderDeadline) >= 0))
      finishReminder(BotReminderState::Unknown, "Reminder TX cancelled/deadline; outcome unknown, no retry");
  }
  bool meshIoCurrent(const Invocation &job) const {
    if (job.io.kind == BotIoRequest::Wait && job.io.waitKind == BotIoRequest::ChannelWait)
      return meshPolicy.channelWait && job.io.grant == meshGrant;
    if (((job.io.kind == BotIoRequest::Send && !job.io.reply && !job.event.channel[0]) ||
         (job.io.kind == BotIoRequest::Wait && job.io.waitKind == BotIoRequest::TextWait)) &&
        memcmp(job.io.principal, job.event.sender, 32))
      return job.io.grant == meshGrant && meshPolicy.allows(job.io.principal);
    return true;
  }
  void finishRadio(Invocation &invocation, const char *error = nullptr, bool timeoutResult = false) {
#if MESHCORE_MAST_ADMIN && !defined(NRF52_PLATFORM)
    if (invocation.replayTicket) {
      if (auto *admin = MastAdmin::service()) admin->abandonTimestamp(invocation.replayTicket);
      invocation.replayTicket = 0;
    }
#endif
    if (!error && (!owner.worker_.ioCurrent(invocation.io.token) ||
                   (int32_t(millis() - invocation.deadline) >= 0 && !timeoutResult)))
      error = "Radio completion cancelled/late; effect may already have occurred";
    if (invocation.io.kind == BotIoRequest::Forward && !forwardAllowed(invocation))
      error = "Forward grant revoked; remote outcome may be unknown";
    if (!meshIoCurrent(invocation))
      error = "Mesh grant revoked; admitted TX may already have occurred";
    if (!error && invocation.io.kind == BotIoRequest::RepeaterCommand && !repeaterCommandCurrent(invocation))
      error = "Repeater CLI authority revoked; remote outcome may be unknown";
    if (repeaterIo(invocation) && invocation.repeaterIndex >= 0 &&
        (invocation.io.grant != repeaterGrant || !repeaterAuthority(invocation))) {
      invocation.result.repeater.error = BotRepeaterError::Cancelled;
      error = "Repeater grant revoked; admitted request may already have transmitted";
    }
    invocation.result.ok = error == nullptr;
    if (error) {
      snprintf(invocation.result.error, sizeof(invocation.result.error), "%s", error);
      invocation.result.value[0] = 0;
      invocation.result.packet = {}; invocation.result.trace = {};
    }
    if (!owner.worker_.completeRadio(invocation.result))
      reject("Native radio completion ownership lost");
    invocation.ioPending = false; invocation.outbound = nullptr;
    invocation.waitingForCooldown = false;
    invocation.findPathWaiting = invocation.repeaterCommandWaiting = false;
    if (error && (invocation.io.kind == BotIoRequest::Trace ||
                  (invocation.io.kind == BotIoRequest::Wait && invocation.io.waitKind == BotIoRequest::TraceWait)))
      invocation.traceActive = false;
  }
  void logQueuedTxResult(mesh::Packet *packet, const mesh::QueuedTransmitResult &result) override {
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
    for (auto &entry : ownerSends) if (entry.used && entry.packet == packet) {
      if (result.state == queued_tx::ACCEPTED) ownerState(entry, entry.flags & 2 ? 4 : 2);
      else {
        entry.packet = nullptr;
        if (result.state == queued_tx::SUCCEEDED) {
          entry.flags |= 1;
          ownerState(entry, entry.flags & 2 ? 4 : 3);
        } else ownerState(entry, result.state == queued_tx::REJECTED ? 5 : 6, 6);
      }
    }
#endif
    if (result.state == queued_tx::ACCEPTED) adaptive.accepted(packet);
    else adaptive.finish(millis(), packet, result.has_rf_ms || result.state == queued_tx::REJECTED, result.rf_ms);
    if (packet == adminReplyPacket && result.state != queued_tx::ACCEPTED) {
      adminAcknowledged(adminReplyTicket, result.state == queued_tx::SUCCEEDED);
      adminReplyPacket = nullptr; adminReplyTicket = 0;
    }
    if (reminderActive && reminderPacket == packet && result.state != queued_tx::ACCEPTED) {
      const bool sent = result.state == queued_tx::SUCCEEDED && owner.worker_.reminderCurrent(reminder) &&
                        int32_t(millis() - reminderDeadline) < 0;
      finishReminder(sent ? BotReminderState::Sent : BotReminderState::Unknown,
                     sent ? nullptr : "Reminder TX failure/late completion; outcome unknown");
    }
    for (auto &invocation : invocations)
      if (invocation.used && invocation.ioPending && invocation.outbound == packet) {
        const bool message = invocation.io.kind == BotIoRequest::Send || invocation.io.kind == BotIoRequest::Forward;
        invocation.result.radioJob = result.job;
        if (result.state == queued_tx::ACCEPTED) {
          invocation.result.queued = true;
          if (message) {
            invocation.lastQueued = true; invocation.lastTransmitted = false;
            invocation.lastRadioJob = result.job;
          }
          if (invocation.io.kind == BotIoRequest::Trace) invocation.traceJob = result.job;
        } else if (result.state == queued_tx::SUCCEEDED) {
          invocation.result.transmitted = true;
          invocation.result.acknowledged = invocation.acked;
          if (message) { invocation.lastTransmitted = true; invocation.lastRadioJob = result.job; }
          if (invocation.io.kind == BotIoRequest::Advert)
            strcpy(invocation.result.value, "Advert TX completed");
          invocation.outbound = nullptr;
          if (invocation.io.kind == BotIoRequest::Trace) {
            invocation.traceTransmitted = true;
            if (invocation.io.traceSendOnly) finishRadio(invocation);
            else if (invocation.traceReady) completeTrace(invocation);
          } else if (invocation.io.kind == BotIoRequest::FindBestPath) {
            if (int32_t(millis() - invocation.deadline) >= 0)
              finishRadio(invocation, "Route probe TX completed late; learned route retained");
            else if (invocation.pathReady) bestPathProbeDone(invocation);
          } else if (invocation.io.kind == BotIoRequest::FindPath || invocation.repeaterCommandRepair) {
            if (invocation.repeaterCommandRepair && int32_t(millis() - invocation.deadline) >= 0) {
              finishRadio(invocation, "Repeater repair TX completed late; command was not retried"); continue;
            }
            if (invocation.pathReady) finishFindPath(invocation, true);
            else confirmFindPath(invocation);
          } else if (repeaterIo(invocation)) {
            if (invocation.repeaterResponse) finishRadio(invocation);
          } else if (invocation.io.kind == BotIoRequest::RepeaterCommand) {
            if (int32_t(millis() - invocation.deadline) >= 0)
              finishRadio(invocation, invocation.io.repeaterRead ? "Repeater CLI query TX completed late; not retried" :
                          "Repeater CLI TX completed late; command may have applied; not retried");
            else if (invocation.repeaterResponse) finishRadio(invocation, nullptr, true);
            else invocation.deadline = millis() + companionReplyWait(packet, packet->getPathHashCount());
          } else finishRadio(invocation);
        } else if (repeaterIo(invocation))
          failRepeater(invocation, BotRepeaterError::Transmission,
                       result.state == queued_tx::UNKNOWN || !result.has_rf_ms ?
                       "Repeater request TX outcome unknown; not retried" : "Repeater request TX failed");
        else finishRadio(invocation, result.state == queued_tx::UNKNOWN || !result.has_rf_ms ?
                          "Native TX outcome unknown" : "Native TX failed");
      }
  }
  void logTxFail(mesh::Packet *packet, int) override {
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
    for (auto &entry : ownerSends) if (entry.used && entry.packet == packet) {
      entry.packet = nullptr; ownerState(entry, 6, 6);
    }
#endif
    owner.fault("Bot radio transmission failed or uncertain; inspect radio status; no automatic retry");
    adaptive.released(millis(), packet);
    if (packet == adminReplyPacket) {
      adminAcknowledged(adminReplyTicket, false);
      adminReplyPacket = nullptr; adminReplyTicket = 0;
    }
    if (reminderActive && reminderPacket == packet)
      finishReminder(BotReminderState::Unknown, "Reminder native queue admission failed; claim not replayed");
    for (auto &invocation : invocations)
      if (invocation.used && invocation.ioPending && invocation.outbound == packet) {
        if (repeaterIo(invocation))
          failRepeater(invocation, BotRepeaterError::Transmission, "Repeater request queue admission failed; not retried");
        else finishRadio(invocation, "Native radio queue admission failed");
      }
  }
  void radioIo() {
    BotIoRequest request;
    while (owner.worker_.pollRadio(request)) {
      Invocation *invocation = nullptr;
      for (auto &candidate : invocations)
        if (candidate.used && !candidate.cancelled && candidate.job == request.token.job) { invocation = &candidate; break; }
      if (!invocation || !owner.worker_.ioCurrent(request.token)) {
        if (!owner.worker_.rejectRadio(request.token, "Radio request cancelled before admission"))
          reject("Stale radio request ownership lost");
        continue;
      }
      auto &job = *invocation;
#ifdef MESH_PACKET_ENGINE_API
      mesh::PacketOriginScope origin(packetOrigin(),
          {job.event.engineOrigin, job.event.reflectionOrigin});
#endif
      job.repeaterIndex = -1;
      job.io = request; job.returnRoute = {}; resetBotIoResult(job.result); job.result.token = request.token;
      job.repeaterCommandRepair = job.repeaterCommandRepaired = false;
      job.ioPending = true; job.deadline = millis() + request.delayMs;
      const char *action = request.kind == BotIoRequest::Trace || routeSearchIo(job) ? "action_trace" :
                           request.kind == BotIoRequest::Advert ? "action_advert" :
                           request.kind == BotIoRequest::Send || request.kind == BotIoRequest::RepeaterCommand ? "action_send" :
                           request.kind == BotIoRequest::Forward ? "action_forward" : nullptr;
      if (action) {
        const auto flags = policy.flags(job.event, action);
        if (!(flags & (job.event.targeted ? BotRadioPolicy::AddressedReply : BotRadioPolicy::BareReply)))
          job.suppressReply = true;
        if (!(flags & (job.event.targeted ? BotRadioPolicy::AddressedExecute : BotRadioPolicy::BareExecute))) {
          finishRadio(job, "Native command policy denies radio action"); continue;
        }
      }
      if (request.kind == BotIoRequest::Send && request.reply &&
          (job.suppressReply || !(policy.flags(job.event, job.event.name) &
            (job.event.targeted ? BotRadioPolicy::AddressedReply : BotRadioPolicy::BareReply)))) {
        finishRadio(job, "Native command policy disables replies"); continue;
      }
      if (!request.delayMs || request.delayMs > 30000 ||
          !memchr(request.key, 0, sizeof(request.key))) {
        finishRadio(job, "Invalid native radio wait bounds"); continue;
      }
      if (routeSearchIo(job)) {
        if (request.kind == BotIoRequest::FindBestPath) job.io.grant = repeaterGrant;
        startFindPath(job); continue;
      }
      if (request.kind == BotIoRequest::RepeaterCommand) {
        startRepeaterCommand(job); continue;
      }
      if (request.kind == BotIoRequest::RepeaterTargets) {
        if (!ownerKey(job.event)) finishRadio(job, "Repeater groups require a currently trusted-owner private DM");
        else resolveRepeaterTargets(job);
        continue;
      }
      if (request.kind == BotIoRequest::RepeaterNext || repeaterIo(job)) {
        startRepeater(job); continue;
      }
      if (request.kind == BotIoRequest::Inspect) {
#if !ONCHIP_BOT_COMPACT_PROFILE
        if (!strcmp(request.key, "packet_report") && request.revision < packet_engine::EngineLimit) {
          job.result.found = owner.packetReport_ && owner.packetReport_(request.revision, job.result.packetReport);
          finishRadio(job);
          continue;
        }
#endif
        if (strcmp(request.key, "neighbors") || request.revision < 1 || request.revision > 16)
          finishRadio(job, "Invalid native inspection");
        else {
          neighbors(request.revision, job.result.value, job.event.replyLimit + 1);
          finishRadio(job);
        }
        continue;
      }
      if (request.kind == BotIoRequest::Admin) {
#if defined(MESHCORE_MAST_ADMIN) && MESHCORE_MAST_ADMIN
        if (!ownerKey(job.event)) { finishRadio(job, "Admin requires a currently trusted-owner private DM"); continue; }
        const char *command = request.value;
        if (!strncmp(command, "role password", 13)) {
          finishRadio(job, "Role administrator passwords require encrypted Management RF; bot programs denied");
          continue;
        }
        if (!memchr(command, 0, sizeof(request.value)) ||
            (strncmp(command, "bot ", 4) && strcmp(command, "status") && strcmp(command, "job") &&
             strcmp(command, "source status") && strcmp(command, "source help") &&
             strcmp(command, "source remove") && strcmp(command, "source rollback") &&
             strncmp(command, "roles ", 6) && strncmp(command, "role-path", 9) &&
             strcmp(command, "role help") &&
             strncmp(command, "role config ", 12) && strncmp(command, "role name ", 10) &&
             strncmp(command, "role key ", 9) && strncmp(command, "role advert ", 12) &&
             strcmp(command, "reboot") && strcmp(command, "apply"))) {
          finishRadio(job, "Use bot help; credentials and bulk source/data require native management CLI/web"); continue;
        }
#ifdef NRF52_PLATFORM
        auto *admin = MastAdmin::service();
        if (!admin->rememberTimestamp(job.event.sender, job.event.timestamp)) {
          finishRadio(job, "Owner command replay/old timestamp or durable replay storage unavailable"); continue;
        }
        MastAdmin::Reply reply;
        admin->execute(command, reply, job.job);
        strcpy(job.result.value, reply.text); job.adminTicket = reply.ticket;
        finishRadio(job);
#endif
#else
        finishRadio(job, "Native owner administration not enabled in this build");
#endif
        continue;
      }
      if (request.kind == BotIoRequest::Advert) continue;
      if (request.kind == BotIoRequest::Wait) {
        if (request.waitKind > BotIoRequest::ChannelWait || request.pathWidth > 3 || request.routeType > 2 ||
            request.waitAck != (request.waitKind == BotIoRequest::AckWait))
          finishRadio(job, "Invalid native packet filter");
        else if (request.waitKind == BotIoRequest::TraceWait) {
          if (!job.traceActive || !job.traceTransmitted || uint32_t(millis() - job.traceAt) >= 30000)
            finishRadio(job, "TRACE wait requires a fresh unconsumed sent trace");
        } else if (request.waitKind == BotIoRequest::ChannelWait) {
          if (!job.event.channelVerified || !job.event.channel[0] || job.event.local ||
              !meshPolicy.channelWait || request.grant != meshGrant)
            finishRadio(job, "Channel wait grant absent/revoked");
        } else if (!job.event.authenticated || job.event.channel[0] || job.event.local)
          finishRadio(job, "Packet waits require an authenticated nonlocal DM caller");
        else if (request.waitKind == BotIoRequest::TextWait && memcmp(request.principal, job.event.sender, 32) &&
                 (request.grant != meshGrant || !meshPolicy.allows(request.principal) ||
                  memcmp(request.principal, job.dmTarget, 32)))
          finishRadio(job, "Additional peer wait requires live grant and preceding send to that peer");
        else if (request.waitAck && !job.ackExpected)
          finishRadio(job, "ACK wait requires a previous send in this invocation");
        continue;
      }
      if (request.kind == BotIoRequest::Trace) {
        if (job.traceActive && uint32_t(millis() - job.traceAt) < 30000) {
          finishRadio(job, "Previous TRACE pending; consume its result before another trace"); continue;
        }
        if (!request.routeSize || request.routeSize > BotTraceLimit ||
            (request.routeWidth != 1 && request.routeWidth != 2 &&
             request.routeWidth != 4 && request.routeWidth != 8) ||
            request.routeSize % request.routeWidth || request.routeSize / request.routeWidth > BotTraceHopLimit) {
          finishRadio(job, "Invalid native TRACE route"); continue;
        }
        getRNG()->random(reinterpret_cast<uint8_t *>(&job.traceTag), 4);
        getRNG()->random(reinterpret_cast<uint8_t *>(&job.traceAuth), 4);
        const uint8_t flags = request.routeWidth == 1 ? 0 : request.routeWidth == 2 ? 1 :
                              request.routeWidth == 4 ? 2 : 3;
        auto *packet = createTrace(job.traceTag, job.traceAuth, flags);
        if (!packet) { finishRadio(job, "Native TRACE packet capacity exhausted"); continue; }
        if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + request.routeSize), true,
                      false, packet, principal(job.event))) {
          releasePacket(packet); finishRadio(job, capacityError); continue;
        }
        job.outbound = packet;
        job.traceActive = true; job.traceReady = job.traceTransmitted = false;
        job.traceAt = millis(); job.traceSize = request.routeSize; job.traceWidth = request.routeWidth;
        memcpy(job.traceRoute, request.route, request.routeSize);
        job.ackExpected = job.acked = false;
        sendDirect(packet, request.route, request.routeSize);
        ++stats.traces;
        continue;
      }
      if ((request.kind != BotIoRequest::Send && request.kind != BotIoRequest::Forward) ||
          !owner.radio_.queuedReady() ||
          !memchr(request.value, 0, sizeof(request.value))) {
        finishRadio(job, "Native radio unavailable or invalid operation"); continue;
      }
      Contact *destination = nullptr;
      if (request.kind == BotIoRequest::Forward) {
        const auto &copy = job.offered;
        if (!forwardAllowed(job) || request.grant != forwardGrant || !request.packetId ||
            request.packetId != copy.info.id || !copy.info.forwardable ||
            uint32_t(millis() - copy.at) >= 30000) {
          finishRadio(job, "Forward requires the latest eligible copied DM and live pair grant"); continue;
        }
        destination = freshDirectContact(forwarding.to);
        if (!destination) {
          finishRadio(job, "Forward destination has no fresh authenticated direct route; no flood fallback"); continue;
        }
        if (routeLoops(destination->route)) { finishRadio(job, "Forward destination route loops through this bot"); continue; }
        char forwardedText[BotReplyLimit + 1] = "Fwd ";
        for (unsigned i = 0; i < 32; ++i) snprintf(forwardedText + 4 + 2 * i, 3, "%02x", job.event.sender[i]);
        if (strlen(copy.text) > BotReplyLimit - 70) {
          finishRadio(job, "Forward text plus full sender attribution exceeds native bound"); continue;
        }
        strcpy(forwardedText + 68, ": "); strcpy(forwardedText + 70, copy.text);
        Forwarded *slot = nullptr;
        bool duplicate = false;
        for (auto &entry : forwarded) {
          if (entry.used && uint32_t(millis() - entry.at) < 120000)
            duplicate = duplicate || !memcmp(entry.digest, copy.digest, sizeof(entry.digest));
          else if (!slot) slot = &entry;
        }
        if (duplicate || !slot) {
          finishRadio(job, duplicate ? "Copied DM already forwarded/attempted" : "Forward dedup capacity exhausted"); continue;
        }
        memcpy(slot->digest, copy.digest, sizeof(slot->digest));
        slot->used = true; slot->at = millis();
        job.offered.info.forwardable = false;
        strcpy(request.value, forwardedText);
      } else if (!request.reply &&
                 (job.event.channel[0] ?
                    (!job.event.channelVerified || request.packetKind != BotIoRequest::ChannelPacket) :
                    (!job.event.authenticated || request.packetKind != BotIoRequest::TextPacket))) {
        finishRadio(job, "Composed packet authority/kind does not match invocation"); continue;
      }
      if (request.kind == BotIoRequest::Send && !request.reply && !job.event.channel[0] &&
          memcmp(request.principal, job.event.sender, 32)) {
        if (request.grant != meshGrant || !meshPolicy.allows(request.principal)) {
          finishRadio(job, "Native DM destination grant revoked/not granted"); continue;
        }
        destination = freshDirectContact(request.principal);
        if (!destination || routeLoops(destination->route)) {
          finishRadio(job, "Granted DM destination requires fresh authenticated direct route; no flood fallback"); continue;
        }
      }
      const size_t size = strlen(request.value);
      if (!size || size > job.event.replyLimit || size > BotReplyLimit) {
        finishRadio(job, "Native reply length invalid"); continue;
      }
      if (job.event.channel[0]) {
        auto *packet = channelReply(request.value, job);
        if (!packet) { finishRadio(job, "Native channel packet capacity/length unavailable"); continue; }
        if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len), true,
                      false, packet, principal(job.event))) {
          releasePacket(packet); finishRadio(job, capacityError); continue;
        }
        job.ackExpected = false; job.acked = false; job.outbound = packet;
        rememberOutbound(packet); routeReply(packet, job); ++stats.replies;
        continue;
      }
      uint8_t plain[5 + BotReplyLimit]{};
      for (size_t i = 0; i < size; ++i)
        if (static_cast<unsigned char>(request.value[i]) < 32 ||
            static_cast<unsigned char>(request.value[i]) > 126) {
          finishRadio(job, "Native text must be printable ASCII"); break;
        }
      if (!job.ioPending) continue;
      uint32_t timestamp;
      if (!messageTimestamp(timestamp)) { finishRadio(job, "Native timestamp unavailable"); continue; }
      memcpy(plain, &timestamp, 4); memcpy(plain + 5, request.value, size);
      uint8_t forwardingSecret[32]{};
      if (destination) self_id.calcSharedSecret(forwardingSecret, destination->id);
      auto *packet = createDatagram(PAYLOAD_TYPE_TXT_MSG,
                                    destination ? destination->id : mesh::Identity(job.event.sender),
                                    destination ? forwardingSecret : job.secret, plain, 5 + size);
      wipe(forwardingSecret, sizeof(forwardingSecret));
      if (!packet) { finishRadio(job, "Native DM packet capacity exhausted"); continue; }
      const auto &route = destination ? destination->route : job.route;
      const unsigned pathBytes = route.length == 0xff ? 0 :
          (route.length & 63u) * ((route.length >> 6) + 1u);
      if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + pathBytes +
                                                (route.scoped ? 4 : 0)), true,
                    false, packet, principal(job.event))) {
        releasePacket(packet); finishRadio(job, capacityError); continue;
      }
#ifdef MESH_PACKET_ENGINE_API
      job.expectedAck = packet->_expectedAck;
#else
      mesh::Utils::sha256(reinterpret_cast<uint8_t *>(&job.expectedAck), 4,
                          plain, size + 5, self_id.pub_key, 32);
#endif
      job.ackExpected = true; job.acked = false; job.outbound = packet;
      memcpy(job.dmTarget, destination ? destination->id.pub_key : job.event.sender, 32);
      rememberOutbound(packet);
      if (destination) sendDirect(packet, route.bytes, route.length);
      else routeReply(packet, job);
      ++stats.replies;
    }
    for (auto &job : invocations) if (job.used && job.ioPending) {
#ifdef MESH_PACKET_ENGINE_API
      mesh::PacketOriginScope origin(packetOrigin(),
          {job.event.engineOrigin, job.event.reflectionOrigin});
#endif
      if (!owner.worker_.ioCurrent(job.io.token)) {
        finishRadio(job, "Radio operation cancelled; outcome may be unknown");
      } else if (routeSearchIo(job) && !routeSearchCurrent(job)) {
        finishRadio(job, "Route command permission or repeater configuration changed; learned route retained");
      } else if (job.io.kind == BotIoRequest::RepeaterCommand && !repeaterCommandCurrent(job)) {
        finishRadio(job, "Repeater CLI authority revoked; remote outcome may be unknown");
      } else if (repeaterIo(job) && (job.io.grant != repeaterGrant || !repeaterAuthority(job))) {
        failRepeater(job, BotRepeaterError::Cancelled, "Repeater grant revoked; request outcome may be unknown");
      } else if (job.io.kind == BotIoRequest::Forward && !forwardAllowed(job)) {
        finishRadio(job, "Forward grant revoked; remote outcome may be unknown");
      } else if (!meshIoCurrent(job)) {
        finishRadio(job, "Mesh grant revoked; admitted TX may already have occurred");
      } else if (int32_t(millis() - job.deadline) >= (job.findPathWaiting || job.repeaterCommandWaiting ? 1 : 0)) {
        if (job.io.kind == BotIoRequest::FindBestPath && !job.findPathWaiting) {
          if (job.io.revision == 0 || job.io.revision == 4) {
            job.io.revision = 3; job.deadline = job.best.until;
          } else if (job.io.revision == 2 && job.result.transmitted) {
            bestPathProbeDone(job);
          } else if (int32_t(millis() - job.best.until) >= 0) {
            finishBestPath(job);
          } else {
            finishRadio(job, "Route probe TX deadline; comparison stopped with learned route retained");
          }
          continue;
        }
        if (job.io.kind == BotIoRequest::RepeaterCommand) {
          if (job.repeaterCommandRepair) { finishFindPath(job, false); continue; }
          if (job.result.transmitted && job.io.repeaterRead && !job.repeaterCommandRepaired) {
            repairRepeaterCommand(job); continue;
          }
          finishRadio(job, job.repeaterCommandWaiting ? "Repeater CLI admission timed out; no command sent" :
                      job.io.repeaterRead ? "Repeater CLI query timed out; no further retry" :
                      "Repeater CLI timed out; command may have applied; not retried"); continue;
        }
        if (job.io.kind == BotIoRequest::FindPath && (job.result.transmitted || job.io.revision == 2)) {
          finishFindPath(job, false); continue;
        }
        if (repeaterIo(job)) {
          failRepeater(job, BotRepeaterError::Timeout, "Repeater response timed out; no automatic request retry");
          continue;
        }
        if (job.findPathWaiting) {
          finishRadio(job, "Route command waited 30 seconds for probe admission; no probe sent"); continue;
        }
        finishRadio(job, job.io.kind == BotIoRequest::Send || job.io.kind == BotIoRequest::Forward ||
                    job.io.kind == BotIoRequest::Advert ||
                    (job.io.kind == BotIoRequest::Trace && !job.result.transmitted) ?
                    "Native TX deadline; outcome unknown" :
                    job.io.kind == BotIoRequest::Trace ? "Native TRACE timed out" : "Native packet wait timed out");
#if MESHCORE_MAST_ADMIN && !defined(NRF52_PLATFORM)
      } else if (job.io.kind == BotIoRequest::Admin) {
        auto *admin = MastAdmin::service();
        // Wait within this invocation's original deadline. A completed save
        // belongs to its caller until consumed, even across dispatch passes.
        if (admin && !job.replayTicket && ownerKey(job.event)) {
          if (admin->savingTimestamp()) continue;
          job.replayTicket = admin->startTimestamp(job.event.sender, job.event.timestamp);
        }
        bool accepted = false;
        if (admin && !admin->pollTimestamp(job.replayTicket, accepted)) continue;
        if (!accepted || !ownerKey(job.event) ||
            admin->lastTimestamp(job.event.sender) != job.event.timestamp) {
          finishRadio(job, "Owner command replay/old timestamp or durable replay storage unavailable");
          continue;
        }
        MastAdmin::Reply reply;
        admin->execute(job.io.value, reply, job.job);
        strcpy(job.result.value, reply.text);
        job.adminTicket = reply.ticket;
        finishRadio(job);
#endif
      } else if (job.waitingForCooldown) {
        if (!savingCooldown()) startRepeater(job);
      } else if (job.repeaterCommandWaiting) {
        startRepeaterCommand(job);
      } else if (job.findPathWaiting) {
        const auto flags = policy.flags(job.event, "action_trace");
        if (!(flags & (job.event.targeted ? BotRadioPolicy::AddressedExecute : BotRadioPolicy::BareExecute)))
          finishRadio(job, "Route command permission revoked while waiting");
        else startFindPath(job);
      } else if (job.io.kind == BotIoRequest::FindBestPath && job.io.revision == 3 && !job.outbound) {
        startBestPathProbe(job);
      } else if (job.io.kind == BotIoRequest::Advert && !job.outbound &&
                 !owner.radio_.hasPendingWork() && owner.radio_.queuedReady()) {
        auto *packet = makeAdvert(false, principal(job.event));
        if (!packet) finishRadio(job, "Bot advert unavailable; inspect native rate/airtime status");
        else {
          job.outbound = packet;
          routing.flood(*this, packet, routing.defaultScope(), policy.pathWidth);
        }
      } else if (job.io.kind == BotIoRequest::Wait) {
        if (job.io.waitKind == BotIoRequest::TraceWait) {
          if (job.traceReady && job.traceTransmitted) completeTrace(job);
        } else if (job.io.waitAck) {
          if (job.acked) {
            job.result.acknowledged = true;
            job.result.queued = job.lastQueued; job.result.transmitted = job.lastTransmitted;
            job.result.radioJob = job.lastRadioJob;
            finishRadio(job);
          }
        } else for (unsigned i = 0; i < job.rxCount; ++i) {
          const auto &copy = job.received[i];
          const bool matches = (job.io.waitKind == BotIoRequest::ChannelWait ? copy.info.channel :
                                copy.info.authenticated && !memcmp(copy.info.sender, job.io.principal, 32)) &&
              (job.io.exact ? !strcmp(copy.text, job.io.key) :
                                !strncmp(copy.text, job.io.key, strlen(job.io.key))) &&
              (!job.io.pathWidth || (copy.info.path.valid() && copy.info.path.width == job.io.pathWidth)) &&
              (!job.io.routeType || (job.io.routeType == 1 ?
                (copy.info.routeType == ROUTE_TYPE_FLOOD || copy.info.routeType == ROUTE_TYPE_TRANSPORT_FLOOD) :
                (copy.info.routeType == ROUTE_TYPE_DIRECT || copy.info.routeType == ROUTE_TYPE_TRANSPORT_DIRECT)));
          if (matches) {
            job.offered = copy;
            job.offered.info.forwardable = copy.info.forwardable && forwardAllowed(job) &&
                                          !memcmp(copy.info.sender, job.event.sender, 32) &&
                                          uint32_t(millis() - copy.at) < 30000;
            job.result.packet = job.offered.info;
            strcpy(job.result.value, copy.text);
            for (unsigned j = i + 1; j < job.rxCount; ++j) job.received[j - 1] = job.received[j];
            --job.rxCount;
            job.result.truncated = job.overflow; job.overflow = false;
            finishRadio(job); break;
          }
        }
        if (job.ioPending && (job.io.waitKind == BotIoRequest::TextWait || job.io.waitKind == BotIoRequest::ChannelWait) && job.overflow) {
          job.result.truncated = true;
          finishRadio(job, "Native packet wait truncated; matching packet may have been dropped");
        }
      }
    }
  }
  bool collecting() const {
    for (const auto &invocation : invocations) if (invocation.collecting || invocation.deferred) return true;
    return false;
  }
  void observe(Invocation &invocation, const BotPath &path) {
    auto &pending = invocation.event;
    if (!path.valid()) {
      pending.truncated = true;
      ++stats.observationsDropped;
      return;
    }
    for (unsigned i = 0; i < pending.observationCount; ++i)
      if (samePath(path, pending.observations[i])) return;
    if (pending.observationCount == BotObservationLimit) {
      pending.truncated = true;
      ++stats.observationsDropped;
      return;
    }
    pending.observations[pending.observationCount++] = path;
  }
  uint32_t reservedAirtime(uint32_t now) const {
    uint32_t used = 0;
    for (const auto &c : credit)
      if (c.used && uint32_t(now - c.at) < 60000) used += c.airtime;
    if (noticeCredit.used && uint32_t(now - noticeCredit.at) < 60000)
      used += noticeCredit.airtime;
    return used;
  }
  bool capacity(uint32_t estimate, bool charge, bool notice = false,
                const mesh::Packet *packet = nullptr, const uint8_t *key = nullptr) {
    capacityError = "Bot configured TX airtime budget exceeded";
    capacityTransient = false;
    const uint32_t now = millis(), used = reservedAirtime(now);
    Credit *slot = nullptr;
    for (auto &c : credit) {
      const bool current = c.used && uint32_t(now - c.at) < 60000;
      if (current && now / 1000 == c.at / 1000) { slot = &c; break; }
      if (!current && !slot) slot = &c;
    }
    if (notice) slot = !noticeCredit.used || uint32_t(now - noticeCredit.at) >= 60000 ?
        &noticeCredit : nullptr;
    if (!slot || estimate > policy.airtimeMs || used > policy.airtimeMs - estimate) {
      capacityTransient = estimate <= policy.airtimeMs;
      return false;
    }
    if (charge && packet) {
      static const uint8_t service[32]{};
      const auto decision = adaptive.reserve(now, key ? key : service, packet, estimate, sampleAdmission());
      if (decision != AdaptiveAdmission::Allowed) {
        capacityError = AdaptiveAdmission::name(decision);
        lastAdmission = capacityError; admissionAt = now; admissionWait = 0;
        capacityTransient = true;
        return false;
      }
    }
    if (charge) {
      if (!notice && slot->used && uint32_t(now - slot->at) < 60000 &&
          now / 1000 == slot->at / 1000) {
        slot->airtime += estimate;
        slot->at = now;
      } else {
        *slot = {now, estimate, true};
      }
    }
    return true;
  }
  uint32_t creditWait(uint32_t now) const {
    uint32_t wait = 60000;
    for (const auto &entry : credit)
      if (entry.used && uint32_t(now - entry.at) < 60000)
        wait = std::min(wait, 60000 - uint32_t(now - entry.at));
    return wait;
  }
  void rejectAdmission(const BotEvent &event, mesh::Packet *request, Contact *sender,
                       const uint8_t *secret, const char *gate, uint32_t wait) {
    const uint32_t now = millis();
    ++stats.rejected;
    lastAdmission = gate; admissionAt = now; admissionWait = wait;
    const bool loadGate = !strncmp(gate, "adaptive ", 9);
    if (loadGate) owner.diagnostic("Bot command not run: %s; inspect bot adaptive; no automatic retry\n", gate);
    else owner.diagnostic("On-chip command admission: %s; retry in %u ms\n", gate, wait);
    if (!(policy.flags(event, event.name) &
          (event.targeted ? BotRadioPolicy::AddressedReply : BotRadioPolicy::BareReply))) {
      ++stats.noticesSuppressed; return;
    }
    if ((noticeSent && uint32_t(now - noticeAt) < 60000) || !owner.radio_.queuedReady()) {
      ++stats.noticesSuppressed; return;
    }
    char text[96];
    if (loadGate) snprintf(text, sizeof(text), "Not run: %s; inspect bot adaptive. No automatic retry.", gate);
    else snprintf(text, sizeof(text), "Not run: %s; retry in %us. Notices max 1/min.",
                  gate, unsigned((wait + 999) / 1000));
    PeerRoute route;
    mesh::Packet *response = nullptr;
    if (sender) {
      route = sender->route;
      response = privateReply(text, sender->id.pub_key, secret);
    } else {
      route.scoped = routing.scope(request);
      const int context = policy.context(event);
      if (context > 0) response = channelReply(text, channels[context - 1]);
    }
    if (!response) { ++stats.noticesSuppressed; return; }
    if (!capacity(replyAirtime(response, route), true, true)) {
      releasePacket(response); ++stats.noticesSuppressed; return;
    }
    noticeSent = true; noticeAt = now;
    rememberOutbound(response);
    routeReply(response, event, route);
    ++stats.notices;
  }
  bool acknowledge(mesh::Packet *request, Contact &sender, const uint8_t *secret,
                   const uint8_t *data, size_t textSize, size_t size) {
    uint8_t ack[6]{};
#ifdef MESH_PACKET_ENGINE_API
    data = originalReceivedPlaintext(data, size);
    textSize = mesh::plaintextTextLength(data, size);
#endif
    mesh::Utils::sha256(ack, 4, data, textSize + 5, sender.id.pub_key, 32);
    if (sender.ackSent && uint32_t(millis() - sender.ackAt) < 1000 &&
        !memcmp(sender.ackHash, ack, sizeof(sender.ackHash))) return true;
    if (textSize + 6 < size) ack[4] = data[textSize + 6];
    getRNG()->random(ack + 5, 1);
    auto *packet = mesh::chooseReplyRoute(request->isRouteFlood(), false,
                                         sender.route.length != 0xff) == mesh::REPLY_ROUTE_PATH_RETURN
        ? createPathReturn(sender.id, secret, request->path, request->path_len,
                           PAYLOAD_TYPE_ACK, ack, sizeof(ack))
        : createAck(ack, sizeof(ack));
    if (!packet) { reject("Bot native ACK packet unavailable"); return false; }
    const unsigned path = !request->isRouteFlood() && sender.route.length != 0xff
        ? (sender.route.length & 63u) * ((sender.route.length >> 6) + 1u) : 0;
    if (!capacity(owner.radio_.getEstAirtimeFor(2 + packet->payload_len + path +
                                              (sender.route.scoped ? 4 : 0)), true)) {
      releasePacket(packet); reject("Bot ACK airtime budget exceeded"); return false;
    }
    if (request->isRouteFlood())
      routing.flood(*this, packet, sender.route.scoped, request->getPathHashSize());
    else routing.send(*this, packet, sender.route, policy.pathWidth);
    sender.ackSent = true;
    sender.ackAt = millis();
    memcpy(sender.ackHash, ack, sizeof(sender.ackHash));
    return true;
  }
  void nativeRequest(mesh::Packet *request, Contact &sender, const uint8_t *secret,
                     const uint8_t *data, size_t size) {
    if (request->_localReflection || sender.id.matches(self_id.pub_key)) return;
    // sendRequest(type) and companion path discovery both encrypt 13 bytes,
    // zero padded to one AES block. Short binary telemetry forms also pad here.
    if (size != 16 || data[6] || data[7] || data[8] || data[13] || data[14] || data[15]) {
      ++stats.malformed; owner.fault("Bot native request has invalid length/reserved bytes"); return;
    }
    const auto now = millis();
    // Normal permission/readiness/contention denials must preserve actual
    // fault diagnostics and must not turn repeated app requests into log spam.
    if (data[4] != NativeTelemetryRequest || !discovery ||
        !(uint8_t(~data[5]) & TELEM_PERM_BASE) || !initialized ||
        administratorBlocked || !owner.radio_.queuedReady() ||
        (discoverySent && uint32_t(now - discoveryAt) < 1000)) {
      ++stats.rejected; return;
    }
    uint8_t body[12]{};
    memcpy(body, data, 4);
    // The host has no board sensors. Retain zero padding even at an exact
    // PATH block boundary: the companion requires response extra_len > 4.
    uint8_t length = 5;
#if defined(ARDUINO_ARCH_ESP32) || defined(ONCHIP_BOT_RUNTIME_TEST) || defined(NRF52_PLATFORM)
    CayenneLPP telemetry(sizeof(body) - 4);
    if (!telemetry.getBuffer()) { reject("Bot base telemetry allocation failed"); return; }
    const auto battery = board.getBattMilliVolts();
    if (battery) telemetry.addVoltage(TELEM_CHANNEL_SELF, battery / 1000.0f);
    const float temperature = board.getMCUTemperature();
    if (std::isfinite(temperature)) telemetry.addTemperature(TELEM_CHANNEL_SELF, temperature);
    if (telemetry.getError() != LPP_ERROR_OK) { reject("Bot base telemetry exceeds reply capacity"); return; }
    length = 4 + telemetry.getSize();
    memcpy(body + 4, telemetry.getBuffer(), telemetry.getSize());
#endif
    const bool pathReturn = mesh::chooseReplyRoute(request->isRouteFlood(), false,
        sender.route.length != 0xff) == mesh::REPLY_ROUTE_PATH_RETURN;
    auto *response = pathReturn
        ? createPathReturn(sender.id, secret, request->path, request->path_len,
                           PAYLOAD_TYPE_RESPONSE, body, length)
        : createDatagram(PAYLOAD_TYPE_RESPONSE, sender.id, secret, body, length);
    if (!response) { ++stats.rejected; return; }
    PeerRoute route = sender.route;
    route.scoped = routing.scope(request);
    if (pathReturn) route.length = 0xff;
    if (!capacity(replyAirtime(response, route), true)) {
      releasePacket(response); ++stats.rejected; return;
    }
    sender.route.scoped = route.scoped;
    heardContact(sender);
    discoverySent = true; discoveryAt = now;
    if (pathReturn)
      routing.flood(*this, response, route.scoped, request->getPathHashSize(), 300);
    else routing.send(*this, response, route, policy.pathWidth, 300);
    ++stats.replies;
  }
  void onPeerDataRecv(mesh::Packet *packet, uint8_t type, int index,
                      const uint8_t *secret, uint8_t *data, size_t size) override {
    if (type == PAYLOAD_TYPE_TXT_MSG && size >= 6 && (data[4] >> 2) == TXT_TYPE_CLI_DATA) {
      repeaterCommandResponse(packet, contacts[matches[index]], data, size); return;
    }
    if (type == PAYLOAD_TYPE_RESPONSE) {
      if (!findPathResponse(packet, contacts[matches[index]], data, size))
        repeaterResponse(packet, contacts[matches[index]], data, size);
      return;
    }
    if (type == PAYLOAD_TYPE_REQ) {
      nativeRequest(packet, contacts[matches[index]], secret, data, size);
      return;
    }
    if (type != PAYLOAD_TYPE_TXT_MSG || size < 6 || (data[4] >> 2) != 0) {
      ++stats.malformed; return;
    }
    const auto *end = static_cast<const uint8_t *>(memchr(data + 5, 0, size - 5));
    const size_t length = end ? size_t(end - data - 5) : size - 5;
    auto &sender = contacts[matches[index]];
    sender.route.scoped = routing.scope(packet);
    if (!packet->_localReflection && !sender.id.matches(self_id.pub_key))
      acknowledge(packet, sender, secret, data, length, size);
    if (!length) return;
    if (length > BotReplyLimit) {
      ++stats.malformed; return;
    }
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
    ownerMessage(sender, packet, data, length);
#endif
    if (data[5] != '!') {
      if (packet->_localReflection || sender.id.matches(self_id.pub_key)) return;
      for (size_t i = 0; i < length; ++i)
        if (data[5 + i] < 32 || data[5 + i] > 126) {
          ++stats.malformed; return;
        }
      uint8_t hash[16];
      uint32_t timestamp;
      memcpy(&timestamp, data, 4);
      uint8_t canonical[4 + BotReplyLimit];
      memcpy(canonical, data, 4); memcpy(canonical + 4, data + 5, length);
      mesh::Utils::sha256(hash, sizeof(hash), canonical, length + 4, sender.id.pub_key, 32);
      BotEvent event;
      event.authenticated = true; event.timestamp = timestamp;
      memcpy(event.sender, sender.id.pub_key, 32); memcpy(event.request, hash, sizeof(hash));
      messageEvent(packet, event, reinterpret_cast<const char *>(data + 5), length);
      bool ack = false;
      for (auto &job : invocations) if (job.used && job.event.authenticated && !job.event.local &&
                                      !job.event.channel[0] &&
                                      ((!memcmp(job.event.sender, sender.id.pub_key, 32) && timestamp >= job.event.timestamp) ||
                                       (job.event.meshGrant == meshGrant && meshPolicy.allows(sender.id.pub_key) &&
                                        !memcmp(job.dmTarget, sender.id.pub_key, 32)))) {
        bool duplicate = false;
        for (unsigned i = 0; i < job.hashCount; ++i)
          duplicate = duplicate || !memcmp(job.hashes[i], hash, sizeof(hash));
        if (!duplicate) {
          if (job.hashCount == BotReceiveDedupLimit) { job.overflow = true; continue; }
          memcpy(job.hashes[job.hashCount++], hash, sizeof(hash));
          if (job.rxCount == BotReceiveLimit || job.nextPacket == UINT32_MAX) job.overflow = true;
          else {
#ifdef MESH_PACKET_ENGINE_API
            job.event.engineOrigin = job.event.engineOrigin || packet->_engineOrigin;
            job.event.reflectionOrigin = job.event.reflectionOrigin || packet->_reflectionOrigin;
#endif
            auto &copy = job.received[job.rxCount++];
            copy = {};
            memcpy(copy.text, data + 5, length); copy.text[length] = 0;
            memcpy(copy.digest, hash, sizeof(hash));
            copy.at = millis(); copy.info.id = ++job.nextPacket;
            copy.info.timestamp = timestamp; copy.info.authenticated = true;
            memcpy(copy.info.sender, sender.id.pub_key, 32);
            copy.info.routeType = packet->getRouteType();
            copy.info.forwardable = strncmp(copy.text, "Fwd ", 4) != 0;
            if (packet->isRouteFlood()) {
              copy.info.path.known = true;
              copy.info.path.width = packet->getPathHashSize();
              copy.info.path.count = packet->getPathHashCount();
              memcpy(copy.info.path.bytes, packet->path, copy.info.path.size());
              for (unsigned i = 0; i < copy.info.path.count; ++i)
                if (!memcmp(packet->path + i * copy.info.path.width, self_id.pub_key, copy.info.path.width))
                  copy.info.forwardable = false;
            }
            const auto *signal = packets.reception(packet);
            copy.info.signal = signal && std::isfinite(signal->rssi) && std::isfinite(signal->snr) &&
                               signal->rssi >= -150 && signal->rssi <= 0 && signal->snr >= -32 && signal->snr <= 32;
            if (copy.info.signal) { copy.info.rssi = signal->rssi; copy.info.snr = signal->snr; }
          }
        }
        if (uint32_t(millis() - job.rxAckAt) >= 1000) { job.rxAckAt = millis(); ack = true; }
      }
#ifdef NRF52_PLATFORM
      // The secured BLE carrier copies this DM but does not ACK it separately.
      ack = true;
#endif
      if (ack) acknowledge(packet, sender, secret, data, length, size);
      return;
    }
    BotEvent event{};
    event.local = packet->_localReflection;
    memcpy(event.sender, sender.id.pub_key, 32);
    memcpy(&event.timestamp, data, 4);
    // Retry flags and encrypted block padding are deliberately excluded.
    uint8_t canonical[4 + BotTextLimit]{};
    if (length > sizeof(canonical) - 4) {
      ++stats.malformed; return;
    }
    memcpy(canonical, data, 4); memcpy(canonical + 4, data + 5, length);
    mesh::Utils::sha256(event.request, sizeof(event.request), canonical, length + 4,
                        sender.id.pub_key, 32);
    event.authenticated = true;
    receiveCommand(packet, event, reinterpret_cast<const char *>(data + 5), length,
                   &sender, secret, data, size);
    messageEvent(packet, event, reinterpret_cast<const char *>(data + 5), length);
  }
  void onGroupDataRecv(mesh::Packet *packet, uint8_t type, const mesh::GroupChannel &matched,
                       uint8_t *data, size_t size) override {
    unsigned membership = BotRadioPolicy::ChannelLimit;
    for (unsigned i = 0; i < BotRadioPolicy::ChannelLimit; ++i)
      if (policy.membership(i).name[0] &&
          !memcmp(matched.secret, channels[i].secret, sizeof(matched.secret))) {
        membership = i; break;
      }
    if (type != PAYLOAD_TYPE_GRP_TXT || size < 6 || (data[4] >> 2) != 0 ||
        membership == BotRadioPolicy::ChannelLimit) {
      ++stats.malformed; return;
    }
    const auto *end = static_cast<const uint8_t *>(memchr(data + 5, 0, size - 5));
    const size_t length = end ? size_t(end - data - 5) : size - 5;
    const auto *colon = static_cast<const uint8_t *>(memchr(data + 5, ':', length));
    if (!colon || colon == data + 5 || size_t(colon - data - 5) > 31 ||
        size_t(colon - data - 5) + 2 >= length || colon[1] != ' ') {
      ++stats.malformed; return;
    }
    const size_t nicknameSize = size_t(colon - data - 5);
    for (size_t i = 0; i < nicknameSize; ++i)
      if (data[5 + i] < 32 || data[5 + i] == 127) {
        ++stats.malformed; return;
      }
    BotEvent event{};
    event.local = packet->_localReflection;
    memcpy(event.nickname, data + 5, nicknameSize);
    strcpy(event.channel, policy.membership(membership).name);
    static const uint8_t domain[] = "meshcore-bot-channel-v1";
    mesh::Utils::sha256(event.channelId, sizeof(event.channelId), domain, sizeof(domain) - 1,
                        matched.secret, sizeof(matched.secret));
    event.channelVerified = true;
    event.replyLimit = BotReplyLimit - strlen(meshPolicy.name) - 2;
    memcpy(&event.timestamp, data, 4);
    uint8_t canonical[MAX_PACKET_PAYLOAD]{};
    memcpy(canonical, data, 4); memcpy(canonical + 4, data + 5, length);
    mesh::Utils::sha256(event.request, sizeof(event.request), canonical, length + 4,
                        matched.secret, sizeof(matched.secret));
    const char *message = reinterpret_cast<const char *>(colon + 2);
    const size_t messageSize = length - nicknameSize - 2;
    if (!event.local && messageSize >= ReadMarkerSize && !strncmp(message, "[q:", 3) &&
        message[ReadMarkerSize - 2] == ']' && message[ReadMarkerSize - 1] == ' ') {
      for (auto &job : invocations) if (job.used && job.deferred) {
        char marker[ReadMarkerSize + 1]; readMarker(marker, job.event.request);
        if (!memcmp(marker, message, ReadMarkerSize) && !memcmp(job.event.channelId, event.channelId, 32)) {
          ++stats.readSuppressed;
          audit(job.event, job.job, "cancelled", "another-bot-replied");
          wipe(&job, sizeof(job));
        }
      }
    }
    if (colon[2] == '!' && !event.local)
      receiveCommand(packet, event, reinterpret_cast<const char *>(colon + 2),
                     length - nicknameSize - 2, nullptr, nullptr, nullptr, 0, &matched);
    else if (!event.local && meshPolicy.channelWait && messageSize <= BotReplyLimit) {
      bool printable = true;
      for (size_t i = 0; i < messageSize; ++i) printable = printable && message[i] >= 32 && message[i] <= 126;
      if (!printable) { ++stats.malformed; return; }
      for (auto &job : invocations) if (job.used && !job.cancelled && job.event.channelVerified &&
                                       job.event.meshGrant == meshGrant && job.event.channelWait &&
                                       !memcmp(job.event.channelId, event.channelId, 32)) {
        bool duplicate = false;
        for (unsigned i = 0; i < job.hashCount; ++i)
          duplicate = duplicate || !memcmp(job.hashes[i], event.request, 16);
        if (duplicate) continue;
        if (job.hashCount == BotReceiveDedupLimit) { job.overflow = true; continue; }
        memcpy(job.hashes[job.hashCount++], event.request, 16);
        if (job.rxCount == BotReceiveLimit || job.nextPacket == UINT32_MAX) { job.overflow = true; continue; }
#ifdef MESH_PACKET_ENGINE_API
        job.event.engineOrigin = job.event.engineOrigin || packet->_engineOrigin;
        job.event.reflectionOrigin = job.event.reflectionOrigin || packet->_reflectionOrigin;
#endif
        auto &copy = job.received[job.rxCount++];
        copy = {}; memcpy(copy.text, message, messageSize);
        copy.at = millis(); copy.info.id = ++job.nextPacket;
        copy.info.timestamp = event.timestamp; copy.info.channel = true;
        strcpy(copy.info.nickname, event.nickname);
        copy.info.routeType = packet->getRouteType();
        if (packet->isRouteFlood()) {
          copy.info.path.known = true; copy.info.path.width = packet->getPathHashSize();
          copy.info.path.count = packet->getPathHashCount();
          memcpy(copy.info.path.bytes, packet->path, copy.info.path.size());
        }
        const auto *signal = packets.reception(packet);
        copy.info.signal = signal && std::isfinite(signal->rssi) && std::isfinite(signal->snr);
        if (copy.info.signal) { copy.info.rssi = signal->rssi; copy.info.snr = signal->snr; }
      }
    }
    messageEvent(packet, event, reinterpret_cast<const char *>(colon + 2), length - nicknameSize - 2);
  }
  void receiveCommand(mesh::Packet *packet, BotEvent &event, const char *text, size_t length,
                      Contact *sender, const uint8_t *secret, const uint8_t *data, size_t size,
                      const mesh::GroupChannel *matched = nullptr) {
    const size_t originalLength = length;
    char targeted[BotTextLimit + 1]{};
    if (packet->isRouteFlood()) {
      event.path.known = true;
      event.path.width = packet->getPathHashSize();
      event.path.count = packet->getPathHashCount();
      memcpy(event.path.bytes, packet->path, event.path.size());
    }
    const uint32_t now = millis();
    for (auto &invocation : invocations)
      if (invocation.collecting &&
          uint32_t(now - invocation.collectionStart) < invocation.event.windowMs &&
          !memcmp(event.request, invocation.event.request, sizeof(event.request)) && !event.local)
        observe(invocation, event.path);
    Seen *slot = nullptr;
    for (auto &entry : seen) {
      if (entry.used && uint32_t(now - entry.at) < 120000) {
        if (!memcmp(entry.request, event.request, sizeof(event.request))) {
          if (sender && uint32_t(now - entry.ackAt) >= 1000 &&
              acknowledge(packet, *sender, secret, data, originalLength, size)) entry.ackAt = now;
          ++stats.duplicates; return;
        }
      } else if (!slot) slot = &entry;
    }
    if (!slot) { reject("Bot dedup capacity exhausted"); return; }
    const auto syntaxError = [&](const char *message) {
      audit(event, 0, "rejected", "syntax");
      ++stats.malformed; ++stats.rejected;
      if (!sender || event.local || sender->id.matches(self_id.pub_key)) return;
      if (!(policy.flags(event, event.name) &
            (event.targeted ? BotRadioPolicy::AddressedReply : BotRadioPolicy::BareReply))) return;
      *slot = {};
      slot->used = true; slot->at = now; slot->ackAt = now;
      memcpy(slot->request, event.request, sizeof(event.request));
      char reply[BotReplyLimit + 1];
      snprintf(reply, sizeof(reply), "Error: %s", message);
      auto *response = privateReply(reply, sender->id.pub_key, secret);
      if (!response) { reject("Bot command error reply packet unavailable"); return; }
      if (!capacity(replyAirtime(response, sender->route), true, false, response, event.sender)) {
        releasePacket(response); reject(capacityError); return;
      }
      rememberOutbound(response);
      routeReply(response, event, sender->route);
      ++stats.replies;
    };
    if (length > 2 && text[1] == '@') {
      size_t end = 2;
      while (end < length && text[end] != ' ') ++end;
      const size_t digits = end - 2;
      if (end == length || !digits) {
        syntaxError("Use !@ALIAS COMMAND, !@BOTKEY8 COMMAND or !@FULLKEY COMMAND"); return;
      }
      char key[65];
      for (unsigned i = 0; i < 32; ++i) snprintf(key + 2 * i, 3, "%02x", self_id.pub_key[i]);
      bool matches = targetAliases.matches(text + 2, digits);
      if (!matches && (digits == 8 || digits == 64)) {
        matches = true;
        for (size_t i = 0; i < digits; ++i) {
          char c = text[i + 2];
          if (c >= 'A' && c <= 'F') c += 'a' - 'A';
          if (c != key[i]) { matches = false; break; }
        }
      }
      if (!matches) {
        if (sender) syntaxError("Target does not match this bot; use !help");
        return;
      }
      while (end < length && text[end] == ' ') ++end;
      if (length - end + 1 > BotTextLimit) {
        syntaxError("Targeted command exceeds native capacity"); return;
      }
      targeted[0] = '!'; memcpy(targeted + 1, text + end, length - end);
      length = length - end + 1; text = targeted; event.targeted = true;
    }
    char error[128]{};
    if (!parseBotCommand(text, length, event,
                         error, sizeof(error))) {
      syntaxError(error); return;
    }
    policy.bindStorage(event);
    if (!(event.policyFlags & (event.targeted ? BotRadioPolicy::AddressedExecute :
                                             BotRadioPolicy::BareExecute))) {
      audit(event, 0, "rejected", "policy");
      ++stats.rejected; return;
    }
    if (event.channel[0] && !event.targeted && !botReadOnlyQuery(event.name) &&
        strcmp(event.name, "trace") && strcmp(event.name, "find-path")) {
      audit(event, 0, "rejected", "target-required");
      rejectAdmission(event, packet, sender, secret, "target required: !@ALIAS COMMAND or !@BOTKEY8 COMMAND", 0); return;
    }
    const bool readQuery = event.channel[0] && !event.targeted && botReadOnlyQuery(event.name);
    if (readQuery) event.replyLimit -= ReadMarkerSize;
    if (owner.worker_.admissionError(event)) {
      // The dashboard already reports the source fault while the runtime is blocked;
      // a bot fault here would outlast the recovery.
      audit(event, 0, "rejected", "source-admission");
      ++stats.rejected;
      return;
    }
    if (administratorBlocked && !botReservedCommand(event.name)) {
      audit(event, 0, "rejected", "source-unavailable");
      ++stats.rejected; return;
    }
    Invocation *invocation = nullptr;
    for (auto &candidate : invocations) {
      if (!candidate.used && !invocation) invocation = &candidate;
    }
    if (nextJob == UINT32_MAX) {
      audit(event, 0, "rejected", "job-capacity");
      reject("Bot job identifiers exhausted"); return;
    }
    if (!initialized || !invocation || !canInvoke(event) || sourceResultReady) {
      audit(event, 0, "rejected", "busy");
      ++stats.busy;
      rejectAdmission(event, packet, sender, secret, "busy", 5000); return;
    }
    if (!capacity(0, false)) {
      audit(event, 0, "rejected", "airtime");
      ++stats.airtimeLimited;
      rejectAdmission(event, packet, sender, secret, "airtime budget", creditWait(now)); return;
    }
    const auto decision = admitWork(event);
    if (decision != AdaptiveAdmission::Allowed) {
      audit(event, 0, "rejected", AdaptiveAdmission::name(decision));
      rejectAdmission(event, packet, sender, secret, AdaptiveAdmission::name(decision), 0);
      return;
    }
    *slot = {};
    slot->used = true; slot->at = now; slot->ackAt = now;
    memcpy(slot->request, event.request, sizeof(event.request));
    if (sender) heardContact(*sender);
    event.routeType = packet->getRouteType();
#ifdef MESH_PACKET_ENGINE_API
    event.engineOrigin = packet->_engineOrigin;
    event.reflectionOrigin = packet->_reflectionOrigin;
#endif
    const auto *received = packets.reception(packet);
    if (!event.local && !received) owner.fault("Bot packet receive signal unavailable");
    event.rssi = received ? received->rssi : 0;
    event.snr = received ? received->snr : 0;
    event.signal = !event.local && received &&
                   std::isfinite(event.rssi) && std::isfinite(event.snr);
    if (!event.signal) event.rssi = event.snr = 0;
    const auto configuration = owner.radio_.configuration();
    event.frequency = configuration.freq_hz; event.bandwidth = configuration.bw_hz;
    event.sf = configuration.sf; event.cr = configuration.cr;
    owner.nodeSnapshot(event.node);
    mesh::QueuedRadioStats queue;
    if (owner.radio_.getQueuedRadioStats(queue)) {
      auto &a = event.air;
      a.available = true;
      a.generation = queue.generation; a.configurationGeneration = queue.configuration_generation;
      a.capturedMs = queue.captured_ms; a.queued = owner.radio_.queuedCount();
      a.aggregateQueued = queue.aggregate_queued; a.transmitting = queue.aggregate_transmitting;
      a.creditMs = queue.source_credit_ms; a.aggregateCreditMs = queue.aggregate_credit_ms;
      a.rfMs = queue.source_rf_ms; a.aggregateRfMs = queue.aggregate_rf_ms;
      a.successes = queue.source_successes; a.failures = queue.source_failures;
      a.aggregateSuccesses = queue.aggregate_successes; a.aggregateFailures = queue.aggregate_failures;
      a.reservedMs = reservedAirtime(now); a.limitMs = policy.airtimeMs;
      a.remainingMs = a.reservedMs < a.limitMs ? a.limitMs - a.reservedMs : 0;
    }
    event.sharedState = (event.authenticated || event.channelVerified) && sharedState;
    event.homeAccess = event.authenticated && homeAccess && botHttpsConfigured() &&
                       (!botHttpsConfig().valid() || botHttpsProbeReady());
    event.forwardGrant = forwardGrant;
    event.forwardAccess = event.authenticated && !event.local && forwarding.enabled() &&
                          !memcmp(event.sender, forwarding.from, 32);
    event.owner = ownerKey(event);
    event.meshGrant = meshGrant; event.channelWait = meshPolicy.channelWait;
    memcpy(event.destinations, meshPolicy.destinations, sizeof(event.destinations));
    // Ordinary width-three paths cannot be reinterpreted as TRACE width-four.
    if (!event.routeExplicit && !event.local && event.path.valid() &&
        event.path.count && event.path.width <= 2) {
      event.routeWidth = event.path.width;
      event.routeSize = event.path.size();
      for (unsigned i = 0; i < event.path.count; ++i)
        memcpy(event.route + i * event.path.width,
               event.path.bytes + (event.path.count - 1 - i) * event.path.width,
               event.path.width);
    }
    *invocation = {};
    invocation->used = true; invocation->job = ++nextJob;
    invocation->event = event;
    audit(event, invocation->job, "accepted", "queued");
    if (sender) { invocation->route = sender->route; memcpy(invocation->secret, secret, 32); }
    else {
      invocation->route.scoped = routing.scope(packet);
      if (!matched) {
        audit(event, invocation->job, "rejected", "reply-channel");
        wipe(invocation, sizeof(*invocation)); reject("Native reply channel unavailable"); return;
      }
      invocation->groupChannel = *matched;
    }
    if (readQuery) {
      uint16_t random = 0;
      getRNG()->random(reinterpret_cast<uint8_t *>(&random), sizeof(random));
      invocation->deferred = true; invocation->notBefore = now + event.windowMs + 250 + random % 1001;
      ++stats.readJittered;
    }
    if (event.windowMs) {
      invocation->collectionStart = now;
      invocation->collecting = true;
      if (!event.local) observe(*invocation, event.path);
    } else if (!invocation->deferred) {
      if (!owner.worker_.invoke(event, invocation->job)) {
        audit(event, invocation->job, "rejected", "worker-admission");
        *slot = {}; wipe(invocation, sizeof(*invocation));
        reject("Bot worker admission failed"); return;
      }
      audit(event, invocation->job, "started", "running");
    }
    if (sender) acknowledge(packet, *sender, secret, data, originalLength, size);
  }
  mesh::Packet *channelReply(const char *reply, const Invocation &invocation) {
    if (!invocation.event.targeted && botReadOnlyQuery(invocation.event.name)) {
      char marked[BotReplyLimit + 1]; readMarker(marked, invocation.event.request);
      if (strlen(reply) + ReadMarkerSize > BotReplyLimit) return nullptr;
      strcpy(marked + ReadMarkerSize, reply);
      return channelReply(marked, invocation.groupChannel);
    }
    return channelReply(reply, invocation.groupChannel);
  }
  mesh::Packet *channelReply(const char *reply, const mesh::GroupChannel &groupChannel) {
    uint8_t text[5 + BotTextLimit]{};
    const size_t prefix = strlen(meshPolicy.name) + 2;
    const size_t length = strlen(reply);
    if (!length || length + prefix > BotTextLimit) return nullptr;
    uint32_t timestamp;
    if (!messageTimestamp(timestamp)) return nullptr;
    memcpy(text, &timestamp, 4);
    memcpy(text + 5, meshPolicy.name, prefix - 2);
    text[5 + prefix - 2] = ':'; text[5 + prefix - 1] = ' ';
    memcpy(text + 5 + prefix, reply, length);
    return createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, groupChannel,
                               text, 5 + prefix + length);
  }
  mesh::Packet *privateReply(const char *reply, const uint8_t recipient[32], const uint8_t secret[32]) {
    uint8_t text[5 + BotReplyLimit]{};
    uint32_t timestamp;
    if (!messageTimestamp(timestamp)) return nullptr;
    memcpy(text, &timestamp, 4);
    const size_t size = strlen(reply);
    if (!size || size > BotReplyLimit) return nullptr;
    memcpy(text + 5, reply, size);
    return createDatagram(PAYLOAD_TYPE_TXT_MSG, mesh::Identity(recipient), secret, text, 5 + size);
  }
  void routeReply(mesh::Packet *packet, const Invocation &invocation) {
    routeReply(packet, invocation.event, invocation.route);
  }
  void routeReply(mesh::Packet *packet, const BotEvent &event, const PeerRoute &route) {
    const uint8_t width = event.channel[0] ? policy.pathWidth :
        event.path.valid() ? event.path.width : policy.pathWidth;
    routing.send(*this, packet, route, width);
  }
  uint32_t replyAirtime(const mesh::Packet *packet, const PeerRoute &route, unsigned traceBytes = 0) {
    const unsigned path = route.length != 0xff ?
        (route.length & 63u) * ((route.length >> 6) + 1u) : 0;
    return owner.radio_.getEstAirtimeFor(
        2 + packet->payload_len + (traceBytes ? traceBytes : path) + (route.scoped ? 4 : 0));
  }
  uint32_t companionReplyWait(const mesh::Packet *packet, unsigned hops) const {
    const uint64_t estimate = 500 + (uint64_t(owner.radio_.getEstAirtimeFor(packet->getRawLength())) * 6 + 250) * (hops + 1);
    return uint32_t(std::clamp<uint64_t>(estimate * 5 / 4, 15000, 60000));
  }
  // Sends a command's reply. When only the airtime budget or admission is in the way, the reply waits
  // for it (up to DeferredReplyMs) instead of being dropped; retryReplies() finishes the job.
  bool actOrDefer(const BotAction &action, Invocation &invocation) {
    replyWaiting = false;
    const bool sent = act(action, invocation);
    if (!sent && replyWaiting) {
      const uint32_t now = millis();
      invocation.replyDeferred = true; invocation.replyAction = action;
      invocation.replyRetryAt = now + DeferredReplyRetryMs; invocation.replyUntil = now + DeferredReplyMs;
      invocation.ioPending = invocation.collecting = invocation.deferred = false;
      owner.diagnostic("Bot reply waiting for TX airtime budget: %s\n", capacityError);
    }
    return sent;
  }
  void retryReplies() {
    const uint32_t now = millis();
    for (auto &job : invocations) {
      if (!job.used || !job.replyDeferred || int32_t(now - job.replyRetryAt) < 0) continue;
      replyWaiting = false;
      if (act(job.replyAction, job)) { wipe(&job, sizeof(job)); continue; }
      if (replyWaiting && int32_t(now - job.replyUntil) < 0) { job.replyRetryAt = now + DeferredReplyRetryMs; continue; }
      if (replyWaiting) reject("Bot reply dropped: TX airtime budget stayed exhausted for 60 s");
      adminAcknowledged(job.adminTicket, false);
      wipe(&job, sizeof(job));
    }
  }
  bool act(const BotAction &action, Invocation &invocation) {
    const auto &pending = invocation.event;
#ifdef MESH_PACKET_ENGINE_API
    mesh::PacketOriginScope origin(packetOrigin(),
        {pending.engineOrigin, pending.reflectionOrigin});
#endif
    if (action.kind == BotAction::Reply &&
        (invocation.suppressReply || !(policy.flags(pending, pending.name) &
          (pending.targeted ? BotRadioPolicy::AddressedReply : BotRadioPolicy::BareReply)))) return true;
    if (action.kind == BotAction::Trace) {
      const auto flags = policy.flags(pending, "action_trace");
      if (!(flags & (pending.targeted ? BotRadioPolicy::AddressedReply : BotRadioPolicy::BareReply)))
        invocation.suppressReply = true;
      if (!(flags & (pending.targeted ? BotRadioPolicy::AddressedExecute : BotRadioPolicy::BareExecute))) {
        reject("Native command policy denies trace action"); return false;
      }
    }
    if (!owner.radio_.queuedReady()) {
      reject("Bot shared radio source unavailable/busy"); return false;
    }
    mesh::Packet *response = nullptr;
    unsigned traceBytes = 0;
    if (action.kind == BotAction::Reply) {
      if (strlen(action.text) > pending.replyLimit) {
        reject("Bot reply exceeds native context text capacity"); return false;
      }
      if (pending.channel[0]) response = channelReply(action.text, invocation);
      else response = privateReply(action.text, pending.sender, invocation.secret);
    } else if (action.kind == BotAction::Trace && pending.routeSize) {
      uint32_t tag, auth;
      getRNG()->random(reinterpret_cast<uint8_t *>(&tag), sizeof(tag));
      getRNG()->random(reinterpret_cast<uint8_t *>(&auth), sizeof(auth));
      const uint8_t flags = pending.routeWidth == 1 ? 0 : pending.routeWidth == 2 ? 1 :
                            pending.routeWidth == 4 ? 2 : 3;
      response = createTrace(tag, auth, flags);
      traceBytes = pending.routeSize;
    }
    if (!response) {
      reject("Bot native response packet unavailable"); return false;
    }
    const uint32_t cost = replyAirtime(response, invocation.route, traceBytes);
    if (!capacity(cost, true, false, response, principal(pending))) {
      releasePacket(response);
      if (action.kind == BotAction::Reply && capacityTransient) { replyWaiting = true; return false; }
      reject(capacityError); return false;
    }
    if (invocation.adminTicket) {
      adminReplyPacket = response; adminReplyTicket = invocation.adminTicket;
    }
    if (traceBytes) {
      sendDirect(response, pending.route, pending.routeSize);
      ++stats.traces;
    } else {
      rememberOutbound(response);
      routeReply(response, invocation);
      ++stats.replies;
    }
    owner.status_.fault[0] = 0;
    return true;
  }
};

#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
void CommandBot::Core::ownerSend(const uint8_t request[16], const uint8_t recipient[32],
                                 const uint8_t *text, size_t size) {
  const auto fail = [&](uint8_t reason) {
    if (ownerSendSink) ownerSendSink(request, 5, 0, reason);
  };
  if (!size || size > BotReplyLimit) { fail(1); return; }
  for (size_t i = 0; i < size; ++i)
    if (text[i] < 32 || text[i] > 126) { fail(1); return; }
  OwnerSend *slot = nullptr;
  for (auto &entry : ownerSends) {
    if (entry.used && !memcmp(entry.id, request, 16)) {
      ownerState(entry, entry.state, entry.reason); return;
    }
    if (!slot && (!entry.used || (entry.state >= 4 && !entry.packet))) slot = &entry;
  }
  if (!slot || !initialized || !owner.radio_.queuedReady()) { fail(3); return; }
  auto *contact = freshDirectContact(recipient);
  if (!contact || contact->id.matches(self_id.pub_key) || routeLoops(contact->route)) { fail(2); return; }
  uint8_t plain[5 + BotReplyLimit]{}, secret[32]{};
  uint32_t timestamp;
  if (!messageTimestamp(timestamp)) { fail(4); return; }
  memcpy(plain, &timestamp, 4); memcpy(plain + 5, text, size);
  self_id.calcSharedSecret(secret, contact->id);
  auto *packet = createDatagram(PAYLOAD_TYPE_TXT_MSG, contact->id, secret, plain, 5 + size);
  wipe(secret, sizeof(secret));
  if (!packet) { fail(3); return; }
  if (!capacity(replyAirtime(packet, contact->route), true, false, packet, recipient)) {
    releasePacket(packet); fail(5); return;
  }
  *slot = {};
  slot->used = true; slot->at = millis(); slot->packet = packet; slot->flags = 4;
  memcpy(slot->id, request, 16);
#ifdef MESH_PACKET_ENGINE_API
  slot->ack = packet->_expectedAck;
#else
  mesh::Utils::sha256(reinterpret_cast<uint8_t *>(&slot->ack), 4, plain, 5 + size, self_id.pub_key, 32);
#endif
  ownerState(*slot, 1);
  rememberOutbound(packet);
  routing.send(*this, packet, contact->route, policy.pathWidth);
}

void CommandBot::Core::ownerMessage(const Contact &sender, mesh::Packet *packet,
                                    const uint8_t *data, size_t size) {
  if (!ownerInboxSink || packet->_localReflection || sender.id.matches(self_id.pub_key)) return;
  for (size_t i = 0; i < size; ++i) if (data[5 + i] < 32 || data[5 + i] > 126) return;
  uint8_t canonical[4 + BotReplyLimit], hash[16];
  memcpy(canonical, data, 4); memcpy(canonical + 4, data + 5, size);
  mesh::Utils::sha256(hash, sizeof(hash), canonical, size + 4, sender.id.pub_key, 32);
  OwnerSeen *slot = nullptr;
  for (auto &entry : ownerSeen) {
    if (entry.used && uint32_t(millis() - entry.at) < 120000) {
      if (!memcmp(entry.hash, hash, sizeof(hash))) return;
    } else if (!slot) slot = &entry;
  }
  if (!slot) { ownerInboxSink(nullptr, 0, nullptr, 0); return; }
  slot->used = true; slot->at = millis(); memcpy(slot->hash, hash, sizeof(hash));
  uint32_t timestamp;
  memcpy(&timestamp, data, 4);
  ownerInboxSink(sender.id.pub_key, timestamp, data + 5, size);
}

void CommandBot::setOwnerSinks(OwnerSendSink send, OwnerInboxSink inbox) {
  if (core_) { core_->ownerSendSink = send; core_->ownerInboxSink = inbox; }
}
void CommandBot::ownerSend(const uint8_t request[16], const uint8_t recipient[32],
                           const uint8_t *text, size_t size) {
  if (core_) core_->ownerSend(request, recipient, text, size);
}
#endif

bool CommandBot::hasContact(const uint8_t *key) const {
  if (core_) {
    for (const auto &contact : core_->contacts)
      if (contact.used && contact.id.matches(key)) return true;
  }
  return false;
}
void CommandBot::contactStatus(char *text, size_t capacity) const {
  if (!core_) { snprintf(text, capacity, "Error: bot contact table unavailable; bot inactive"); return; }
  unsigned contacts = 0, observed = 0, routed = 0;
  for (const auto &contact : core_->contacts) if (contact.used) {
    ++contacts;
    observed += contact.observed;
    routed += contact.route.length != 0xff;
  }
  snprintf(text, capacity,
           "Contacts=%u/16 observed=%u routed=%u lookup=%s recovered=%u rejected=%u",
           contacts, observed, routed, contactLookup_ ? "companion" : "none",
           core_->contactsRecovered, core_->contactRecoveryRejected);
  const size_t used = strlen(text);
  if (used < capacity) snprintf(text + used, capacity - used,
      "; dirty=%u clock-wait=%u checkpoint=%us writes=%u save-error=%u save-ms=%u bad-cache=%u",
      core_->learned.dirty, core_->learnedClockBlocked, core_->learned.interval() / 1000,
      core_->learned.writes, core_->learned.failed, core_->learned.saveMs, core_->learned.rejected);
}

void CommandBot::admissionStatus(char *text, size_t capacity) const {
  if (!core_) { snprintf(text, capacity, "Bot inactive"); return; }
  const uint32_t age = uint32_t(millis() - core_->admissionAt);
  unsigned active = 0;
  for (const auto &job : core_->invocations) if (job.used) ++active;
  const auto &s = core_->stats;
#if ONCHIP_BOT_SINGLE_SESSION
  const char *pause = core_->initializing ? "initialization" :
      worker_.sourceSuspended() ? "source-unloaded" :
      (core_->administratorBlocked || !worker_.runtimeAdmissionEnabled(false)) ? "source-publication" :
      core_->sourceResultReady ? "source-result" : "none";
#endif
  snprintf(text, capacity,
#if ONCHIP_BOT_SINGLE_SESSION
           "pause=%s cooldown-ms=0 "
#endif
           "Last=%s wait-ms=%u active=%u sender=%u channel=%u global=%u airtime=%u busy=%u",
#if ONCHIP_BOT_SINGLE_SESSION
           pause,
#endif
           core_->lastAdmission, age < core_->admissionWait ? core_->admissionWait - age : 0,
           active, s.senderLimited, s.channelLimited, s.globalLimited, s.airtimeLimited, s.busy);
}
void CommandBot::adaptiveCommand(const char *command, char *reply, size_t capacity) {
  if (!strcmp(command, "bot adaptive on") || !strcmp(command, "bot adaptive off")) {
    const bool enabled = !strcmp(command, "bot adaptive on");
    const bool saved = saveBotAdaptiveAdmission(enabled);
    if (saved) {
      adaptivePolicyFault_ = false;
      if (!strcmp(status_.fault, AdaptivePolicyFault)) status_.fault[0] = 0;
    }
    snprintf(reply, capacity, "%s", saved ?
        "Saved adaptive admission; reboot required" :
        "Error: adaptive admission save/readback failed; inspect saved selection");
    return;
  }
  if (strcmp(command, "bot adaptive")) {
    snprintf(reply, capacity, "Error: use bot adaptive [on|off]"); return;
  }
  bool saved = false;
  const bool readable = loadBotAdaptiveAdmission(saved);
  if (!readable) {
    adaptivePolicyFault_ = true;
    fault(AdaptivePolicyFault);
  }
  if (adaptivePolicyFault_) {
    snprintf(reply, capacity, "Error: adaptive policy %s; live=%u policy-fault=1; use bot adaptive off then reboot",
             readable ? "fault retained" : "unreadable", core_ && core_->adaptive.enabled());
    return;
  }
  if (!core_) {
    snprintf(reply, capacity, "Adaptive saved=%u live=0; bot inactive", saved); return;
  }
  const bool metrics = core_->sampleAdmission();
  const auto &a = core_->adaptive;
  snprintf(reply, capacity,
           "Adaptive saved=%u live=%u metrics=%u congested=%u local-load-permille=%u allowance-permille=%u callers=%u pending=%u denied=%u last=%s",
           saved, a.enabled(), metrics, a.congested(), a.loadPermille(), a.scalePermille(),
           a.callers(), a.pending(), a.denied(), AdaptiveAdmission::name(a.last()));
}

const size_t CommandBot::StorageBytes = sizeof(Core);
#ifdef NRF52_PLATFORM
const char *CommandBot::botName() const { return core_ ? core_->meshPolicy.name : nullptr; }
#endif

void CommandBot::fault(const char *message) {
  sourceLifecycleFault_ = false;
  snprintf(status_.fault, sizeof(status_.fault), "%s", message);
  diagnostic("On-chip command bot: %s\n", message);
}
void CommandBot::diagnostic(const char *format, ...) {
  char text[DiagnosticCapacity];
  va_list args;
  va_start(args, format);
  const int size = vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  if (size < 0 || size_t(size) >= sizeof(text)) { ++diagnosticsDropped_; return; }
  if (diagnosticSink_) {
    if (diagnosticSink_(text)) ++diagnosticsQueued_;
    else ++diagnosticsDropped_;
  } else {
#ifdef ARDUINO_ARCH_ESP32
    // Never fall back to USB on the radio/management dispatch thread.
    ++diagnosticsDropped_;
#else
    Serial.write(reinterpret_cast<const uint8_t *>(text), size_t(size));
#endif
  }
}
void CommandBot::diagnosticStatus(char *text, size_t capacity) const {
  snprintf(text, capacity, "Diagnostics queued=%u dropped=%u sink=%s; counters since startup, USB delivery unconfirmed",
           diagnosticsQueued_, diagnosticsDropped_, diagnosticSink_ ? "async" :
#ifdef ARDUINO_ARCH_ESP32
           "unavailable"
#else
           "host"
#endif
  );
}
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
bool CommandBot::beginHost(const RadioConfig &profile, const uint32_t airtime[256], int noiseFloor) {
#elif defined(NRF52_PLATFORM)
bool CommandBot::begin(nrfmast::RadioPort &port, const RadioConfig &profile) {
#else
bool CommandBot::begin(WifiKissMultiplexer &mux) {
#endif
  if (core_ || (instance && instance != this)) {
    fault("Only one on-device command bot is supported"); return false;
  }
  status_ = {};
  adaptivePolicyFault_ = false;
  strcpy(status_.role, "command-bot");
  strcpy(status_.name, ONCHIP_COMMAND_BOT_NAME);
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
  enabled_ = true;  // Go owns host role selection; do not use the firmware boot selector.
#else
  if (!loadBotEnabled(enabled_)) { fault("Command bot selection unavailable"); return false; }
#endif
  BotMeshPolicy meshPolicy;
  if (!loadBotMeshPolicy(meshPolicy)) { fault("Command mesh policy unavailable"); return false; }
  snprintf(status_.name, sizeof(status_.name), "%.31s", meshPolicy.name);
  if (!enabled_) { strcpy(status_.state, "disabled"); return true; }
  instance = this;
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
  const auto wall = std::time(nullptr);
  if (wall < 1715770351 || wall > 4102444800LL) {
    instance = nullptr; fault("Host UTC clock unavailable"); return false;
  }
  rtc_.synchronize(static_cast<uint32_t>(wall));
  if (!radio_.attachHost(profile, airtime, noiseFloor)) {
    instance = nullptr; fault("Command bot host source unavailable"); return false;
  }
#else
  rtc_.synchronize(ONCHIP_CLOCK_BUILD_EPOCH);
#ifdef NRF52_PLATFORM
  if (!radio_.attach(port, profile)) { instance = nullptr; fault("Command bot radio unavailable"); return false; }
#else
  if (!radio_.attach(mux)) { instance = nullptr; fault("Command bot source unavailable"); return false; }
#endif
#endif
  core_ = allocateRoleStorage<Core>("command bot", *this);
  if (!core_) {
    stop();
#ifdef NRF52_PLATFORM
    fault("Command bot runtime RAM unavailable");
#else
    fault("Command bot PSRAM unavailable");
#endif
    return false;
  }
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
  core_->administratorBlocked = true;
#else
  core_->administratorBlocked = false;
#endif
  mesh::LocalIdentity identity;
  if (!loadIdentity("command-bot", identity)) { stop(); fault("Command bot identity unavailable"); return false; }
  core_->self_id = identity; wipe(&identity, sizeof(identity));
  if (!loadBotRadioPolicy(core_->policy)) { stop(); fault("Command radio policy unavailable"); return false; }
  bool adaptive = false;
  if (!loadBotAdaptiveAdmission(adaptive)) {
    adaptivePolicyFault_ = true;
    adaptive = false;
    fault(AdaptivePolicyFault);
  }
  core_->adaptive.configure(adaptive, core_->policy.airtimeMs, millis());
  if (!loadBotDiscovery(core_->discovery)) { stop(); fault("Bot discovery policy unavailable"); return false; }
  if (!loadBotRepeaterPolicy(core_->repeaterPolicy)) {
    stop(); fault("Repeater monitor policy unavailable"); return false;
  }
  for (unsigned i = 0; i < BotRepeaterLimit; ++i) {
    if (core_->repeaterPolicy.targets[i].used &&
        core_->self_id.matches(core_->repeaterPolicy.targets[i].key)) {
      stop(); fault("Repeater monitor target is this bot's identity"); return false;
    }
    core_->repeaters[i].due = millis();
  }
  core_->meshPolicy = meshPolicy;
  if (!loadBotTargetAliases(core_->targetAliases)) {
    fault("Bot target aliases unreadable; repair saved alias configuration");
    stop();
    return false;
  }
  for (unsigned i = 0; i < BotRadioPolicy::ChannelLimit; ++i)
    BotRadioPolicy::nativeChannel(core_->policy.membership(i), core_->channels[i]);
  if (!worker_.begin(core_->self_id.pub_key)) { stop(); fault("Command VM worker unavailable"); return false; }
  if (!loadBotSharedState(core_->sharedState)) { stop(); fault("Command state policy unavailable"); return false; }
  worker_.setSharedState(core_->sharedState);
  if (!loadBotHomeAccess(core_->homeAccess)) { stop(); fault("Home RPC policy unavailable"); return false; }
  worker_.setHomeAccess(core_->homeAccess && botHttpsConfigured());
  bool reminders;
  if (!loadBotReminderAccess(reminders) || !worker_.setReminderAccess(reminders)) {
    stop(); fault("Reminder grant unavailable"); return false;
  }
  uint8_t eventMask = 0;
  if (!loadBotEventAccess(eventMask) || !worker_.setEventAccess(eventMask)) {
    stop(); fault("Event grant unavailable"); return false;
  }
  if (!loadBotForwardPolicy(core_->forwarding)) { stop(); fault("Forward policy unavailable"); return false; }
  if (core_->forwarding.enabled() &&
      (core_->self_id.matches(core_->forwarding.from) || core_->self_id.matches(core_->forwarding.to))) {
    core_->forwarding = {};
    fault("Forward policy references bot identity; live forwarding disabled");
  }
  core_->restoreLearned();
  core_->begin();
  status_.has_identity = true;
  memcpy(status_.public_key, core_->self_id.pub_key, 32);
  strcpy(status_.state, "running");
  // Validate the bundled source on the worker before accepting commands.
  if (!worker_.stage(BotDefaultSource, strlen(BotDefaultSource))) {
    stop(); fault("Command VM initialization unavailable"); return false;
  }
  return true;
}
void CommandBot::targetAliasesCommand(const char *arguments, char *reply, size_t capacity) {
  BotTargetAliases aliases;
  if (!*arguments) {
    if (!loadBotTargetAliases(aliases)) {
      snprintf(reply, capacity, "Error: saved bot target aliases unreadable"); return;
    }
    snprintf(reply, capacity, "Aliases: %s", aliases.names[0][0] ? aliases.names[0] : "off");
    for (unsigned i = 1; i < 4 && aliases.names[i][0]; ++i) {
      const size_t used = strlen(reply);
      if (used < capacity) snprintf(reply + used, capacity - used, ",%s", aliases.names[i]);
    }
    const size_t used = strlen(reply);
    if (used < capacity)
      snprintf(reply + used, capacity - used, "; live=%s",
               !core_ ? "inactive" : !memcmp(core_->targetAliases.names, aliases.names, sizeof(aliases.names)) ?
                   "applied" : "differs; reapply saved aliases");
    return;
  }
  if (strcmp(arguments, "off")) {
    const char *start = arguments;
    unsigned slot = 0;
    while (true) {
      const char *end = strchr(start, ',');
      const size_t size = end ? size_t(end - start) : strlen(start);
      if (slot == 4 || !size || size >= sizeof(aliases.names[slot])) {
        snprintf(reply, capacity, "Error: aliases requires off or 1..4 comma-separated names of 1..16 bytes"); return;
      }
      memcpy(aliases.names[slot++], start, size);
      if (!end) break;
      start = end + 1;
    }
    if (!aliases.valid()) {
      snprintf(reply, capacity, "Error: aliases must be unique lowercase letters/digits/-/_, start with a letter and not be an 8-hex key"); return;
    }
  }
  if (!saveBotTargetAliases(aliases)) {
    snprintf(reply, capacity, "Error: bot alias persistence unknown; live aliases unchanged; inspect aliases before retry"); return;
  }
  if (core_) core_->targetAliases = aliases;
  snprintf(reply, capacity, core_ ? "Saved and applied bot target aliases; identity/name/channel policy unchanged" :
                                   "Saved bot target aliases; applied on next bot startup");
}
void CommandBot::radioPolicyCommand(const char *command, char *reply, size_t capacity) {
  std::unique_ptr<BotRadioPolicy, void (*)(BotRadioPolicy *)> policy(
      allocateRoleStorage<BotRadioPolicy>("native command radio policy"),
      [](BotRadioPolicy *value) { releaseRoleStorage(value); });
  if (!policy || !loadBotRadioPolicy(*policy)) {
    snprintf(reply, capacity, "Error: saved native command radio policy unavailable"); return;
  }
  bool changed = false;
  if (!botRadioPolicyCommand(*policy, command, reply, capacity, changed) || !changed) return;
  if (!saveBotRadioPolicy(*policy)) {
    snprintf(reply, capacity, "Error: native command policy commit/readback unknown; inspect membership/access/thread before retry");
    return;
  }
  if (core_) {
    const auto pathWidth = core_->policy.pathWidth;
    const auto airtimeMs = core_->policy.airtimeMs;
    core_->policy = *policy;
    core_->policy.pathWidth = pathWidth;
    core_->policy.airtimeMs = airtimeMs;
    for (unsigned i = 0; i < BotRadioPolicy::ChannelLimit; ++i)
      BotRadioPolicy::nativeChannel(core_->policy.membership(i), core_->channels[i]);
  }
  snprintf(reply, capacity, core_ ? "Saved and applied native command policy; in-flight work may finish or fail" :
                                  "Saved native command policy; applied on next bot startup");
}
bool CommandBot::learnedClockWait() const { return core_ && core_->learnedClockBlocked && core_->learned.dirty; }
bool CommandBot::prepareLearnedFlush(bool start) {
  if (!core_) return true;
  core_->learned.finish(false);
  if (start && core_->learned.dirty && !core_->learned.busy()) {
    core_->expireLearned(true);
    if (!learnedClockWait()) core_->checkpointLearned(Core::Save::Prepare);
  }
  return !core_->learned.busy();
}
bool CommandBot::flushLearnedState() {
  // Time can arrive between the last dispatch and a restart. Date recent
  // observations and finish restoring the snapshot before deciding to save.
  if (core_ && core_->learned.dirty) core_->expireLearned(true);
  // Saved records stay quarantined until trusted UTC arrives, so there is nothing
  // safe to write. A restart or update must not be refused for that.
  return !core_ || learnedClockWait() || core_->checkpointLearned(Core::Save::Flush);
}
void CommandBot::stop() {
  if (core_ && !flushLearnedState()) fault("Learned contacts checkpoint failed before bot stop");
  if (core_) {
    core_->adminAcknowledged(core_->adminReplyTicket, false);
    for (const auto &job : core_->invocations) {
#if MESHCORE_MAST_ADMIN && !defined(NRF52_PLATFORM)
      if (job.replayTicket)
        if (auto *admin = MastAdmin::service()) admin->abandonTimestamp(job.replayTicket);
#endif
      core_->adminAcknowledged(job.adminTicket, false);
    }
  }
  worker_.stop();
  radio_.detach();
  releaseRoleStorage(core_);
  if (instance == this) instance = nullptr;
  status_.ready = false;
  status_.has_identity = false;
  memset(status_.public_key, 0, sizeof(status_.public_key));
  status_.source_slot = -1;
}
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
bool CommandBot::hostSourceResultReady() const { return core_ && core_->sourceResultReady; }
uint32_t CommandBot::hostWaitMs() const {
  if (!core_) return UINT32_MAX;
  if (radio_.hasBufferedEvents() || worker_.ownerWorkPending()) return 0;
  const uint32_t now = millis();
  uint32_t wait = std::min(core_->packets.nextInboundWait(now), worker_.dataUploadWait(now));
  if (core_->learnedMore) return 0;
  if (!core_->learnedRemaining) wait = std::min(wait, core_->learned.wait(now, deploymentBusy_));
  if (core_->initializing && core_->initializationRetryAt)
    botEarlier(wait, now, core_->initializationRetryAt);
  for (const auto &job : core_->invocations) if (job.used) {
    if (job.collecting) botEarlier(wait, now, job.collectionStart + job.event.windowMs);
    else if (job.deferred) botEarlier(wait, now, job.notBefore);
    if (job.replyDeferred) botEarlier(wait, now, job.replyRetryAt);
    if (job.ioPending) botEarlier(wait, now, job.deadline);
    if (job.ioPending && job.io.kind == BotIoRequest::FindBestPath && job.io.revision == 3 && !job.outbound)
      botEarlier(wait, now, now);
    if (job.findPathWaiting || job.repeaterCommandWaiting) {
      bool busy = false;
      for (const auto &other : core_->invocations)
        if (&other != &job && other.used && other.ioPending && core_->repeaterRadioIo(other)) busy = true;
      if (!busy) botEarlier(wait, now, now);
    }
  }
  if (core_->reminderActive) botEarlier(wait, now, core_->reminderDeadline);
  const uint32_t scheduled = worker_.scheduleSeconds();
  if (scheduled && !core_->scheduledActive() && core_->initialized && !core_->administratorBlocked && !core_->sourceResultReady)
    botEarlier(wait, now, core_->scheduledAt + scheduled * 1000);
  for (const auto &entry : core_->ownerSends)
    if (entry.used && entry.state < 4) botEarlier(wait, now, entry.at + 45000);
  if (worker_.eventMask() & 11) {
    BotNodeSnapshot snapshot;
    nodeSnapshot(snapshot);
    const bool startupPending = ((worker_.eventMask(BotWorker::Lua) & 1) &&
        core_->startupGeneration[BotWorker::Lua] != worker_.runtimeGeneration(BotWorker::Lua)) ||
        ((worker_.eventMask(BotWorker::Wasm) & 1) &&
        core_->startupGeneration[BotWorker::Wasm] != worker_.runtimeGeneration(BotWorker::Wasm));
    const bool pending = startupPending ||
        ((worker_.eventMask() & 2) && (!core_->connectivityKnown ||
          snapshot.wifiKnown != core_->previousEventNode.wifiKnown ||
          snapshot.wifiConnected != core_->previousEventNode.wifiConnected)) ||
        ((worker_.eventMask() & 8) && (!core_->nodeKnown ||
          snapshot.ready != core_->previousEventNode.ready ||
          snapshot.fault != core_->previousEventNode.fault ||
          snapshot.rolesKnown != core_->previousEventNode.rolesKnown ||
          snapshot.selectedRoles != core_->previousEventNode.selectedRoles ||
          snapshot.readyRoles != core_->previousEventNode.readyRoles));
    if (pending && core_->initialized && !core_->initializing &&
        !core_->administratorBlocked && !core_->sourceResultReady)
      botEarlier(wait, now, core_->eventRateSet ? core_->eventAt + 1000 : now);
  }
  return wait;
}
#endif
void CommandBot::loop() {
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
  if (core_) core_->ownerTick();
#endif
  const uint32_t now = millis();
  node_.uptimeMs += uint32_t(now - previousMillis_);
  previousMillis_ = now;
  node_.available = true;
#ifdef ARDUINO_ARCH_ESP32
  node_.wifiKnown = true;
  node_.wifiConnected = WiFi.status() == WL_CONNECTED;
#endif
  if (!core_) return;
  ClockSnapshot clocks;
  if (clockSnapshot(clocks) && clocks.network_epoch) {
    const uint64_t epoch = uint64_t(clocks.network_epoch) + clocks.network_age_seconds;
    if (epoch <= 4102444800u) rtc_.synchronize(static_cast<uint32_t>(epoch));
  }
  rtc_.tick();
  worker_.expireDataUpload(now);
  core_->expireLearned();
  core_->checkpointLearned();
  core_->savingCooldown();
  if (core_->initializing && core_->initializationRetryAt &&
      int32_t(millis() - core_->initializationRetryAt) >= 0 && !worker_.busy()) {
    core_->initializationRetryAt = 0;
    if (!worker_.stage(BotDefaultSource, strlen(BotDefaultSource))) {
      core_->initializing = false;
      fault("Command VM initialization retry unavailable");
    }
  }
  worker_.setReminderReady(core_->initialized && !core_->initializing &&
                           !core_->administratorBlocked && !core_->sourceResultReady);
  core_->loop();
  core_->sampleAdmission();
  core_->radioIo();
  core_->retryReplies();
  core_->reminderIo();
  core_->statusEvents();
  const uint32_t dropped = radio_.getPacketsRecvErrors();
  for (auto &invocation : core_->invocations)
    if (invocation.collecting && dropped != core_->lastRxDropped) {
      invocation.event.truncated = true;
      core_->stats.observationsDropped += dropped - core_->lastRxDropped;
    }
  core_->lastRxDropped = dropped;
  for (auto &invocation : core_->invocations)
    if ((invocation.collecting && uint32_t(millis() - invocation.collectionStart) >= invocation.event.windowMs) ||
        (invocation.deferred && !invocation.collecting && int32_t(millis() - invocation.notBefore) >= 0)) {
      invocation.collecting = false;
      if (invocation.deferred && int32_t(millis() - invocation.notBefore) < 0) continue;
      invocation.deferred = false;
      if (!worker_.invoke(invocation.event, invocation.job)) {
        core_->audit(invocation.event, invocation.job, "rejected", "worker-admission");
        core_->reject("Bot collection worker admission failed");
        BotAction action;
        action.kind = BotAction::Reply;
        snprintf(action.text, sizeof(action.text), "%.*s", int(invocation.event.replyLimit),
                 "Error: Bot busy; collected command not executed");
        core_->act(action, invocation);
        wipe(&invocation, sizeof(invocation));
      } else core_->audit(invocation.event, invocation.job, "started", "running");
    }
  BotWorker::Result result;
  if (worker_.poll(result)) {
    core_->stats.lastVm = result.stats;
    if (result.operation == BotWorker::Operation::Event) {
      if (result.ok && worker_.resultCurrent(result)) ++core_->stats.eventsCompleted;
      else { ++core_->stats.eventsFailed; fault(result.error[0] ? result.error : "Event source replaced"); }
      for (auto &job : core_->invocations) if (job.used && job.job == result.job) {
        if (job.ioPending) core_->finishRadio(job, "Scheduled event ended; admitted request outcome may be unknown");
        wipe(&job, sizeof(job));
        break;
      }
    } else if (result.operation == BotWorker::Operation::Invoke) {
      for (auto &invocation : core_->invocations) if (invocation.used && invocation.job == result.job) {
        if (invocation.ioPending)
          core_->finishRadio(invocation, "Invocation ended; pending radio outcome may be unknown");
        if (!worker_.resultCurrent(result)) {
          result.ok = false;
          strcpy(result.error, "Runtime code changed; pending operation outcome may be unknown");
        }
        bool submitted = false;
        if (result.ok && result.action.kind != BotAction::None) submitted = core_->actOrDefer(result.action, invocation);
        else if (!result.ok) {
          core_->adminAcknowledged(invocation.adminTicket, false); invocation.adminTicket = 0;
          ++core_->stats.vmFailures;
          fault(result.error);
          BotAction action;
          action.kind = BotAction::Reply;
          const char *requirement = nullptr;
          const char *name = invocation.event.name;
          if (strstr(result.error, "permission not granted:")) {
            if (!strcmp(name, "board"))
              requirement = "use the bot's channel; ask the owner to enable the shared board";
            else if (!strcmp(name, "weather") || !strcmp(name, "service"))
              requirement = "send a DM; if unavailable, ask the owner to enable home services";
            else if (!strcmp(name, "remind"))
              requirement = "send a DM; if unavailable, ask the owner to enable reminders";
            else if (!strcmp(name, "admin"))
              requirement = "only the node owner's DM can use administration";
            else for (const char *privateName : {"reminders", "cancel", "remember", "recall", "forget", "notes", "list-memories"})
              if (!strcmp(name, privateName)) requirement = "send this command by DM";
          }
          if (requirement)
            snprintf(action.text, sizeof(action.text), "Error: !%s permission not granted: %s", name, requirement);
          else if (strstr(result.error, "unknown command !"))
            snprintf(action.text, sizeof(action.text), "Error: unknown command !%s; use !help", name);
          else
            snprintf(action.text, std::min(sizeof(action.text), size_t(invocation.event.replyLimit) + 1),
                     "Error: !%s: %s", name, commandErrorMessage(result.error));
          core_->actOrDefer(action, invocation);
        }
        if (invocation.replyDeferred) {
          core_->audit(invocation.event, invocation.job, "completed", result.ok ? "ok" : "vm-failed");
          break;
        }
        if (!submitted) core_->adminAcknowledged(invocation.adminTicket, false);
        core_->audit(invocation.event, invocation.job, "completed",
                     result.ok ? "ok" : "vm-failed");
        wipe(&invocation, sizeof(invocation));
        break;
      }
    } else if (core_->initializing) {
      if (result.ok && result.operation != BotWorker::Operation::Activate) {
        if (worker_.activate()) return;
        result.ok = false; strcpy(result.error, "Command VM initial activation unavailable");
      }
      core_->initialized = result.ok;
      if (!result.ok) {
        fault(result.error);
        core_->initializing = ++core_->initializationRetries <= 3;
        if (core_->initializing) core_->initializationRetryAt = millis() + 1000 * core_->initializationRetries;
      } else {
        core_->initializing = false;
        status_.fault[0] = 0;
        if (!core_->administratorBlocked && !sourceStartupBlocked_
#if !defined(NRF52_PLATFORM) && !(defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE)
            && automaticAdvertsEnabled()
#endif
            ) advertise();
      }
    } else {
      core_->sourceResult = result;
      core_->sourceResultReady = true;
      if (!result.ok) {
        fault(result.error);
        sourceLifecycleFault_ = true;
      } else if ((result.operation == BotWorker::Operation::Activate ||
                  result.operation == BotWorker::Operation::RemoveWasm) && sourceLifecycleFault_) {
        status_.fault[0] = 0;
        sourceLifecycleFault_ = false;
      }
    }
    diagnostic("Command VM: %llu us, %u peak allocator bytes, %u instructions, %u parser steps; job=%u operation=%u\n",
                  static_cast<unsigned long long>(result.stats.elapsedUs),
                  unsigned(result.stats.peakBytes), result.stats.instructions,
                  result.stats.parserSteps, result.job, unsigned(result.operation));
    if (result.stats.wasmPoolBytes)
      diagnostic("Wasm pool=%u peak=%u session=%u linear=%u stack=8192 bytes\n",
                 result.stats.wasmPoolBytes, result.stats.wasmPoolHighWaterBytes,
                 result.stats.wasmSessionBytes, result.stats.wasmLinearBytes);
    diagnostic("Command phases: load=%llu init=%llu invoke=%llu cleanup=%llu us\n",
                  static_cast<unsigned long long>(result.stats.loadUs),
                  static_cast<unsigned long long>(result.stats.initUs),
                  static_cast<unsigned long long>(result.stats.invokeUs),
                  static_cast<unsigned long long>(result.stats.cleanupUs));
    if (result.operation == BotWorker::Operation::StageFile)
#ifdef NRF52_PLATFORM
      diagnostic("Command LittleFS source read: %u ms\n", result.sourceReadMs);
#else
      diagnostic("Command SPIFFS source read: %u ms\n", result.sourceReadMs);
#endif
#ifdef ARDUINO_ARCH_ESP32
    diagnostic("Command task: free internal %u, PSRAM %u, minimum free stack %u bytes\n",
                  result.stats.freeInternalBytes, result.stats.freePsramBytes,
                  result.stats.stackHighWaterBytes);
#endif
  }
}
void CommandBot::nodeSnapshot(BotNodeSnapshot &snapshot) const {
  snapshot = node_;
  snapshot.enabled = enabled_;
  snapshot.hasIdentity = core_ != nullptr;
  if (core_) memcpy(snapshot.publicKey, core_->self_id.pub_key, 32);
  snapshot.ready = sourceReady() && !core_->administratorBlocked && !sourceStartupBlocked_;
  snapshot.fault = status_.fault[0] != 0 || adaptivePolicyFault_ || sourceStartupBlocked_;
  strcpy(snapshot.nativeRevision, ONCHIP_NATIVE_REVISION);
  static_assert(sizeof(ONCHIP_PRODUCT_VERSION) <= sizeof(snapshot.product), "product identity exceeds BotNodeSnapshot::product");
  strcpy(snapshot.product, ONCHIP_PRODUCT_VERSION);
  strcpy(snapshot.build, __DATE__ " " __TIME__);
  snprintf(snapshot.name, sizeof(snapshot.name), "%s", core_ ? core_->meshPolicy.name : status_.name);
  snapshot.sourceGeneration = worker_.sourceGeneration();
}
void CommandBot::setNodeRoles(uint8_t selected, uint8_t ready) {
  node_.rolesKnown = true;
  node_.selectedRoles = selected;
  node_.readyRoles = ready;
}
void CommandBot::dashboardStatus(RadioDashboard::RoleStatus &status) const {
  status = status_;
  if (adaptivePolicyFault_)
    snprintf(status.fault, sizeof(status.fault), "%s", AdaptivePolicyFault);
  if (sourceStartupBlocked_ && (!status_.fault[0] || (core_ && core_->initialized)))
    snprintf(status.fault, sizeof(status.fault), "%s", sourceStartupFault_);
  status.ready = sourceReady() && !core_->administratorBlocked && !sourceStartupBlocked_;
  status.source_slot = radio_.sourceSlot();
  mesh::QueuedRadioStats stats{};
  if (core_ && radio_.getQueuedRadioStats(stats)) status.source_generation = stats.generation;
  if (core_ && core_->initializing) strcpy(status.state, "starting");
  else if (core_ && (core_->administratorBlocked || sourceStartupBlocked_)) strcpy(status.state, "source-recovery");
  else if (enabled_ && !status.ready) strcpy(status.state, "fault");
}
bool CommandBot::sourceReady() const {
  return core_ && core_->initialized && radio_.queuedReady();
}
bool CommandBot::bootReady() const {
  RadioDashboard::RoleStatus status;
  dashboardStatus(status);
  return selectedSourcesReady_ && !adaptivePolicyFault_ &&
      (!strcmp(status.state, "disabled") || status.ready);
}
bool CommandBot::retrySourceInitialization() {
  if (!core_ || core_->initialized || core_->initializing || worker_.busy()) return false;
  if (!worker_.stage(BotDefaultSource, strlen(BotDefaultSource))) return false;
  core_->initializing = true;
  core_->initializationRetries = 0;
  core_->initializationRetryAt = 0;
  return true;
}
void CommandBot::setCommandAdmission(bool enabled) {
  if (core_) core_->administratorBlocked = !enabled;
}
void CommandBot::setSourceDeploymentState(bool luaReady, bool luaBlocked, bool wasmReady,
                                          bool wasmBlocked, const char *fault) {
  selectedSourcesReady_ = luaReady && wasmReady;
  sourceStartupBlocked_ = luaBlocked || wasmBlocked;
  worker_.setRuntimeDeploymentBlocked(false, luaBlocked);
  worker_.setRuntimeDeploymentBlocked(true, wasmBlocked);
  snprintf(sourceStartupFault_, sizeof(sourceStartupFault_), "%s", fault ? fault : "");
  if (selectedSourcesReady_ && !sourceStartupBlocked_ && sourceLifecycleFault_) {
    status_.fault[0] = 0;
    sourceLifecycleFault_ = false;
  }
}
bool CommandBot::setSharedState(bool enabled) {
  if (!enabled) {
    if (core_) core_->sharedState = false;
    worker_.setSharedState(false);
  }
  if (!saveBotSharedState(enabled)) { fault("Shared KV policy commit failed"); return false; }
  if (core_) core_->sharedState = enabled;
  if (enabled && core_ && !worker_.setSharedState(true)) {
    core_->sharedState = false;
    fault("Shared storage saved but runtime grant unavailable");
    return false;
  }
  return true;
}
bool CommandBot::sharedState() const { return core_ && core_->sharedState; }
bool CommandBot::setHomeAccess(bool enabled) {
  if (!enabled) {
    if (core_) core_->homeAccess = false;
    worker_.setHomeAccess(false);
  }
  if (enabled && !botHttpsConfigured()) { fault("Verified home HTTPS is not configured"); return false; }
  if (enabled && !botHttpsClockTrusted()) { fault("Home HTTPS requires trusted synchronized time"); return false; }
  if (enabled && botHttpsConfig().valid() && !botHttpsProbeReady()) {
    fault("Native HTTPS probe failed or pending"); return false;
  }
  if (!saveBotHomeAccess(enabled)) { fault("Home RPC policy commit failed"); return false; }
  if (core_) core_->homeAccess = enabled;
  if (enabled) worker_.setHomeAccess(true);
  return true;
}
bool CommandBot::homeAccess() const {
  return core_ && core_->homeAccess && botHttpsConfigured() && botHttpsClockTrusted() &&
         (!botHttpsConfig().valid() || botHttpsProbeReady());
}
bool CommandBot::setDiscovery(bool enabled) {
  if (core_) core_->discovery = false;
  if (!saveBotDiscovery(enabled)) {
    fault("Bot discovery commit/readback failed; live access disabled"); return false;
  }
  if (core_) core_->discovery = enabled;
  return true;
}
void CommandBot::discoveryCommand(const char *command, char *reply, size_t capacity) {
  if (!*command || !strcmp(command, "status")) {
    bool saved = false;
    if (!loadBotDiscovery(saved)) { snprintf(reply, capacity, "Error: saved bot discovery policy unavailable"); return; }
    snprintf(reply, capacity, "Bot discovery saved=%u live=%u; signed contacts, base only; no location/environment; 1 response/s and bot airtime budget",
             saved, core_ && core_->discovery);
  } else if (!strcmp(command, "on") || !strcmp(command, "off")) {
    snprintf(reply, capacity, "%s", setDiscovery(!strcmp(command, "on")) ?
        (core_ ? "Saved and applied bot discovery; signed contacts only, base telemetry; management grants unchanged" :
                 "Saved bot discovery; bot disabled; applies at startup; management grants unchanged") :
        "Error: discovery commit/readback unknown; live access disabled; inspect bot discovery");
  } else snprintf(reply, capacity, "Error: discovery [status|on|off]; on permits base telemetry to all signed contacts");
}
bool CommandBot::setForwardPolicy(const BotForwardPolicy &policy) {
  if (!policy.valid() || (policy.enabled() && core_ &&
      (core_->self_id.matches(policy.from) || core_->self_id.matches(policy.to)))) {
    fault("Forward policy requires distinct non-bot full keys"); return false;
  }
  if (core_) {
    core_->forwarding = {};
    if (core_->forwardGrant == UINT32_MAX) {
      fault("Forward grant epoch exhausted; disabled until reboot"); return false;
    }
    ++core_->forwardGrant;
  }
  if (!saveBotForwardPolicy(policy)) { fault("Forward policy commit/readback failed; live access disabled"); return false; }
  if (core_) core_->forwarding = policy;
  return true;
}
bool CommandBot::forwardAccess() const { return core_ && core_->forwarding.enabled(); }
bool CommandBot::setMeshPolicy(const BotMeshPolicy &policy) {
  if (!policy.valid() || (core_ && policy.allows(core_->self_id.pub_key))) {
    fault("Mesh policy requires valid name and distinct non-bot destinations"); return false;
  }
  if (core_) {
    core_->meshPolicy.channelWait = false;
    memset(core_->meshPolicy.destinations, 0, sizeof(core_->meshPolicy.destinations));
    if (core_->meshGrant == UINT32_MAX) { fault("Mesh grant epoch exhausted; disabled until reboot"); return false; }
    ++core_->meshGrant;
  }
  if (!saveBotMeshPolicy(policy)) { fault("Mesh policy commit/readback unknown; live grants disabled"); return false; }
  if (core_) core_->meshPolicy = policy;
  snprintf(status_.name, sizeof(status_.name), "%.31s", policy.name);
  return true;
}
void CommandBot::meshPolicyStatus(char *text, size_t capacity) const {
  if (!core_) { snprintf(text, capacity, "Bot inactive; saved policy: bot name, bot destination SLOT, bot channel-wait"); return; }
  unsigned destinations = 0;
  for (const auto &key : core_->meshPolicy.destinations) if (core_->meshPolicy.allows(key)) ++destinations;
  snprintf(text, capacity, "Applied name=%s destinations=%u/4 channel-wait=%u epoch=%u; direct DM routes only; limits: bot limits",
           core_->meshPolicy.name, destinations, core_->meshPolicy.channelWait, core_->meshGrant);
}
void CommandBot::cancelJobs(uint32_t except) {
  if (!core_) return;
  for (auto &job : core_->invocations) if (job.used && job.job != except) {
    if (!job.cancelled) core_->audit(job.event, job.job, "cancelled", "owner-request");
    if (job.collecting || job.deferred || job.replyDeferred) {
      core_->adminAcknowledged(job.adminTicket, false);
      wipe(&job, sizeof(job)); continue;
    }
    job.cancelled = true;
    if (job.ioPending) core_->finishRadio(job, "Owner cancelled; admitted radio outcome may be unknown");
  }
  worker_.cancelJobs(except);
}
bool CommandBot::setReminderAccess(bool enabled) {
  if (core_ && !worker_.setReminderAccess(false)) {
    fault("Reminder grant epoch exhausted; disabled until reboot"); return false;
  }
  if (!saveBotReminderAccess(enabled)) {
    fault("Reminder grant commit/readback failed; live access disabled"); return false;
  }
  return !core_ || worker_.setReminderAccess(enabled);
}
bool CommandBot::reminderAccess() const { return core_ && worker_.reminderAccess(); }
bool CommandBot::setEventAccess(uint8_t mask) {
  if (mask > 31 || (core_ && !worker_.setEventAccess(0))) return false;
  if (!saveBotEventAccess(mask)) { fault("Event grant commit/readback failed; live events disabled"); return false; }
  if (core_) {
    core_->connectivityKnown = core_->nodeKnown = false;
    core_->scheduledAt = millis(); core_->scheduledDeferred = false;
    return worker_.setEventAccess(mask);
  }
  return true;
}
unsigned CommandBot::repeaterSnapshots(BotRepeaterSnapshot *snapshots, unsigned capacity) const {
  if (!core_ || !snapshots) return 0;
  unsigned count = 0;
  for (unsigned i = 0; i < BotRepeaterLimit && count < capacity; ++i)
    if (core_->repeaterPolicy.targets[i].used) snapshots[count++] = core_->repeaterSnapshot(i);
  return count;
}
void CommandBot::repeaterCommand(const char *command, char *reply, size_t capacity) {
  const auto error = [&](const char *text) { snprintf(reply, capacity, "Error: %s", text); };
  if (!core_) { error("command bot is not running; repeater monitor is unavailable"); return; }
  if (!command || strlen(command) >= 320) { error("repeater monitor command exceeds its bound"); return; }
  char input[320]{};
  strcpy(input, command);
  char *cursor = nullptr;
  const char *action = strtok_r(input, " ", &cursor);
  if (!action || !strcmp(action, "status")) {
    const char *alias = action ? strtok_r(nullptr, " ", &cursor) : nullptr;
    if (strtok_r(nullptr, " ", &cursor)) { error("bot repeaters status [ALIAS]"); return; }
    if (!alias) {
      unsigned count = 0, enabled = 0;
      for (unsigned i = 0; i < BotRepeaterLimit; ++i) {
        count += core_->repeaterPolicy.targets[i].used;
        enabled += core_->repeaterPolicy.targetEnabled(i);
      }
      snprintf(reply, capacity, "Repeaters on=%u peers=%u/%u enabled=%u interval=%us discovery=%us grant=%u; bot events 16 enables recurring Lua",
               core_->repeaterPolicy.enabled, count, BotRepeaterLimit, enabled,
               core_->repeaterPolicy.intervalSeconds, core_->repeaterPolicy.discoverySeconds,
               core_->repeaterGrant);
    } else {
      for (unsigned i = 0; i < BotRepeaterLimit; ++i)
        if (core_->repeaterPolicy.targets[i].used && !strcmp(alias, core_->repeaterPolicy.targets[i].alias)) {
          const auto s = core_->repeaterSnapshot(i);
          char battery[24] = "unavailable";
          if (s.available && s.stats.batteryMv)
            snprintf(battery, sizeof(battery), "%.3fV", double(s.stats.batteryMv) / 1000);
          snprintf(reply, capacity, "%s enabled=%u available=%u fresh=%u age=%us error=%s battery=%s uptime=%us attempts=%u failed=%u",
                   s.alias, core_->repeaterPolicy.targetEnabled(i), s.available, s.fresh, s.ageSeconds, botRepeaterErrorName(s.error),
                   battery, s.stats.uptimeSeconds, s.attempts, s.failures);
          return;
        }
      error("repeater alias is not configured");
    }
    return;
  }
  if (!strcmp(action, "timing")) {
    const char *alias = strtok_r(nullptr, " ", &cursor);
    if (!alias) {
      unsigned pending = 0, waiting = 0;
      for (const auto &job : core_->invocations) {
        pending += job.used && job.ioPending && core_->repeaterRadioIo(job);
        waiting += job.used && job.ioPending && (job.findPathWaiting || job.repeaterCommandWaiting);
      }
      snprintf(reply, capacity, "Requests pending=%u waiting=%u; start when ready; admission timeout 30s; path reply timeout 10s; CLI reply timeout 15..60s", pending, waiting);
      return;
    }
    if (strtok_r(nullptr, " ", &cursor)) { error("bot repeaters timing [ALIAS]"); return; }
    for (unsigned i = 0; i < BotRepeaterLimit; ++i)
      if (core_->repeaterPolicy.targets[i].used && !strcmp(alias, core_->repeaterPolicy.targets[i].alias)) {
        const auto s = core_->repeaterSnapshot(i);
        snprintf(reply, capacity, "%s wait=%s poll-in=%us discovery-in=%us sampled-utc=%u",
                 alias, botRepeaterWaitName(s.wait), s.nextPollSeconds,
                 s.nextDiscoverySeconds, s.sampledUtc);
        return;
      }
    error("repeater alias is not configured"); return;
  }
  if (!strcmp(action, "storage")) {
    if (strtok_r(nullptr, " ", &cursor)) { error("bot repeaters storage"); return; }
    botRepeaterStorageStatus(reply, capacity);
    return;
  }
  if (!strcmp(action, "config")) {
    const char *alias = strtok_r(nullptr, " ", &cursor);
    if (!alias || strtok_r(nullptr, " ", &cursor)) { error("bot repeaters config ALIAS"); return; }
    for (const auto &target : core_->repeaterPolicy.targets) {
      if (!target.used || strcmp(alias, target.alias)) continue;
      char key[65];
      for (unsigned i = 0; i < 32; ++i) snprintf(key + i * 2, 3, "%02x", target.key[i]);
      const char *cli = "unknown";
      for (const auto &contact : core_->contacts) if (contact.used && contact.id.matches(target.key) && contact.loginKnown) {
        const auto role = contact.loginPermissions & 3;
        cli = role == 3 ? "admin" : role ? "read" : "none";
      }
      snprintf(reply, capacity, "%s key=%s frequency=%u cli=%s", target.alias, key, unsigned(target.frequencyHz), cli);
      return;
    }
    error("repeater alias is not configured");
    return;
  }
  if (!strcmp(action, "route")) {
    const char *alias = strtok_r(nullptr, " ", &cursor);
    if (!alias || strtok_r(nullptr, " ", &cursor)) { error("bot repeaters route ALIAS"); return; }
    for (unsigned i = 0; i < BotRepeaterLimit; ++i) {
      const auto &target = core_->repeaterPolicy.targets[i];
      if (!target.used || strcmp(alias, target.alias)) continue;
      PeerRoute route;
      if (target.path.known)
        route.learn(target.path.bytes, uint8_t((target.path.width - 1) << 6 | target.path.count));
      for (const auto &contact : core_->contacts)
        if (contact.used && contact.id.matches(target.key)) { route = contact.route; break; }
      char path[2 * MAX_PATH_SIZE + 3] = "unknown";
      if (route.length != 0xff) {
        const unsigned width = (route.length >> 6) + 1;
        snprintf(path, sizeof(path), "%u:", width);
        const unsigned size = (route.length & 63) * width;
        for (unsigned j = 0; j < size; ++j)
          snprintf(path + 2 + 2 * j, sizeof(path) - 2 - 2 * j, "%02x", route.bytes[j]);
      }
      snprintf(reply, capacity, "%s route=%s repair=%u", alias, path, core_->repeaters[i].failures >= 3);
      return;
    }
    error("repeater alias is not configured"); return;
  }
  if (!strcmp(action, "help")) {
    const char *topic = strtok_r(nullptr, " ", &cursor);
    if (topic && !strcmp(topic, "groups"))
      snprintf(reply, capacity, "groups lists; group NAME reads; group NAME ALIAS|KEYPREFIX,... saves (up to 4); group NAME - removes; members are configured aliases or 4+ hex key prefixes");
    else
      snprintf(reply, capacity, "on|off|enable ALIAS on|off; status|timing [ALIAS]|config ALIAS|route ALIAS|storage; add ALIAS KEY FREQ [W:HEX]|remove ALIAS; help groups; interval|discovery SEC");
    return;
  }
  if (!strcmp(action, "groups")) {
    if (strtok_r(nullptr, " ", &cursor)) { error("bot repeaters groups"); return; }
    TextOut out{reply, capacity};
    out.add("Repeater groups ");
    const size_t groupsAt = out.length;
    for (const auto &group : core_->repeaterPolicy.groups)
      if (group.name[0]) {
        if (out.length != groupsAt) out.add(" ");
        out.add(group.name);
        out.add("=");
        addGroupMembers(out, core_->repeaterPolicy, group);
      }
    if (out.length == groupsAt) out.add("none");
    out.finish();
    return;
  }
  // A stale worker snapshot must never overwrite an operator edit.
  const auto saving = [&]() {
    if (!core_->savingCooldown()) return false;
    error("saving discovery cooldown; retry repeater configuration shortly");
    return true;
  };
  if (strcmp(action, "group") && saving()) return;
  auto candidate = core_->repeaterPolicy;
  if (!strcmp(action, "group")) {
    const char *name = strtok_r(nullptr, " ", &cursor);
    const char *members = name ? strtok_r(nullptr, " ", &cursor) : nullptr;
    if (!name || strtok_r(nullptr, " ", &cursor)) { error("bot repeaters group NAME [ALIAS|KEYPREFIX,...|-]"); return; }
    if (!repeaterName(name)) { error("repeater group name needs 1..16 bytes: a lowercase letter, then lowercase letters, digits, - or _"); return; }
    auto *group = static_cast<BotRepeaterPolicy::Group *>(nullptr);
    for (auto &entry : candidate.groups) if (entry.name[0] && !strcmp(entry.name, name)) group = &entry;
    if (!members) {
      if (!group) { error("repeater group is not configured"); return; }
      TextOut out{reply, capacity};
      out.add(group->name); out.add("="); addGroupMembers(out, candidate, *group); out.finish(); return;
    }
    if (saving()) return;
    if (!strcmp(members, "-")) {
      if (!group) { error("repeater group is not configured"); return; }
      *group = {};
    } else {
      for (const auto &target : candidate.targets)
        if (target.used && !strcmp(target.alias, name)) {
          error("repeater group name matches a configured alias; choose another name"); return;
        }
      uint16_t mask = 0;
      char list[321]{}; snprintf(list, sizeof(list), "%s", members);
      char *inner = nullptr;
      for (char *item = strtok_r(list, ",", &inner); item; item = strtok_r(nullptr, ",", &inner)) {
        for (char *c = item; *c; ++c) if (*c >= 'A' && *c <= 'Z') *c = char(*c + 32);
        int slot = -1;
        for (unsigned i = 0; i < BotRepeaterLimit; ++i)
          if (candidate.targets[i].used && !strcmp(candidate.targets[i].alias, item)) slot = int(i);
        const size_t digits = strlen(item);
        if (slot < 0 && digits >= 4 && digits <= 64 && strspn(item, "0123456789abcdef") == digits) {
          unsigned matches = 0;
          for (unsigned i = 0; i < BotRepeaterLimit; ++i) {
            if (!candidate.targets[i].used) continue;
            char key[65];
            for (unsigned j = 0; j < 32; ++j) snprintf(key + j * 2, 3, "%02x", candidate.targets[i].key[j]);
            if (!strncmp(key, item, digits)) { slot = int(i); ++matches; }
          }
          if (matches > 1) { error("repeater key prefix matches more than one target; use a longer prefix"); return; }
        }
        if (slot < 0) { error("repeater group members must be configured aliases or unique key prefixes of 4+ hex digits"); return; }
        mask |= uint16_t(1u << slot);
      }
      if (!mask) { error("repeater group requires at least one member"); return; }
      if (!group) for (auto &entry : candidate.groups) if (!entry.name[0]) { group = &entry; break; }
      if (!group) { error("repeater group table is full"); return; }
      *group = {};
      snprintf(group->name, sizeof(group->name), "%s", name);
      group->members = mask;
    }
    if (!candidate.valid()) { error("invalid repeater group; policy unchanged"); return; }
    char storageError[128]{};
    if (!saveBotRepeaterPolicy(candidate, storageError, sizeof(storageError))) {
      core_->repeaterPolicy.enabled = false;
      fault(storageError); snprintf(reply, capacity, "Error: %s; live monitor disabled", storageError); return;
    }
    core_->repeaterPolicy = candidate;
    if (!strcmp(members, "-")) snprintf(reply, capacity, "Saved/applied: repeater group %s removed", name);
    else {
      TextOut out{reply, capacity};
      out.add("Saved/applied repeater group "); out.add(name); out.add("=");
      addGroupMembers(out, candidate, *group); out.finish();
    }
    return;
  }
  int changedTarget = -1;
  bool explicitPath = false;
  if (!strcmp(action, "enable")) {
    const char *alias = strtok_r(nullptr, " ", &cursor);
    const char *mode = strtok_r(nullptr, " ", &cursor);
    if (!alias || !mode || (strcmp(mode, "on") && strcmp(mode, "off")) ||
        strtok_r(nullptr, " ", &cursor)) {
      error("bot repeaters enable ALIAS on|off"); return;
    }
    unsigned index = 0;
    while (index < BotRepeaterLimit && (!candidate.targets[index].used ||
           strcmp(candidate.targets[index].alias, alias))) ++index;
    if (index == BotRepeaterLimit) { error("repeater alias is not configured"); return; }
    if (!strcmp(mode, "on")) candidate.disabledTargets &= ~(1u << index);
    else candidate.disabledTargets |= 1u << index;
    if (candidate.disabledTargets == core_->repeaterPolicy.disabledTargets) {
      snprintf(reply, capacity, "Repeater %s already %s", alias, !strcmp(mode, "on") ? "enabled" : "disabled"); return;
    }
    char storageError[128]{};
    if (!saveBotRepeaterPolicy(candidate, storageError, sizeof(storageError))) {
      core_->repeaterPolicy.enabled = false;
      fault(storageError); snprintf(reply, capacity, "Error: %s; live monitor disabled", storageError); return;
    }
    core_->repeaterPolicy = candidate;
    for (auto &job : core_->invocations)
      if (job.used && job.ioPending && core_->repeaterIo(job) && job.repeaterIndex == int(index))
        core_->failRepeater(job, BotRepeaterError::Cancelled, "Repeater target enable policy changed; request may already have transmitted");
    snprintf(reply, capacity, "Saved/applied repeater %s %s; configuration and cached sample retained",
             alias, !strcmp(mode, "on") ? "enabled" : "disabled");
    return;
  }
  if (!strcmp(action, "on") || !strcmp(action, "off")) candidate.enabled = !strcmp(action, "on");
  else if (!strcmp(action, "interval") || !strcmp(action, "discovery")) {
    const char *text = strtok_r(nullptr, " ", &cursor);
    uint32_t seconds = 0;
    if (!text || strlen(text) > 5) { error("repeater interval/discovery requires 60..86400 seconds"); return; }
    for (const char *p = text; *p; ++p) {
      if (*p < '0' || *p > '9') { error("repeater interval/discovery must be numeric"); return; }
      seconds = seconds * 10 + unsigned(*p - '0');
    }
    if (!strcmp(action, "interval")) candidate.intervalSeconds = seconds;
    else candidate.discoverySeconds = seconds;
  } else if (!strcmp(action, "add") || !strcmp(action, "remove")) {
    const char *alias = strtok_r(nullptr, " ", &cursor);
    if (!alias || !repeaterName(alias)) {
      error("repeater alias needs 1..16 bytes: a lowercase letter, then lowercase letters, digits, - or _"); return;
    }
    auto *target = static_cast<BotRepeaterPolicy::Target *>(nullptr);
    for (auto &entry : candidate.targets)
      if (entry.used && !strcmp(entry.alias, alias)) { target = &entry; break; }
    if (!strcmp(action, "remove")) {
      if (!target) { error("repeater alias is not configured"); return; }
      changedTarget = int(target - candidate.targets);
      candidate.disabledTargets &= ~(1u << unsigned(target - candidate.targets));
      for (auto &group : candidate.groups) {
        group.members &= uint16_t(~(1u << unsigned(target - candidate.targets)));
        if (!group.members) group = {};
      }
      *target = {};
    } else {
      const char *key = strtok_r(nullptr, " ", &cursor);
      const char *frequency = strtok_r(nullptr, " ", &cursor);
      const char *path = strtok_r(nullptr, " ", &cursor);
      for (const auto &group : candidate.groups)
        if (group.name[0] && !strcmp(group.name, alias)) {
          error("repeater alias matches a group name; remove the group or choose another alias"); return;
        }
      if (!target) for (auto &entry : candidate.targets) if (!entry.used) { target = &entry; break; }
      if (!target) { error("repeater target table is full"); return; }
      changedTarget = int(target - candidate.targets);
      BotRepeaterPolicy::Target value{};
      if (!key || strlen(key) != 64 || !mesh::Utils::fromHex(value.key, 32, key) ||
          core_->self_id.matches(value.key)) {
        error("repeater target requires a complete key different from this bot"); return;
      }
      if (!frequency || !*frequency || strlen(frequency) > 10) {
        error("repeater target requires its frequency in Hz (0 permits the current modem frequency)"); return;
      }
      uint64_t hz = 0;
      for (const char *p = frequency; *p; ++p) {
        if (*p < '0' || *p > '9') { error("repeater frequency must be numeric Hz"); return; }
        hz = hz * 10 + unsigned(*p - '0');
      }
      if (hz > UINT32_MAX) { error("repeater frequency exceeds uint32 Hz"); return; }
      value.frequencyHz = uint32_t(hz);
      if (path) {
        explicitPath = true;
        const size_t bytes = strlen(path);
        if (bytes < 2 || path[0] < '1' || path[0] > '3' || path[1] != ':' ||
            (bytes - 2) % (2u * unsigned(path[0] - '0')) || (bytes - 2) / 2 > BotPathLimit ||
            (bytes > 2 && !mesh::Utils::fromHex(value.path.bytes, (bytes - 2) / 2, path + 2))) {
          error("repeater path requires WIDTH:HEX, width 1..3 and complete bounded hops"); return;
        }
        value.path.known = true; value.path.width = uint8_t(path[0] - '0');
        value.path.count = uint8_t((bytes - 2) / (2 * value.path.width));
      }
      strcpy(value.alias, alias); value.used = true;
      if (target->used && !memcmp(target->key, value.key, 32)) value.lastFloodUtc = target->lastFloodUtc;
      *target = value;
    }
  } else { error("unknown repeater monitor command; use bot repeaters help"); return; }
  if (strtok_r(nullptr, " ", &cursor) || !candidate.valid()) {
    error("invalid repeater settings, duplicate alias/key or extra arguments; policy unchanged"); return;
  }
  if (changedTarget < 0 && core_->repeaterGrant == UINT32_MAX) {
    core_->repeaterPolicy.enabled = false;
    error("repeater grant epoch exhausted; reboot required"); return;
  }
  if (changedTarget < 0) {
    core_->repeaterPolicy.enabled = false;
    ++core_->repeaterGrant;
  }
  for (auto &job : core_->invocations)
    if (job.used && job.ioPending && core_->repeaterIo(job) &&
        (changedTarget < 0 || job.repeaterIndex == changedTarget))
    core_->failRepeater(job, BotRepeaterError::Cancelled, "Repeater policy changed; admitted request outcome may be unknown");
  char storageError[128]{};
  if (!saveBotRepeaterPolicy(candidate, storageError, sizeof(storageError))) {
    core_->repeaterPolicy.enabled = false;
    fault(storageError);
    snprintf(reply, capacity, "Error: %s; live monitor disabled", storageError);
    return;
  }
  for (unsigned i = 0; i < BotRepeaterLimit; ++i) {
    if (changedTarget >= 0 && unsigned(changedTarget) != i) continue;
    const auto &old = core_->repeaterPolicy.targets[i], &next = candidate.targets[i];
    const bool identityChanged = old.used != next.used || strcmp(old.alias, next.alias) ||
        memcmp(old.key, next.key, 32) || old.frequencyHz != next.frequencyHz;
    const bool pathChanged = memcmp(&old.path, &next.path, sizeof(next.path));
    if (identityChanged) core_->repeaters[i] = {};
    if (changedTarget >= 0 && next.used && explicitPath && pathChanged) {
      for (auto &contact : core_->contacts) if (contact.used && contact.id.matches(next.key)) {
        contact.route = PeerRoute{};
        contact.learnedRoute = false; contact.routeUtc = 0;
        core_->learned.changed(millis());
        if (next.path.known)
          contact.route.learn(next.path.bytes, uint8_t((next.path.width - 1) << 6 | next.path.count));
        contact.routeAt = millis();
      }
      core_->repeaters[i].failures = 0;
    }
    if (changedTarget < 0 || identityChanged || pathChanged)
      core_->repeaters[i].due = millis();
  }
  core_->repeaterPolicy = candidate;
  snprintf(reply, capacity, "Saved/applied repeater policy; interval=%us discovery=%us; modem frequency unchanged",
           candidate.intervalSeconds, candidate.discoverySeconds);
}
const uint8_t *CommandBot::publicKey() const { return core_ ? core_->self_id.pub_key : nullptr; }
packet_engine::Fault CommandBot::composePacket(const packet_engine::ComposeRequest &request,
    const uint8_t *data, uint16_t length, uint8_t *output, uint16_t &capacity) {
  using namespace packet_engine;
  if (!core_ || !enabled_ || !radio_.queuedReady()) return Fault::Unavailable;
  const mesh::GroupChannel *channel = nullptr;
  if (request.kind == uint32_t(ComposeKind::Group)) {
    if (request.channel >= BotRadioPolicy::ChannelLimit ||
        !core_->policy.membership(request.channel).name[0]) return Fault::Unavailable;
    channel = &core_->channels[request.channel];
  }
  return composeOwnedPacket(core_->self_id, rtc_.getCurrentTime(), request, data, length, output, capacity, channel);
}
const CommandBot::Counters &CommandBot::counters() const {
  static const Counters empty;
  return core_ ? core_->stats : empty;
}
bool CommandBot::stageSource(const char *source, size_t size, uint32_t publication) {
  if (!core_ || core_->sourceResultReady ||
      !worker_.stage(source, size, publication)) {
    fault("Command staging busy/invalid source size"); return false;
  }
  return true;
}
bool CommandBot::stageSourceFile(size_t expectedSize, const uint8_t expectedSha256[32], uint32_t publication,
                                 const char *path) {
  if (!core_ || core_->sourceResultReady ||
      !worker_.stageFile(expectedSize, expectedSha256, publication, path)) {
    fault("Command file staging busy/invalid manifest"); return false;
  }
  return true;
}
bool CommandBot::activateStaged(uint32_t publication, BotWorker *validated) {
  if (!core_ || core_->collecting() || core_->sourceResultReady ||
      !worker_.activate(publication, validated)) {
    fault("Command activation busy"); return false;
  }
  return true;
}
bool CommandBot::removeWasm(uint32_t publication) {
  return core_ && !core_->collecting() && !core_->sourceResultReady && worker_.removeWasm(publication);
}
bool CommandBot::pollSourceResult(BotWorker::Result &result) {
  if (!core_ || !core_->sourceResultReady) return false;
  result = core_->sourceResult;
  core_->sourceResultReady = false;
  return true;
}
bool CommandBot::advertise(bool zeroHop) {
  if (!core_
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
      || core_->administratorBlocked
#endif
      || !radio_.queuedReady() || radio_.hasPendingWork() ||
      (core_->lastAdvert && uint32_t(millis() - core_->lastAdvert) < 900000)) {
    fault("Bot advert unavailable or rate limited"); return false;
  }
  auto *packet = core_->makeAdvert();
  if (!packet) return false;
  if (zeroHop) core_->sendZeroHop(packet);
  else {
    core_->routing.flood(*core_, packet, core_->routing.defaultScope(), core_->policy.pathWidth);
  }
  return true;
}
bool CommandBot::advertiseOwnerZeroHop() {
  if (!core_
#if defined(MESHCORE_HOST_BOT_SOURCE) && MESHCORE_HOST_BOT_SOURCE
      || core_->administratorBlocked || !sourceDeploymentReady()
#endif
      || !radio_.queuedReady() || radio_.hasPendingWork() ||
      core_->packets.getOutboundTotal()) {
    fault("Owner bot advert unavailable: radio or queue busy"); return false;
  }
  auto *packet = core_->makeAdvert(true);
  if (!packet) return false;
  core_->sendZeroHop(packet);
  return true;
}
} // namespace onchip
#endif
