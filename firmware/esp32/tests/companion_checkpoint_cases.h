// SPDX-License-Identifier: Apache-2.0
#include "AdvertChecks.h"
#include "CompanionPersistence.h"
#include "ScopedFS.h"
#include "FlushCheck.h"
#include "ContactStage.h"
#ifdef ONCHIP_CONTACT_RECOVERY_TEST
#include "CompanionCheckpoint.h"
namespace onchip {
static unsigned deferredChecks = 0;
static bool checksBusy = false;
AdvertChecks::Result checkAdvert(const uint8_t *message, size_t size, const uint8_t *signature) {
  if (checksBusy) return AdvertChecks::Busy;
  static AdvertChecks checks;
  const auto state = checks.request(message, size, signature, millis());
  if (state != AdvertChecks::Submitted) return state;
  // Complete the job now, but require a second dispatch to consume the result.
  ++deferredChecks;
  assert(checks.verifyNext());
  return AdvertChecks::Pending;
}
}
#endif

static void shared_advert_checks(Peer &peer) {
  using Checks = onchip::AdvertChecks;
  const auto raw = peer.advert();
  mesh::Packet packet{};
  assert(packet.readFrom(raw.data(), raw.size()));
  assert(packet.payload_len > 100);
  uint8_t message[36 + MAX_ADVERT_DATA_SIZE];
  memcpy(message, packet.payload, 36);
  memcpy(message + 36, packet.payload + 100, packet.payload_len - 100);
  auto *signature = packet.payload + 36;
  const size_t size = packet.payload_len - 64;
  Checks checks;
  const uint32_t start = UINT32_MAX - 100;
  const auto request = [&](uint32_t elapsed) {
    return checks.request(message, size, signature, start + elapsed);
  };
  assert(request(0) == Checks::Submitted);
  assert(request(10) == Checks::Pending);
  assert(checks.verifyNext() && !checks.verifyNext());
  assert(request(110) == Checks::Valid);
  for (auto *byte : {message, message + 32, message + 36, signature}) {
    *byte ^= 1;
    assert(request(120) == Checks::Submitted);
    assert(checks.verifyNext() && request(130) == Checks::Invalid);
    *byte ^= 1;
    assert(request(140) == Checks::Valid);
  }
  // An expired wait releases the packet without reusing an in-flight entry.
  Checks burst;
  for (unsigned i = 0; i < 8; ++i) {
    message[32] = i;
    assert(burst.request(message, size, signature, start) == Checks::Submitted);
  }
  assert(burst.request(message, size, signature, start + 1500) == Checks::Busy);
  message[32] = 8;
  assert(burst.request(message, size, signature, start + 1500) == Checks::Busy);
  assert(burst.verifyNext());
  assert(burst.request(message, size, signature, start + 1501) == Checks::Submitted);
}

static void coalesce_local_adverts(Peer &peer) {
  using Refresh = onchip::ContactRefresh;
  Refresh refresh;
  const auto wire = peer.advert();
  mesh::Packet packet{};
  assert(packet.readFrom(wire.data(), wire.size()));
  packet._localReflection = true;
  assert(!refresh.observe(packet, false));
  ++packet.payload[32]; // timestamp and signature differ between adverts
  ++packet.payload[36];
  assert(refresh.observe(packet, true));
  ++packet.payload[100];
  assert(!refresh.observe(packet, true));
  packet._localReflection = false;
  assert(!refresh.observe(packet, true));
  packet._localReflection = true;
  assert(!refresh.observe(packet, true));
  assert(!refresh.observe(packet, false)); // contact slot recycled
  unsigned long deadline = 0;
  const uint32_t start = UINT32_MAX - 100;
  Refresh::schedule(deadline, start, true);
  Refresh::schedule(deadline, start + 200, true);
  assert(deadline == uint32_t(start + Refresh::RefreshMs));
  Refresh::schedule(deadline, start + 300, false);
  Refresh::schedule(deadline, start + 400, true);
  assert(deadline == uint32_t(start + 300 + Refresh::NormalMs));
}

