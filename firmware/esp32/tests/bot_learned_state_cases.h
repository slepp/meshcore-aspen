// SPDX-License-Identifier: Apache-2.0
static void native_learned_state() {
  const auto initialFiles = filesystem_test::files;
  const auto initialRecords = identity_test::durable;
  assert(saveBotEnabled(true) && saveBotRadioPolicy({}));
  const auto clock = [](uint32_t epoch) {
    beginClocks(); beginNetworkClock(true); receiveNetworkTime(epoch); loopClocks();
    uint32_t first, last; assert(trustedNetworkTime(first, last));
  };
  constexpr uint32_t epoch = 1791700000;
  clock(epoch);
  Peer peer;
  std::map<std::string, std::vector<uint8_t>> checkpoint;
  uint8_t owner[32]{};
  {
    Fixture f; f.start(); f.learn(peer);
    memcpy(owner, f.bot.publicKey(), 32);
    f.deliver(peer.pathReturn(owner, 2, {0x12, 0x34})); f.step();
    assert(contact_recovery_test::status(f).find("routed=1") != std::string::npos);
    assert(contact_recovery_test::status(f).find("dirty=1") != std::string::npos);
    timeMs += BotLearnedState::CheckpointMs; f.step(1);
    assert(contact_recovery_test::status(f).find("dirty=0") != std::string::npos);
    checkpoint = filesystem_test::files;
    f.step(100); assert(filesystem_test::files == checkpoint);
    f.bot.stop();
  }
  // Keep an idle sender when a new advert can use an empty slot.
  {
    Fixture f; f.start();
    Peer visitor;
    peer.rtc.tick();
    f.learn(peer);
    for (unsigned i = 0; i < 6; ++i) {
      Peer other; f.learn(other);
    }
    assert(contact_recovery_test::status(f).find("Contacts=7/16") == 0);
    f.deliver(peer.pathReturn(owner, 1, {})); f.step();
    timeMs += 86 * 60000; f.step();
    assert(contact_recovery_test::status(f).find("Contacts=7/16 observed=7 routed=1") == 0);
    f.learn(visitor);
    const auto admitted = contact_recovery_test::status(f);
    f.radio.sent.clear();
    f.deliver(peer.command(owner, "!ping", 1, {}, false)); f.step(120);
    bool ack = false;
    for (const auto &wire : f.radio.sent) {
      mesh::Packet packet;
      assert(packet.readFrom(wire.data(), wire.size()));
      if (packet.getPayloadType() == PAYLOAD_TYPE_ACK) ack = true;
    }
    const auto replies = peer.replies(owner, f.radio);
    if (!ack || replies.empty())
      fprintf(stderr, "After visitor advert: %s ACK=%d replies=%zu\n", admitted.c_str(), ack, replies.size());
    assert(admitted.find("Contacts=8/16 observed=8 routed=1") == 0);
    assert(ack && replies == std::vector<std::string>{"Pong"});
    f.bot.stop();
  }
  // Recreate the process with exactly the periodic checkpoint; no companion authority or new advert.
  filesystem_test::files = checkpoint; timeMs = 1000; clock(epoch + 350);
  {
    Fixture f; f.start();
    assert(!memcmp(owner, f.bot.publicKey(), 32));
    assert(contact_recovery_test::status(f).find("Contacts=1/16 observed=0 routed=1") == 0);
    assert(f.command(peer, "!ping") == "Pong");
    assert(contact_recovery_test::status(f).find("observed=0") != std::string::npos);
    f.bot.stop();
  }
  // An unknown boot clock cannot renew receipt age or expose a cached path.
  filesystem_test::files = checkpoint; timeMs = 1000; beginClocks();
  {
    Fixture f; f.start();
    assert(contact_recovery_test::status(f).find("Contacts=0/16") == 0);
    f.deliver(peer.command(owner, "!ping")); f.step();
    assert(peer.replies(owner, f.radio).empty());
    clock(epoch + 400); f.step();
    assert(contact_recovery_test::status(f).find("Contacts=1/16 observed=0 routed=1") == 0);
    assert(f.command(peer, "!ping") == "Pong");
    f.bot.stop();
  }
  // UTC may arrive after the last dispatch, just before a restart.
  filesystem_test::files = checkpoint; timeMs = 1000; beginClocks();
  {
    Fixture f; f.start(); Peer visitor; f.learn(visitor);
    assert(f.bot.learnedClockWait() && f.bot.flushLearnedState());
    assert(filesystem_test::files == checkpoint);
    clock(epoch + 400);
    assert(f.bot.flushLearnedState() && !f.bot.learnedClockWait());
    assert(contact_recovery_test::status(f).find("dirty=0") != std::string::npos);
    f.bot.stop();
  }
  {
    Fixture f; f.start();
    assert(contact_recovery_test::status(f).find("Contacts=2/16 observed=0") == 0);
    f.bot.stop();
  }
  const auto restart = [&](uint32_t utc, const char *expected) {
    filesystem_test::files = checkpoint; timeMs = 1000; clock(utc);
    Fixture f; f.start();
    assert(contact_recovery_test::status(f).find(expected) == 0);
    f.bot.stop();
  };
  restart(epoch - 100, "Contacts=0/16");
  restart(epoch + 1000, "Contacts=1/16 observed=0 routed=1");
  restart(epoch + BotLearnedState::ContactSeconds + 1000, "Contacts=0/16");
  filesystem_test::files = checkpoint; timeMs = 1000; clock(epoch + 1000);
  {
    Fixture f; f.start(); Peer caller; f.learn(caller);
    BotMeshPolicy policy; assert(loadBotMeshPolicy(policy));
    memcpy(policy.destinations[0], peer.self_id.pub_key, 32); assert(f.bot.setMeshPolicy(policy));
    char key[65]; for (unsigned i = 0; i < 32; ++i) snprintf(key + 2 * i, 3, "%02x", peer.self_id.pub_key[i]);
    const auto source = std::string("function send_cached() return mesh.send(mesh.compose{to='") + key + "',text='stale'}) end";
    BotWorker::Result result;
    assert(f.bot.stageSource(source.data(), source.size())); f.step();
    assert(f.bot.pollSourceResult(result) && result.ok && f.bot.activateStaged()); f.step();
    assert(f.bot.pollSourceResult(result) && result.ok);
    assert(f.command(caller, "!send_cached").find("fresh authenticated direct route") != std::string::npos);
    assert(peer.replies(f.bot.publicKey(), f.radio).empty());
    f.bot.stop();
    memset(policy.destinations[0], 0, 32); assert(saveBotMeshPolicy(policy));
  }

  // A new PHY retains the public signed identity, but discards the old bot's route.
  for (auto &entry : checkpoint) if (entry.first.find("/command-bot/learned-") == 0) {
    auto *snapshot = reinterpret_cast<BotLearnedState::Snapshot *>(entry.second.data());
    snapshot->frequency += 1000000;
    mesh::Utils::sha256(snapshot->digest, 32, entry.second.data(), offsetof(BotLearnedState::Snapshot, digest));
  }
  restart(epoch + 350, "Contacts=1/16 observed=0 routed=0");
  // Rehashing an invalid signature must not make it a contact.
  for (auto &entry : checkpoint) if (entry.first.find("/command-bot/learned-") == 0) {
    auto *snapshot = reinterpret_cast<BotLearnedState::Snapshot *>(entry.second.data());
    snapshot->entries[0].advert[snapshot->entries[0].advertSize - 1] ^= 1;
    mesh::Utils::sha256(snapshot->digest, 32, entry.second.data(), offsetof(BotLearnedState::Snapshot, digest));
  }
  restart(epoch + 350, "Contacts=0/16");
  // A future receipt must not cause the same bad signature to be checked on every tick.
  Peer current, future;
  for (auto &entry : checkpoint) if (entry.first.find("/command-bot/learned-") == 0) {
    auto *snapshot = reinterpret_cast<BotLearnedState::Snapshot *>(entry.second.data());
    auto add = [&](unsigned index, Peer &sender, uint32_t accepted) {
      auto &record = snapshot->entries[index];
      const auto advert = sender.advert();
      assert(advert.size() <= sizeof(record.advert));
      memcpy(record.key, sender.self_id.pub_key, 32);
      memcpy(record.advert, advert.data(), advert.size());
      record.advertSize = advert.size();
      record.acceptedUtc = accepted;
    };
    add(1, current, epoch);
    add(2, future, epoch + 900);
    mesh::Utils::sha256(snapshot->digest, 32, entry.second.data(), offsetof(BotLearnedState::Snapshot, digest));
  }
  filesystem_test::files = checkpoint; timeMs = 1000; beginClocks();
  {
    Fixture f; f.start(); clock(epoch + 350); f.step(1);
    const auto first = contact_recovery_test::status(f);
    f.step(10);
    const auto waiting = contact_recovery_test::status(f);
    assert(waiting.find("Contacts=1/16") == 0 && waiting.find("clock-wait=1") != std::string::npos);
    assert(waiting.substr(waiting.find("bad-cache=")) == "bad-cache=1");
    assert(first.find("Contacts=0/16") == 0);
    clock(epoch + 901); f.step();
    const auto ready = contact_recovery_test::status(f);
    assert(ready.find("Contacts=2/16") == 0 && ready.find("clock-wait=0") != std::string::npos);
    f.bot.stop();
  }
  filesystem_test::files = initialFiles; identity_test::durable = initialRecords; beginClocks();
  puts("PASS learned contacts: 300s checkpoint, clean write suppression, encrypted DM after restart without companion/new advert, trusted UTC quarantine/rollback/expiry, PHY route fencing and signature revalidation");
}
static void learned_state_storage() {
  const auto files = filesystem_test::files;
  filesystem_test::files.clear();
  // Timestamp-only local refreshes coalesce. Neither a steady stream of
  // repeats nor a later route change can move the deadline into the future.
  {
    const uint32_t start = UINT32_MAX - 200;
    BotLearnedState soft;
    assert(soft.wait(start) == UINT32_MAX);
    soft.changed(start, true);
    soft.changed(start + 1000, true);
    assert(soft.wait(start + 1000) == ContactRefresh::RefreshMs - 1000);
    soft.changed(start + 2000);
    assert(soft.wait(start + 2000) == BotLearnedState::CheckpointMs);
    soft.changed(start + 3000, true);
    assert(soft.wait(start + 3000) == BotLearnedState::CheckpointMs - 1000);
    BotLearnedState late;
    late.changed(start, true);
    late.changed(start + ContactRefresh::RefreshMs - 1);
    assert(late.wait(start + ContactRefresh::RefreshMs - 1) == 1);
  }
  uint8_t owner[32]{1}; BotLearnedState cache;
  using Save = BotLearnedState::Save;
  cache.load(owner); cache.changed(1000);
  assert(cache.save(1000 + BotLearnedState::CheckpointMs - 1, Save::Periodic) && cache.dirty);
  assert(filesystem_test::files.empty());
  const auto due = 1000 + BotLearnedState::CheckpointMs;
  assert(cache.wait(due, true) == 30000 && cache.wait(due + 30000, true) == 0);
  assert(cache.save(1000 + BotLearnedState::CheckpointMs, Save::Periodic) && !cache.dirty);
  const auto first = filesystem_test::files;
  cache.data.entries[0].acceptedUtc = 10; cache.changed(400000);
  filesystem_test::writeLimit = 0;
  assert(!cache.save(400000, Save::Flush) && cache.dirty && cache.failed);
  assert(filesystem_test::files.at("/command-bot/learned-0") == first.at("/command-bot/learned-0"));
  filesystem_test::writeLimit = std::numeric_limits<size_t>::max();
  assert(cache.save(400001, Save::Periodic) && cache.dirty); // bounded retry, no tight write loop
  assert(cache.save(400002, Save::Prepare) && !cache.dirty);
  assert(cache.writes == 2 && filesystem_test::files.count("/command-bot/learned-1"));
  assert(filesystem_test::files.size() == 2);
  cache.changed(700001);
  filesystem_test::writeLimit = 48;
  assert(!cache.save(700002, Save::Flush));
  filesystem_test::writeLimit = SIZE_MAX;
  BotLearnedState interrupted; interrupted.load(owner);
  assert(interrupted.data.sequence == 3 && interrupted.data.entries[0].acceptedUtc == 10);
  filesystem_test::files["/command-bot/learned-0"] = first.at("/command-bot/learned-0");
  filesystem_test::files["/command-bot/learned-1"].resize(7);
  BotLearnedState restored; restored.load(owner);
  assert(restored.rejected == 1 && restored.data.sequence == 1);
  owner[0] = 2; restored.load(owner);
  assert(restored.rejected == 2 && restored.data.sequence == 0);
  filesystem_test::files = files;
  printf("PASS learned snapshot: %zu bytes, two-slot interrupted-write recovery, failed-write retry and identity binding\n", sizeof(BotLearnedState::Snapshot));
}
static void native_find_path_queue() {
  const auto files = filesystem_test::files;
  const auto records = identity_test::durable;
  assert(saveBotEnabled(true) && saveBotRadioPolicy({}) && saveBotRepeaterPolicy({}));
  beginClocks(); beginNetworkClock(true); receiveNetworkTime(1791700000); loopClocks();
  {
    Fixture f; f.start(); Peer first, second, third, target;
    f.learn(first); f.learn(second); f.learn(third); f.learn(target);
    char command[96] = "!find-path ";
    for (unsigned i = 0; i < 32; ++i) snprintf(command + 11 + 2 * i, 3, "%02x", target.self_id.pub_key[i]);
    const auto probes = [&]() {
      unsigned count = 0;
      for (const auto &raw : f.radio.sent) {
        mesh::Packet packet{}; assert(packet.readFrom(raw.data(), raw.size()));
        count += packet.getPayloadType() == PAYLOAD_TYPE_ANON_REQ;
      }
      return count;
    };
    const auto ask = [&](Peer &caller) { f.deliver(caller.command(f.bot.publicKey(), command)); f.step(300); };
    // Requests start as soon as the previous one completes; there is no admission spacing.
    ask(first); assert(probes() == 1 && f.bot.jobsInUse() == 1);
    timeMs += 10000; f.step(300); assert(!f.bot.jobsInUse());
    ask(second); assert(probes() == 2 && f.bot.jobsInUse() == 1);
    ask(third);
    assert(third.replies(f.bot.publicKey(), f.radio).empty() && probes() == 2 && f.bot.jobsInUse() == 2);
    // The queued command stays suspended until the earlier probe's 10s response window ends.
    timeMs += 5000; f.step(300); assert(probes() == 2 && f.bot.jobsInUse() == 2);
    timeMs += 5000; f.step(300); assert(probes() == 3 && f.bot.jobsInUse() == 1);
    timeMs += 10000; f.step(300); assert(!f.bot.jobsInUse());
    const auto response = second.replies(f.bot.publicKey(), f.radio);
    assert(response.size() == 1 && response[0].find("no discovery reply (10s); no cached route") != std::string::npos);
    // Revoking the permission cancels the probe in flight and the command queued behind it.
    timeMs += 61000; ask(first); ask(second);
    assert(f.bot.jobsInUse() == 2); const auto admitted = probes();
    char reply[192]{};
    f.bot.radioPolicyCommand("access dm action_trace 2", reply, sizeof(reply)); f.step(300);
    assert(!f.bot.jobsInUse() && probes() == admitted);
    timeMs += 11000; f.step(300); assert(probes() == admitted);
    f.bot.radioPolicyCommand("access dm action_trace inherit", reply, sizeof(reply));
    timeMs += 61000; ask(first); ask(second);
    assert(f.bot.jobsInUse() == 2); const auto beforeCancel = probes();
    f.bot.cancelJobs(); f.step(300); timeMs += 31000; f.step(300);
    assert(!f.bot.jobsInUse() && probes() == beforeCancel);
    f.bot.stop();
  }
  filesystem_test::files = files; identity_test::durable = records; beginClocks();
  puts("PASS find-path VM queue: back-to-back probes with a full 10s response window, queued waiter, permission revocation and cancellation emit no further probe");
}
