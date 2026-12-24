// SPDX-License-Identifier: Apache-2.0
#pragma once
#ifdef NRF52_PLATFORM
#include "PineAdmin.h"
#else
#if defined(MESHCORE_MAST_ADMIN) && MESHCORE_MAST_ADMIN
#include "LocalRadio.h"
#include "RoleProfile.h"
#include "MastSource.h"
#include "CheckpointTask.h"

namespace onchip {
class Management;
class MastAdmin {
public:
  static constexpr size_t TextLimit = 162;
  static constexpr unsigned ACLSlots = 5;
  static constexpr unsigned LegacyReplaySlots = 4;
  static constexpr unsigned ExtraReplaySlots = ACLSlots + 1;
  static constexpr unsigned ReplaySlots = LegacyReplaySlots + ExtraReplaySlots;
  static constexpr unsigned SessionSlots = ACLSlots + 2;
  enum class Transport { Other, NativeEncrypted, AuthenticatedWeb };
  struct Reply {
    char text[TextLimit + 1]{};
    uint32_t ticket = 0, block = 0;
    bool packetBlock = false, spaceBlock = false;
  };
  struct WifiCredentials {
    char ssid[33]{}, password[65]{};
  };
  bool begin(WifiKissMultiplexer &mux, uint8_t appliedMask, ProfileJournal &journal,
             Management &management);
  void execute(const char *command, Reply &reply, uint32_t invokingBotJob = 0,
               Transport transport = Transport::Other, const uint8_t *nativeSender = nullptr,
               size_t replyCapacity = TextLimit + 1);
  // One volatile receive window per authenticated radio session.
  struct Window {
    TransferBlock block;
    uint8_t key[8]{};
    uint8_t lengths[TransferCells]{};
    static constexpr uint8_t PackedPart = 0xb1;
    bool part(const uint8_t *data, size_t size);
  };
  void bulk(const char *text, Reply &reply, Window *window = nullptr, const uint8_t *sender = nullptr);
  bool pollBlock(Reply &reply);
  void acknowledged(uint32_t ticket, bool transmitted);
  void loop();
  static bool loadWifi(WifiCredentials &credentials, bool &present);
  static bool loadWifiEnabled(bool &enabled);
  static constexpr size_t OwnerInfoLimit = 119;
  bool ownerInfo(char *text, size_t size) const;
  bool trusted(const uint8_t key[32]) const;
  bool compiledTrusted(const uint8_t key[32]) const;
  bool ready() const { return ready_; }
  bool cancelled(uint32_t ticket) const { return ticket && ticket == cancelledTicket_; }
  // RF requests wait for durable admission before creating a session or executing.
  uint32_t startTimestamp(const uint8_t key[32], uint32_t timestamp);
  bool pollTimestamp(uint32_t ticket, bool &accepted);
  bool savingTimestamp() const { return timestampClaimed_ || timestampWriter_.busy(); }
  void abandonTimestamp(uint32_t ticket) {
    if (ticket == timestampTicket_) timestampClaimed_ = false;
  }
  uint32_t lastTimestamp(const uint8_t key[32]) const;
  static bool passwordMatches(const char *password);
  const char *outcome() const { return outcome_; }
  void stop();
  static MastAdmin *service();

private:
  struct Settings {
    uint32_t version = 1;
    WifiCredentials wifi;
    uint8_t wifiSet = 0, trustedSet = 0, reserved[2]{};
    uint8_t trustedKey[32]{};
  } settings_;
  struct Replay {
    uint32_t version = 1;
    struct Peer { uint8_t key[32]{}; uint32_t timestamp = 0; } peers[LegacyReplaySlots];
  } replay_;
  struct ExtraReplay {
    uint32_t version = 1;
    Replay::Peer peers[ExtraReplaySlots];
    uint8_t digest[32]{};
  } extraReplay_;
  struct OwnerReplay { uint32_t version = 1; Replay::Peer peer; } ownerReplay_;
  struct TimestampWrite {
    Replay replay;
    ExtraReplay extra;
    OwnerReplay owner;
    bool write();
  };
  CheckpointTask<TimestampWrite> timestampWriter_;
  bool prepareTimestamp(TimestampWrite &next, const uint8_t key[32], uint32_t timestamp);
  uint32_t timestampTicket_ = 0;
  bool timestampClaimed_ = false;
  void applyTimestamp(const TimestampWrite &update, bool ok);
  void finishTimestamp(bool wait);
  struct ACL {
    uint32_t version = 1;
    struct Entry { uint8_t key[32]{}, permissions = 0; } entries[ACLSlots];
    uint8_t reserved[3]{}, digest[32]{};
  } acl_;
  static_assert(sizeof(Settings) == 140 && sizeof(Replay) == 148 && sizeof(OwnerReplay) == 40,
                "Legacy mast administration records require explicit migration");
  static_assert(sizeof(ACL) == 204 && sizeof(ExtraReplay) == 252,
                "Management ACL/replay record layout changed");
  bool aclReady_ = false;
  bool ready_ = false;
  MastSource source_;
  struct Space {
    size_t total = 0, used = 0;
    bool write();
  } space_;
  CheckpointTask<Space> spaceReader_;
  uint32_t spaceSequence_ = 0;
  void finishSpace(bool wait);
  WifiKissMultiplexer *mux_ = nullptr;
  Management *management_ = nullptr;
  ProfileJournal *journal_ = nullptr;
  uint8_t appliedMask_ = 0;
  enum class Effect { None, Reboot, ForceReboot, Save, StorageCheck, Wifi, Radio, Temporary, CAD, Interference, Airtime, Controls } effect_ = Effect::None;
  uint32_t ticket_ = 0, nextTicket_ = 0, admittedAt_ = 0, readyAt_ = 0;
  uint32_t savedAdverts_ = 0;
  uint32_t forceRestartTicket_ = 0;
  uint32_t cancelledTicket_ = 0;
  bool armed_ = false, temporary_ = false, restartWaiting_ = false;
  uint32_t duration_ = 0, restoreAt_ = 0;
  RadioConfig nextRadio_{};
  bool nextCAD_ = true;
  uint8_t nextInterference_ = 0;
  float nextAirtime_ = 1;
  uint16_t nextAGCSeconds_ = 30;
  bool nextRxConfigured_ = false, nextRxBoost_ = false;
  char outcome_[80] = "idle";
  bool reserve(Effect effect, Reply &reply);
  void roleCommand(char *command, Reply &reply, Transport transport,
                   const uint8_t *nativeSender, uint32_t invokingBotJob);
  void keyCommand(const char *command, Reply &reply, Transport transport);
  void passwordCommand(const char *argument, Reply &reply, Transport transport);
  void wifiCommand(char *command, Reply &reply, Transport transport, uint32_t invokingBotJob);
  void preferenceCommand(char *command, Reply &reply, Transport transport, uint32_t invokingBotJob);
  void statsCommand(const char *topic, Reply &reply);
  void setupCommand(const char *command, Reply &reply);
  void helpCommand(const char *argument, Reply &reply);
  void serviceScheduledRestart();
  void rolesCommand(const char *argument, Reply &reply);
  static bool validACL(const ACL &acl);
  static bool configurationRecord(const char *key, void *data, size_t size, bool write, bool &present);
  friend bool mastRecord(const char *key, void *data, size_t size, bool write, bool &present);
  static bool validExtraReplay(const ExtraReplay &replay);
  bool loadReplay();
  static bool saveReplay(const Replay &replay, const ExtraReplay &extra);
#if defined(MESHCORE_MAST_WEB_TEST)
  friend struct MastReplayStorageTest;
#endif
  void aclCommand(char *command, Reply &reply);
};
// Flushes state, then arms the existing forced restart after delayMs. Blocks the caller
// (the network task) until the flush finishes; false when no restart was scheduled.
bool cloudRoomScheduleRestart(uint32_t delayMs);
#if defined(MESHCORE_MAST_WEB_TEST)
void setScheduledRestartFlushForTest(bool (*flush)());
#endif
} // namespace onchip
#endif
#endif