static void acknowledge_contact_snapshot() {
  struct Missing {
    int getBlobByKey(const uint8_t *, int, uint8_t *) { return 0; }
  } store;
  onchip::CompanionAdvertCache<3> live;
  uint8_t first[32]{1}, second[32]{2}, third[32]{3}, fourth[32]{4}, out[255];
  for (auto *key : {first, second, third}) assert(live.put(key, 32, first, 32));
  const auto saved = live;
  assert(live.put(first, 32, second, 32));
  live.forget(second);
  assert(live.put(fourth, 32, first, 32));
  live.acknowledge(saved);
  assert(live.get(store, first, 32, out) == 32 && !memcmp(out, second, 32));
  assert(live.get(store, fourth, 32, out) == 32 && !memcmp(out, first, 32));
  assert(!live.get(store, second, 32, out) && !live.get(store, third, 32, out));
}

static void contact_stage() {
  using namespace onchip::companion_persistence;
  namespace io = filesystem_test;
  const auto saved = io::files;
  ScopedFS fs(SPIFFS, "/companion");
  const char *primary = "/companion/contacts3", *previous = "/companion/contacts3-prev";
  const char *stage = "/companion/contacts3-writing";
  Bytes rows(256 * ContactBytes);
  auto save = [&]() {
    ContactStage<256> table;
    return table.write(rows.data(), rows.size()) == rows.size() && table.commit(fs);
  };
  assert(save() && save());
  const auto original = io::files.at(primary);
  assert(contactsCurrent(fs, 256));
  rows[156 * ContactBytes + 72] = 1;
  const auto before = io::bytesWritten;
  assert(save() && contactsCurrent(fs, 256));
  assert(io::bytesWritten - before == ContactBytes + 32);
  assert(io::files.at(previous) == original && !io::files.count(stage));
  assert(!memcmp(io::files.at(primary).data(), rows.data(), rows.size()));
  const auto good = io::files.at(primary);
  rows.back()++;
  // A failed fallback refresh must leave the primary untouched.
  io::writeLimit = 12;
  assert(!save() && fs.failed() && io::files.at(primary) == good && contactsCurrent(fs, 256));
  io::writeLimit = SIZE_MAX;
  fs.clearErrors();
  assert(save() && io::files.at(previous) == good && contactsCurrent(fs, 256));
  // A damaged or missing primary must never make the fallback writable.
  io::files.at(primary)[0] ^= 1;
  io::writeLimit = 0;
  assert(!save() && io::files.at(previous) == good);
  io::files.erase(primary);
  assert(!save() && io::files.at(previous) == good);
  io::writeLimit = SIZE_MAX;
  fs.clearErrors();
  assert(save() && io::files.at(previous) == good && contactsCurrent(fs, 256));
  // Detect corruption even when the write reports the requested size.
  const auto last = io::files.at(primary);
  rows[0]++;
  io::afterFlush = [] {
    if (io::files.at("/companion/contacts3")[0] == 1)
      io::files.at("/companion/contacts3")[1] ^= 1;
  };
  assert(!save() && io::files.at(previous) == last && !contactsCurrent(fs, 256));
  assert(contactsValid(fs, "/contacts3-prev", 256));
  io::afterFlush = nullptr;
  assert(save() && contactsCurrent(fs, 256));
  for (unsigned i = 0; i < 16; ++i) ++rows[i * ContactBytes];
  const auto full = io::bytesWritten;
  assert(save() && io::bytesWritten - full == rows.size() + 32);
  rows.resize(rows.size() - ContactBytes);
  assert(save() && contactsCurrent(fs, 256) && io::files.at(primary).size() == rows.size() + 32);
  io::files = saved;
}

static void saved_clients() {
  using namespace onchip;
  ScopedFS fs(SPIFFS, "/diagnostic");
  ClientACL acl;
  uint8_t key[32]{1};
  auto *admin = acl.putClient(mesh::Identity(key), PERM_ACL_ADMIN);
  ++key[0];
  auto *reader = acl.putClient(mesh::Identity(key), PERM_ACL_READ_ONLY);
  ++key[0];
  assert(acl.putClient(mesh::Identity(key), PERM_ACL_ADMIN, true));
  auto room = [](ClientInfo *c) { return c->isAdmin(); };
  bool (*filters[])(ClientInfo*) = {room, nullptr};
  for (auto filter : filters) {
    acl.save(&fs, filter);
    FlushCheck::Digest saved;
    assert(saved.read(fs, "/s_contacts") && saved.size == (filter ? 136 : 272));
    auto before = fs.revision();
    ++admin->last_activity;
    if (filter) ++reader->out_path[0];
    assert(FlushCheck::saveClients(fs, acl, filter, &saved));
    assert(FlushCheck::saveClients(fs, acl, filter, nullptr));
    assert(fs.revision() == before);
    ++admin->extra.room.sync_since;
    assert(FlushCheck::saveClients(fs, acl, filter, &saved));
    assert(fs.revision() != before);
    assert(saved.read(fs, "/s_contacts"));
    ++admin->out_path[0];
    filesystem_test::failOpen = true;
    assert(!FlushCheck::saveClients(fs, acl, filter, &saved));
    filesystem_test::failOpen = false;
    fs.clearErrors();
    filesystem_test::writeLimit = 4;
    assert(!FlushCheck::saveClients(fs, acl, filter, &saved));
    assert(fs.failed());
    fs.clearErrors();
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    assert(FlushCheck::saveClients(fs, acl, filter, &saved));
  }
  admin->permissions = 0;
  assert(FlushCheck::saveClients(fs, acl, room, nullptr));
  assert(fs.open("/s_contacts", "r").size() == 0);
  assert(fs.remove("/s_contacts"));
}

static void companion_checkpoint() {
  const auto oldMaxPathLength = filesystem_test::maxPathLength;
  filesystem_test::maxPathLength = 31; // ESP32 SPIFFS CONFIG_SPIFFS_OBJ_NAME_LEN=32 includes NUL.
  const auto records = identity_test::durable;
  const auto files = filesystem_test::files;
  {
    onchip::ScopedFS scoped(SPIFFS, "/diagnostic");
    filesystem_test::failOpen = true;
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.before-open-write")) errno = EIO;
    };
    assert(!scoped.open("/test", "w") && scoped.failed() && scoped.error() == EIO);
    filesystem_test::failOpen = false; filesystem_test::step = nullptr;
    scoped.clearErrors(); assert(!scoped.failed() && !scoped.error());
    auto file = scoped.open("/test", "w"); assert(file);
    filesystem_test::writeLimit = 0;
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.before-write")) errno = ENOSPC;
      if (!strcmp(phase, "file.after-close")) errno = EBADF;
    };
    const uint8_t byte = 1;
    assert(!file.write(&byte, 1) && scoped.failed() && scoped.error() == ENOSPC);
    file.close(); assert(scoped.error() == ENOSPC); // Cleanup cannot hide the write error.
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    filesystem_test::step = nullptr; scoped.clearErrors();
    file = scoped.open("/test", "w"); assert(file);
    errno = EIO; assert(file.write(&byte, 1) == 1 && !scoped.failed() && !scoped.error());
    filesystem_test::afterFlush = [] { errno = EIO; };
    file.flush(); assert(!scoped.failed() && scoped.error() == EIO);
    filesystem_test::afterFlush = nullptr; scoped.clearErrors();
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.after-close")) errno = ENOSPC;
    };
    file.close(); assert(!scoped.failed() && scoped.error() == ENOSPC);
    filesystem_test::step = nullptr; scoped.clearErrors();
    assert(!scoped.failed() && !scoped.error());
    assert(SPIFFS.remove("/diagnostic/test"));
  }
  assert(saveRoleProfile({7}) && saveBotEnabled(true) && saveAutomaticAdverts(false));
  beginClocks(RoleProfile(7));
  Peer caller; caller.rtc.setCurrentTime(1791700000);
  {
    // No signed advert for an app-only contact. Either saved filename
    // must still lead to normal validation, including after a role restart.
    const auto saved = filesystem_test::files;
    uint8_t first[8]{1}, second[8]{2}, third[8]{3}, fourth[8]{4};
    filesystem_test::files.clear();
    filesystem_test::files["/companion/bl/0100000000000000"] = {1};
    filesystem_test::files["//companion/bp/0200000000000000"] = {2};
    CompanionAdvertIndex<3> index;
    index.scan(SPIFFS);
    assert(index.mayHave(first) && index.mayHave(second) && !index.mayHave(third));
    index.note(third);
    assert(index.mayHave(third) && !index.mayHave(fourth));
    index.note(first);
    assert(!index.mayHave(fourth));
    index.note(fourth);
    assert(index.mayHave(fourth));
    filesystem_test::failOpen = true;
    index.scan(SPIFFS);
    filesystem_test::failOpen = false;
    assert(index.mayHave(third));
    filesystem_test::files = saved;
  }
  contact_stage();
  saved_clients();
  for (auto prefix : {"/room", "/repeater"}) {
    ScopedFS fs(SPIFFS, prefix);
    ClientACL acl;
    assert(acl.putClient(caller.self_id, PERM_ACL_ADMIN));
    acl.save(&fs);
  }
  shared_advert_checks(caller);
  coalesce_local_adverts(caller);
  acknowledge_contact_snapshot();
  Bytes lastAdvert;
  std::map<std::string, std::vector<uint8_t>> committed;
  {
    BetaFixture f(true);
    assert(f.action("role name companion Before failure").find("Saved") == 0);
    assert(f.action("role channel companion 1 4f7073 0102030405060708090a0b0c0d0e0f10").find("Saved") == 0);
    const auto preferences = filesystem_test::files.at("/companion/prefs.json");
    const auto channels = filesystem_test::files.at("/companion/channels2");
    const auto channel = f.action("role channel companion 1");
    for (size_t limit : {size_t(0), size_t(1)}) {
      filesystem_test::writeLimit = limit;
      assert(f.action("role name companion Failed write").find("Error:") == 0);
      assert(f.action("role channel companion 1 off").find("Error:") == 0);
      assert(filesystem_test::files.at("/companion/prefs.json") == preferences);
      assert(filesystem_test::files.at("/companion/channels2") == channels);
      assert(f.action("role name companion") == "Name: Before failure");
      assert(f.action("role channel companion 1") == channel);
    }
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    // The actual companion setter must send ERR, not OK, after a failed save.
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(companionSessions().port());
    assert(connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    const auto appCommand = [&](const Bytes &data) {
      Bytes request{'<', uint8_t(data.size()), 0};
      request.insert(request.end(), data.begin(), data.end());
      assert(send(fd, request.data(), request.size(), MSG_NOSIGNAL) == ssize_t(request.size()));
      Bytes response;
      for (unsigned tick = 0; tick < 100 && (response.size() < 3 ||
           response.size() < size_t(3 + response[1] + (unsigned(response[2]) << 8))); ++tick) {
        f.step(10); uint8_t buffer[512];
        const auto size = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (size > 0) response.insert(response.end(), buffer, buffer + size);
        else assert(size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
      }
      assert(response.size() >= 4 && response[0] == '>');
      // A contact notification can follow the reply in the same TCP read.
      const size_t end = 3 + response[1] + (unsigned(response[2]) << 8);
      assert(end <= response.size());
      return Bytes(response.begin() + 3, response.begin() + end);
    };
    filesystem_test::writeLimit = 0;
    assert(appCommand({8, 'A', 'p', 'p'}) == Bytes({1, 5})); // CMD_SET_ADVERT_NAME; file I/O error.
    assert(filesystem_test::files.at("/companion/prefs.json") == preferences);
    Bytes setChannel(2 + 32 + 16, 0); setChannel[0] = 32; setChannel[1] = 1;
    memcpy(setChannel.data() + 2, "Changed", 7);
    assert(appCommand(setChannel) == Bytes({1, 5}));
    assert(filesystem_test::files.at("/companion/channels2") == channels);
    assert(f.action("role channel companion 1") == channel);
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    assert(appCommand({8, 'A', 'p', 'p'}) == Bytes({0}));
    assert(f.action("role name companion") == "Name: App");
#ifdef ONCHIP_CONTACT_RECOVERY_TEST
    // The accepted import must survive verification backpressure. Reject
    // the next request until the first packet is available for export.
    const auto imported = caller.advert();
    Bytes request{18};
    request.insert(request.end(), imported.begin(), imported.end());
    const unsigned checks = onchip::deferredChecks;
    onchip::checksBusy = true;
    assert(appCommand(request) == Bytes({0}));
    assert(appCommand(request).front() == 1);
    assert(onchip::deferredChecks == checks);
    onchip::checksBusy = false;
    f.step(10);
    assert(onchip::deferredChecks == checks + 1);
    unsigned index = 0;
    uint8_t keyBytes[32]{}, advertBytes[255]{}, advertSize = 0;
    assert(companionContactAdvert(caller.self_id.pub_key, index, keyBytes, advertBytes, advertSize));
    assert(Bytes(advertBytes, advertBytes + advertSize) == imported);
#endif
    close(fd);
    const auto before = filesystem_test::files;
    lastAdvert = caller.advert();
    f.mux.received(lastAdvert.data(), lastAdvert.size(), -90, 5); f.step();
    assert(filesystem_test::files == before); // No signed-advert file or metadata write on reception.
    for (unsigned update = 1; update < 4; ++update) {
      timeMs += 60000; caller.rtc.setCurrentTime(1791700000 + update * 60);
      lastAdvert = caller.advert();
      f.mux.received(lastAdvert.data(), lastAdvert.size(), -90, 5); f.step();
      assert(filesystem_test::files == before);
      unsigned cursor = 0; uint8_t key[32]{}, raw[255]{}, size = 0;
      assert(companionContactAdvert(caller.self_id.pub_key, cursor, key, raw, size));
      assert(Bytes(raw, raw + size) == lastAdvert); // Export reads the pending latest version.
    }
    timeMs += 120000; f.step(1); // First dirty deadline, despite the repeated updates.
    assert(filesystem_test::files != before);
    committed = filesystem_test::files;
    f.step(100); assert(filesystem_test::files == committed);
    // A failed periodic write preserves the previous files and waits another300s.
    caller.rtc.setCurrentTime(1791700400); lastAdvert = caller.advert();
    f.mux.received(lastAdvert.data(), lastAdvert.size(), -90, 5); f.step();
    filesystem_test::writeLimit = 0; timeMs += 300000; f.step(1);
    const auto failed = filesystem_test::files;
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    f.step(100); assert(filesystem_test::files == failed);
    filesystem_test::writeLimit = 0;
    assert(!companionFlush()); // Failed explicit checkpoint identifies the affected native store.
    assert(!strcmp(runtimeFlushError(), "companion preferences"));
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    // Failure after the old blob moves aside still leaves its verified signed bytes recoverable.
    char prefix[17]; mesh::Utils::toHex(prefix, caller.self_id.pub_key, 8);
    const std::string primary = std::string("/companion/bl/") + prefix;
    const auto oldBlob = filesystem_test::files.at(primary);
    const std::string previous = std::string("/companion/bp/") + prefix;
    filesystem_test::files[previous] = oldBlob;
    // An unreadable primary must not displace a usable fallback.
    filesystem_test::failOpenPrefix = primary;
    onchip::ScopedFS primaryFiles(SPIFFS, "/companion");
    const std::string blobPath = std::string("/bl/") + prefix;
    assert(!onchip::companion_persistence::blobPut(primaryFiles, blobPath.c_str(), lastAdvert.data(), lastAdvert.size()));
    filesystem_test::failOpenPrefix.clear();
    assert(filesystem_test::files.at(primary) == oldBlob);
    assert(filesystem_test::files.at(previous) == oldBlob);
    filesystem_test::failReadAfterRename = true;
    // Keep the injected read failure on the advert through worker and final checks.
    filesystem_test::readLimitPrefix = "/companion/bl";
    MastAdmin::Reply reboot;
    f.management.admin().execute("reboot", reboot);
    assert(strstr(reboot.text, "Accepted reboot"));
    f.management.admin().acknowledged(reboot.ticket, true);
    f.step(70);
    assert(f.action("job").find("companion advert blob flush failed; reboot cancelled") != std::string::npos);
    filesystem_test::readLimitPrefix.clear();
    filesystem_test::readLimit = std::numeric_limits<size_t>::max();
    assert(filesystem_test::files.at(std::string("/companion/bp/") + prefix) == oldBlob);
    filesystem_test::files[primary].resize(3);
    onchip::ScopedFS companionFiles(SPIFFS, "/companion");
    uint8_t fallback[255]{};
    const std::string local = std::string("/bl/") + prefix;
    const auto recovered = onchip::companion_persistence::blobGet(companionFiles, local.c_str(), fallback);
    assert(Bytes(fallback, fallback + recovered) == oldBlob);
    static unsigned contactWrites = 0;
    contactWrites = 0;
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.before-write") && filesystem_test::files.count("/companion/contacts3-writing"))
        ++contactWrites;
    };
    assert(companionFlush()); // Explicit force updates an existing 30-character blob path.
    filesystem_test::step = nullptr;
    assert(filesystem_test::files.at(primary) == lastAdvert);
    const auto metadata = filesystem_test::files.at("/companion/contacts3");
    assert(contactWrites && contactWrites <= (metadata.size() + 511) / 512);
    // A clean checkpoint must not rewrite the same files. Dirty the
    // contact again before testing the metadata failure path.
    static unsigned opened = 0;
    opened = 0;
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.before-open-write")) ++opened;
    };
    assert(companionFlush() && opened == 0);
    filesystem_test::step = nullptr;
    // The worker verifies clean state. The final pass must not reopen
    // contact files on dispatch or lose changes made after verification.
    assert(flushRuntimeState());
    assert(!runtimeFlushReady());
    assert(runtimeFlushReady());
    auto clean = ScopedFS::revision();
    filesystem_test::failOpenPrefix = "/companion/";
    assert(flushRuntimeState());
    assert(ScopedFS::revision() == clean);
    filesystem_test::failOpenPrefix.clear();
    // The shared radio stores its own profile. Reflecting a retune into
    // the three roles must not rewrite any of their preference files.
    const auto initial = f.mux.currentConfiguration();
    auto changed = initial;
    changed.sf = 8;
    changed.bw_hz = 500000;
    assert(f.mux.applyMastConfiguration(changed, false));
    f.step(3);
    assert(!runtimeFlushReady() && runtimeFlushReady());
    assert(flushRuntimeState());
    assert(ScopedFS::revision() == clean);
    assert(f.mux.currentConfiguration().sf == 8);
    // A stale role setting must still be repaired during the retune.
    auto &roomPrefs = filesystem_test::files.at("/room/prefs.json");
    char roomName[32]{};
    assert(nativeRoleName(Role::Room, roomName) && roomName[0]);
    const auto first = std::string(roomPrefs.begin(), roomPrefs.end()).find(roomName);
    assert(first != std::string::npos);
    const auto expected = roomPrefs.at(first);
    roomPrefs[first] ^= 1;
    assert(!runtimeFlushReady() && runtimeFlushReady());
    assert(flushRuntimeState() && ScopedFS::revision() != clean);
    const auto &repaired = filesystem_test::files.at("/room/prefs.json");
    assert(repaired.at(first) == expected);
    assert(f.mux.applyMastConfiguration(initial, false));
    f.step(3);
    // An intervening file operation invalidates the earlier readback.
    assert(!runtimeFlushReady());
    assert(runtimeFlushReady());
    onchip::ScopedFS companionFS(SPIFFS, "/companion");
    assert(companionFS.remove("/contacts3"));
    assert(flushRuntimeState());
    assert(filesystem_test::files.at("/companion/contacts3") == metadata);
    assert(!runtimeFlushReady());
    assert(runtimeFlushReady());
    caller.rtc.setCurrentTime(1791700500); lastAdvert = caller.advert();
    f.mux.received(lastAdvert.data(), lastAdvert.size(), -90, 5); f.step();
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.before-write") && filesystem_test::files.count("/companion/contacts3-writing")) {
        filesystem_test::writeLimit = 17; errno = EIO;
      }
    };
    assert(!flushRuntimeState());
    assert(!strcmp(runtimeFlushError(), "companion contact metadata errno=5"));
    assert(filesystem_test::files.at("/companion/contacts3") == metadata);
    filesystem_test::step = nullptr;
    filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
    assert(companionFlush());
#ifdef ONCHIP_CONTACT_RECOVERY_TEST
    // Change the live table during each worker write. Save the first edit
    // off dispatch and leave the second for the final check.
    {
      struct EditingHost : DataStoreHost {
        ContactInfo row{};
        bool getContactForSave(uint32_t i, ContactInfo &out) override {
          if (i) return false;
          out = row;
          return true;
        }
        bool onContactLoaded(const ContactInfo &) override { return false; }
        bool onChannelLoaded(uint8_t, const ChannelDetails &) override { return false; }
        bool getChannelForSave(uint8_t, ChannelDetails &) override { return false; }
      };
      static EditingHost host;
      static unsigned long deadline;
      deadline = 1;
      host.row.name[0] = 'A';
      auto original = filesystem_test::files;
      filesystem_test::step = [](const char *phase) {
        if (!strcmp(phase, "file.after-open-write") && filesystem_test::files.count("/companion/contacts3-writing")) {
          ++host.row.name[0];
          deadline = 1234;
        }
      };
      onchip::CompanionCheckpoint<1> checkpoint;
      onchip::CompanionAdvertCache<1> pending;
      assert(checkpoint.prepareFlush(host, pending, deadline, [](const ContactInfo &) { return true; }, true));
      filesystem_test::step = nullptr;
      assert(filesystem_test::files.at("/companion/contacts3-prev")[32] == 'A');
      assert(filesystem_test::files.at("/companion/contacts3")[32] == 'B');
      assert(host.row.name[0] == 'C' && deadline == 1234);
      // If the initial snapshot was clean, a refresh during readback
      // still gets one worker pass. A later edit must remain pending.
      const auto include = [](const ContactInfo &) { return true; };
      deadline = 0;
      assert(checkpoint.prepareFlush(host, pending, deadline, include, true));
      deadline = 999;
      assert(checkpoint.prepareFlush(host, pending, deadline, include, false));
      assert(filesystem_test::files.at("/companion/contacts3")[32] == 'C' && !deadline);
      host.row.name[0] = 'D';
      deadline = 1000;
      assert(checkpoint.prepareFlush(host, pending, deadline, include, false));
      assert(filesystem_test::files.at("/companion/contacts3")[32] == 'C' && deadline == 1000);
      filesystem_test::files = original;
    }
#endif
    // Only successful advert writes buy more time for a manual save.
    struct Writer {
      bool ok = true;
      bool putBlobByKey(const uint8_t *, int, const uint8_t *, int) { return ok; }
    } writer;
    onchip::CompanionAdvertCache<1> batch;
    assert(batch.put(caller.self_id.pub_key, 32, lastAdvert.data(), lastAdvert.size()));
    auto &admin = f.management.admin();
    MastAdmin::Reply webSpace, radioSpace;
    admin.execute("storage status", webSpace, 0, MastAdmin::Transport::AuthenticatedWeb);
    admin.execute("storage status", radioSpace, 0, MastAdmin::Transport::NativeEncrypted);
    assert(webSpace.spaceBlock && webSpace.block && webSpace.block == radioSpace.block);
    strcpy(radioSpace.text, "af|");
    assert(admin.pollBlock(radioSpace) && !radioSpace.block);
    assert(admin.pollBlock(webSpace) && !webSpace.block);
    assert(std::string(webSpace.text).find("Filesystem used=") == 0);
    assert(std::string(radioSpace.text) == "af|" + std::string(webSpace.text));
    admin.execute("storage status", webSpace);
    auto abandoned = webSpace.block;
    admin.loop();
    admin.execute("storage status", webSpace);
    assert(webSpace.block && webSpace.block != abandoned && admin.pollBlock(webSpace));
    const auto timedRequest = [&](const char *cmd) {
      MastAdmin::Reply reply;
      admin.execute(cmd, reply);
      assert(reply.ticket);
      admin.acknowledged(reply.ticket, true);
      timeMs += 20000;
      assert(batch.writeTo(writer) == writer.ok);
      admin.loop();
      assert(f.action("job").find("Saving contacts") == 0);
      timeMs += 15000;
      admin.loop();
      return f.action("job");
    };
    assert(timedRequest("state save") == "State saved");
    const auto timing = f.action("stats save");
    assert(timing.find("save_ms total=15000 ") == 0);
    assert(timing.find("verify=15000 final=0 count=0") != std::string::npos);
    assert(f.action("stats save") == timing);
    writer.ok = false;
    assert(timedRequest("state save").find("Error: effect timed out") == 0);
    writer.ok = true;
    assert(batch.writeTo(writer));
    admin.loop();
    assert(f.action("job").find("Error: effect timed out") == 0);
    assert(runtimeFlushReady()); // Drain the completed readback after timeout.
    assert(timedRequest("reboot").find("Error: effect timed out") == 0);
    assert(runtimeFlushReady());
    committed = filesystem_test::files;
    for (const auto &entry : committed)
      assert(entry.first.size() <= 31 && entry.first.rfind("/companion/bp/", 0) != 0);
  }
  {
    BetaFixture restarted(true);
    assert(restarted.action("role name companion") == "Name: App");
    assert(restarted.action("role channel companion 1").find("name=Ops ") != std::string::npos);
    unsigned cursor = 0; uint8_t key[32]{}, raw[255]{}, size = 0;
    assert(companionContactAdvert(caller.self_id.pub_key, cursor, key, raw, size));
    assert(Bytes(raw, raw + size) == lastAdvert);
    restarted.bot.setContactLookup(uncachedCompanionAdvert);
    const auto request = caller.command(restarted.bot.publicKey(), "!ping");
    restarted.mux.received(request.data(), request.size(), -90, 5); restarted.step(300);
    assert(caller.replies(restarted.bot.publicKey(), restarted.radio) == std::vector<std::string>{"Pong"});
    // A warm lookup skips the signed file. A direct export must still read it.
    static unsigned reads;
    reads = 0;
    filesystem_test::step = [](const char *phase) {
      if (!strcmp(phase, "file.before-open-read")) ++reads;
    };
    cursor = 0;
    assert(!uncachedCompanionAdvert(caller.self_id.pub_key, cursor, key, raw, size));
    assert(reads == 0);
    cursor = 0;
    assert(companionContactAdvert(caller.self_id.pub_key, cursor, key, raw, size));
    filesystem_test::step = nullptr;
    assert(reads > 0 && Bytes(raw, raw + size) == lastAdvert);
  }
  // A truncated primary metadata file cannot hide the previous complete record set.
  filesystem_test::files = committed;
  filesystem_test::files["/companion/prefs.json"] = {' ', ' '};
  filesystem_test::files["/companion/channels2"].resize(3);
  for (auto &entry : filesystem_test::files)
    if (entry.first == "/companion/contacts3") entry.second.resize(3);
  {
    BetaFixture restarted(true);
    assert(restarted.action("role name companion") == "Name: App");
    assert(restarted.action("role channel companion 1").find("name=Ops ") != std::string::npos);
    unsigned cursor = 0; uint8_t key[32]{}, raw[255]{}, size = 0;
    assert(companionContactAdvert(caller.self_id.pub_key, cursor, key, raw, size));
    mesh::Packet packet{}; assert(packet.readFrom(raw, size));
    assert(!memcmp(packet.payload, caller.self_id.pub_key, 32));
    restarted.bot.setContactLookup(uncachedCompanionAdvert);
    const auto request = caller.command(restarted.bot.publicKey(), "!ping");
    restarted.mux.received(request.data(), request.size(), -90, 5); restarted.step(300);
    assert(caller.replies(restarted.bot.publicKey(), restarted.radio) == std::vector<std::string>{"Pong"});
  }
  // SPIFFS can open the missing primary as a directory between renames.
  filesystem_test::files = committed;
  filesystem_test::missingReadsOpenDirectory = true;
  filesystem_test::files.erase("/companion/contacts3");
  filesystem_test::files.erase("/companion/prefs.json");
  filesystem_test::files.erase("/companion/channels2");
  {
    BetaFixture restarted(true);
    assert(restarted.action("role name companion") == "Name: App");
    assert(restarted.action("role channel companion 1").find("name=Ops ") != std::string::npos);
    unsigned cursor = 0; uint8_t key[32]{}, raw[255]{}, size = 0;
    assert(companionContactAdvert(caller.self_id.pub_key, cursor, key, raw, size));
    assert(companionFlush());
    assert(filesystem_test::files.at("/companion/contacts3").size() > 32);
  }
  filesystem_test::missingReadsOpenDirectory = false;
  // A rolled-back application can legitimately clear legacy metadata; never resurrect its previous contacts.
  filesystem_test::files = committed;
  filesystem_test::files["/companion/contacts3"].clear();
  filesystem_test::files["/companion/channels2"].clear();
  {
    BetaFixture restarted(true);
    unsigned cursor = 0; uint8_t key[32]{}, raw[255]{}, size = 0;
    assert(!companionContactAdvert(caller.self_id.pub_key, cursor, key, raw, size));
    assert(restarted.action("role channel companion 1").find("name=off ") != std::string::npos);
  }
  identity_test::durable = records; filesystem_test::files = files;
  filesystem_test::maxPathLength = oldMaxPathLength;
  assert(reloadAutomaticAdverts());
  puts("PASS companion checkpoint: latest pending signed export without per-advert writes, first-dirty300s bounded checkpoint, idle suppression, failed-write retry, flush errno and reset, forced flush, full restart DM and corrupt primary fallback");
}
