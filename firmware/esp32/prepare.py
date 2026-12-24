#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate isolated native applications in a disposable pinned build tree."""
import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from product_versions import native_identity  # noqa: E402

COMPANION_DASHBOARD_BRIDGE = """
#include "DashboardContacts.h"
namespace onchip {
bool companionContactAdvert(const uint8_t* hash, unsigned& cursor,
                            uint8_t* key, uint8_t* advert, uint8_t& size) {
  size = 0;
  if (!meshInstance || lifecycleBusy(Role::Companion)) return false;
  const int total = meshInstance->getNumContacts();
  if (total < 0 || total > MAX_CONTACTS) {
    Serial.println("Bot contact recovery unavailable: companion contact count invalid");
    return false;
  }
  while (cursor < unsigned(total)) {
    ContactInfo contact{};
    if (!meshInstance->getContactByIdx(MAX_ANON_CONTACTS + cursor++, contact)) {
      Serial.println("Bot contact recovery unavailable: companion contact lookup failed");
      return false;
    }
    if (!contact.id.isHashMatch(hash) || !meshInstance->onchipHasAdvertFile(contact.id.pub_key)) continue;
    memcpy(key, contact.id.pub_key, 32);
    size = meshInstance->exportContact(contact, advert);
    return true;
  }
  return false;
}
void companionDashboardContacts(RadioDashboard::RadioStatus& status) {
#if defined(MESHCORE_ONCHIP) && defined(ESP32) && !defined(NRF52_PLATFORM)
  status.contacts_available = false;
  status.contact_count = status.contact_total = 0;
  if (!meshInstance || lifecycleBusy(Role::Companion)) return;
  copyDashboardContacts<ContactInfo>(*meshInstance, status);
#else
  (void)status;
#endif
}
}
"""


def check_target(upstream, target):
    root = Path(__file__).resolve().parents[2]
    resolved = target.resolve()
    if (resolved in (upstream.resolve(), (root / ".tmp/onchip-upstream").resolve()) or
            resolved.parent != (root / ".tmp").resolve() or
            not resolved.name.startswith(("onchip-", "public-aspen-setup-"))):
        raise ValueError("Build target must be a dedicated .tmp/onchip-* or .tmp/public-aspen-setup-* directory")


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Native source anchor changed: {old[:90]!r}")
    return text.replace(old, new, 1)

def preserve_shared_gps(text):
    return replace_once(text, "\n  applyGpsPrefs();",
                        "\n  // GPS power belongs to the shared modem, including after a role restart.")


def body(text, signature, replacement, closing_indent=""):
    start = text.index(signature)
    opening = text.index("{", start)
    depth = 1
    end = opening + 1
    # Native functions selected here contain balanced braces in comments/strings.
    while depth:
        if text[end] == "{":
            depth += 1
        elif text[end] == "}":
            depth -= 1
        end += 1
    return text[:opening] + "{\n" + replacement + "\n" + closing_indent + "}" + text[end:]


def bound_owner_info_replies(text):
    anchor = "      if (reply_len == 0) return; // invalid command"
    signature = "      if (data[4] == REQ_TYPE_GET_OWNER_INFO)"
    bounds = """        const size_t owner_info_capacity = packet->isRouteFlood() ?
            MAX_PACKET_PAYLOAD - 2 - CIPHER_BLOCK_SIZE - 5 - packet->getPathByteLen() :
            MAX_PACKET_PAYLOAD - CIPHER_MAC_SIZE - (CIPHER_BLOCK_SIZE - 1);
        if (size_t(reply_len) > owner_info_capacity) {
          size_t end = owner_info_capacity;
          while (end > 4 && (reply_data[end] & 0xc0) == 0x80) --end;
          reply_data[end] = 0;
          reply_len = int(end);
          Serial.println("Owner information shortened for native reply; use get owner.info for full text");
        }
"""
    bounds = bounds.rstrip("\n")
    if signature in text:
        return body(text, signature, bounds, closing_indent="      ")
    return replace_once(text, anchor, anchor + "\n" + signature + " {\n" + bounds + "\n      }\n")

def stage_client_acl(target):
    # Use the same serializer for the live digest and the upstream file write.
    base = target / "src/helpers"
    header, source = base / "ClientACL.h", base / "ClientACL.cpp"
    declaration = "bool writeClients(Stream& file, bool (*filter)(ClientInfo*));"
    if declaration in header.read_text():
        return
    text = source.read_text()
    start = text.index("    uint8_t unused[2];", text.index("void ClientACL::save("))
    end = text.index("    file.close();", start)
    loop = replace_once(text[start:end], "if (!success) break;", "if (!success) return false;")
    text = text[:start] + "    writeClients(file, filter);\n" + text[end:]
    text += "\nbool ClientACL::writeClients(Stream& file, bool (*filter)(ClientInfo*)) {\n"
    source.write_text(text + loop + "    return true;\n}\n")
    header.write_text(replace_once(header.read_text(), "  bool clear();",
                                   f"  {declaration}\n  bool clear();"))


def stage_radio_preferences(target):
    path = Path(target) / "src/helpers/CommonRadioPrefs.cpp"
    text = path.read_text()
    for setting in ("radio.rxgain", "tx"):
        signature = f'  if (memcmp(command, "set {setting} ",'
        text = body(text, signature,
                    '    strcpy(reply, "Error: use shared radio administration");\n    return true;',
                    closing_indent="  ")
    path.write_text(text)


def stage_packet_pool(upstream, dest):
    support = dest / "support"
    support.mkdir(exist_ok=True)
    pool_h = (upstream / "src/helpers/StaticPoolPacketManager.h").read_text()
    pool_h = replace_once(pool_h, "mesh::Packet** _table;",
                          "mesh::Packet* _table[ONCHIP_PACKET_CAPACITY];")
    pool_h = replace_once(pool_h, "uint8_t* _pri_table;",
                          "uint8_t _pri_table[ONCHIP_PACKET_CAPACITY];")
    pool_h = replace_once(pool_h, "uint32_t* _schedule_table;",
                          "uint32_t _schedule_table[ONCHIP_PACKET_CAPACITY];")
    pool_h = replace_once(pool_h, "PacketQueue(int max_entries);",
                          "PacketQueue(int max_entries);\n  void clear() { _num = 0; }")
    pool_h = replace_once(pool_h, "PacketQueue unused, send_queue, rx_queue;",
                          "PacketQueue unused, send_queue, rx_queue;\n  mesh::Packet packets[ONCHIP_PACKET_CAPACITY];")
    pool_h = replace_once(pool_h, "StaticPoolPacketManager(int pool_size);",
                          "StaticPoolPacketManager(int pool_size);\n  void reset();")
    pool_cpp = (upstream / "src/helpers/StaticPoolPacketManager.cpp").read_text()
    pool_cpp = pool_cpp.replace('#include "StaticPoolPacketManager.h"', '#include "PacketPool.h"')
    pool_cpp = body(pool_cpp, "PacketQueue::PacketQueue(",
                    "  assert(max_entries == ONCHIP_PACKET_CAPACITY);\n  _size = max_entries;\n  _num = 0;")
    pool_cpp = body(pool_cpp, "StaticPoolPacketManager::StaticPoolPacketManager(", "  reset();")
    pool_cpp += """
void StaticPoolPacketManager::reset() {
  unused.clear();
  send_queue.clear();
  rx_queue.clear();
  for (auto& packet : packets) {
    packet = {};
    unused.add(&packet, 0, 0);
  }
}
"""
    (support / "PacketPool.h").write_text(pool_h)
    (support / "PacketPool.inc").write_text(pool_cpp)


def stage_field_network(target):
    source = Path(__file__).resolve().parent
    sys.path.insert(0, str(source.parent / "shared"))
    from gps_time import stage_gps_time
    stage_gps_time(target)
    shutil.copy2(source / "wifi_kiss_main.cpp",
                 target / "examples/kiss_modem/main.cpp")
    shutil.copy2(source.parent / "shared/RadioFirmwareIdentity.h",
                 target / "examples/kiss_modem/RadioFirmwareIdentity.h")
    for name in ("RadioNetwork.h", "SntpConfig.h", "EspSntpClock.h", "RadioTimeProtocol.h", "PacketReport.h", "PacketReports.h"):
        shutil.copy2(source.parent / "shared" / name,
                     target / "examples/kiss_modem" / name)
        role_headers = target / "examples/kiss_modem/onchip"
        if role_headers.is_dir():
            shutil.copy2(source.parent / "shared" / name, role_headers / name)
    shutil.copy2(source / "FirmwareIdentity.h",
                 target / "examples/kiss_modem/FirmwareIdentity.h")
    # Keep the clock resource on the existing HTTP server.
    dashboard = (source.parent / "shared/RadioDashboard.cpp").read_text()
    dashboard = '#include "onchip/Clock.h"\n' + dashboard
    dashboard = replace_once(dashboard, "config.max_uri_handlers = 3;",
                             "config.max_uri_handlers = 4;")
    dashboard = replace_once(dashboard, "    if (error == ESP_OK &&\n",
                             "    if (error == ESP_OK) error = onchip::registerClockHTTP(_server);\n"
                             "    if (error == ESP_OK &&\n")
    (target / "examples/kiss_modem/RadioDashboard.cpp").write_text(dashboard)


def generate(upstream, target):
    check_target(upstream, target)
    source = Path(__file__).resolve().parent
    dest = target / "examples/kiss_modem/onchip"
    dest.mkdir(parents=True, exist_ok=True)
    for name in ("SntpConfig.h", "EspSntpClock.h", "RadioTimeProtocol.h", "PacketReport.h", "PacketReports.h"):
        shutil.copy2(source.parent / "shared" / name, dest / name)
    data = target / "onchip-data"
    data.mkdir(exist_ok=True)
    shutil.copy2(source / "data/onchip-layout", data / "onchip-layout")
    for obsolete in ("CompanionServer.cpp", "CompanionServer.h",
                     "OnchipStatsFormatHelper.h"):
        (dest / obsolete).unlink(missing_ok=True)
    (dest / "LuaRuntime.cpp").unlink(missing_ok=True)
    for directory in (source, source.parent / "runtime"):
        for path in directory.iterdir():
            if path.suffix in (".h", ".cpp") and path.name != "wifi_kiss_main.cpp":
                shutil.copy2(path, dest / path.name)
    shutil.copytree(source.parent / "runtime/wasm/sdk", dest / "wasm/sdk", dirs_exist_ok=True)
    shutil.copy2(source.parent / "shared/PacketReport.h", dest / "wasm/sdk/PacketReport.h")
    shutil.copytree(source.parent / "shared/cloudroom", dest / "cloudroom", dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns("tests", "Makefile"))
    sys.path.insert(0, str(source))
    from packet_bridge import stage as stage_packet_engines
    stage_packet_engines(target)
    mesh_path = target / "src/Mesh.cpp"
    mesh = mesh_path.read_text()
    guard = "                if (2u + hash_size * hash_count > unsigned(len)) break;"
    if guard not in mesh:
        mesh = replace_once(mesh, "                uint8_t hash_count = path_len & 63;",
                            "                uint8_t hash_count = path_len & 63;\n" + guard)
        mesh_path.write_text(mesh)
    epoch = int(os.environ.get("SOURCE_DATE_EPOCH", datetime.now(timezone.utc).timestamp()))
    baseline = epoch - epoch % 86400
    if not 1715770351 <= baseline <= 4102444800:
        raise ValueError("Build clock baseline must be between May 2024 and January 2100")
    (dest / "BuildClock.h").write_text(
        "// Build-day clock baseline for offline startup.\n"
        "#pragma once\n#ifndef ONCHIP_CLOCK_BUILD_EPOCH\n"
        f"#define ONCHIP_CLOCK_BUILD_EPOCH {baseline}u\n#endif\n"
        '#define ONCHIP_NATIVE_REVISION "' +
        subprocess.check_output(["git", "-C", str(upstream), "rev-parse", "HEAD"],
                                text=True).strip()[:12] + '"\n'
        f'#define ONCHIP_PRODUCT_VERSION "{native_identity("aspen")}"\n')
    stage_field_network(target)
    stage_radio_preferences(target)
    stage_client_acl(target)
    stage_packet_pool(target, dest)
    for role, example in (("repeater", "simple_repeater"),
                          ("room", "simple_room_server"),
                          ("companion", "companion_radio")):
        native = dest / role
        native.mkdir(exist_ok=True)
        files = [p for p in (target / "examples" / example).iterdir()
                 if p.name not in ("main.cpp", "UITask.cpp", "UITask.h") and p.is_file()]
        if role == "companion":
            files.append(target / "src/helpers/CompanionNodePrefs.h")
        for path in files:
            text = path.read_text()
            if role != "companion" and path.name == "MyMesh.cpp":
                text = preserve_shared_gps(text)
            text = re.sub(r"\bMyMesh\b", f"Onchip{role.title()}", text)
            if role == "companion":
                text = re.sub(r"\bNodePrefs\b", "OnchipCompanionPrefs", text)
                text = text.replace('#include <helpers/CompanionNodePrefs.h>', '#include "OnchipCompanionPrefs.h"')
            if role != "companion" and path.name == "MyMesh.h":
                anchor = "  void handleCommand(uint32_t sender_timestamp, char* command, char* reply);"
                text = replace_once(text, anchor, anchor + "\n  bool onchipFlush();\n  bool onchipSavePrefs();\n  bool onchipAdvertise(bool zeroHop);")
            if role == "companion" and path.name == "MyMesh.h":
                text = replace_once(text, "  void begin();",
                                    """  void begin();
  bool onchipFlush();
  bool onchipPrepareFlush(bool start);
  bool onchipHasAdvertFile(const uint8_t *key) const { return advert_index.mayHave(key); }
  bool onchipSavePrefs();
  bool onchipAdvertise(bool zeroHop);
  int searchChannelsByHash(const uint8_t*, mesh::GroupChannel[], int) override;
  void onchipRequestFailed();""")
                text = replace_once(text, "void saveChannels() { _store->saveChannels(this); }",
                                    "bool saveChannels() { return _store->saveChannels(this); }")
                text = replace_once(text, """  void savePrefs() override {
    _prefs.node_lat = sensors.node_lat;
    _prefs.node_lon = sensors.node_lon;
    _store->savePrefs(_prefs);
    _prefs.clearDirty();
  }""", """  bool savePrefsChecked() {
    _prefs.node_lat = sensors.node_lat;
    _prefs.node_lon = sensors.node_lon;
    _prefs.onchipDirty();
    if (!_store->savePrefs(_prefs)) return false;
    _prefs.clearDirty();
    return true;
  }
  void savePrefs() override { (void)savePrefsChecked(); }""")
            if path.name == "MyMesh.cpp":
                cls = f"Onchip{role.title()}"
                voltage = "telemetry.addVoltage(TELEM_CHANNEL_SELF, (float)board.getBattMilliVolts() / 1000.0f);"
                if voltage not in text:
                    raise ValueError(f"Pinned {role} battery telemetry hook changed")
                text = text.replace(voltage, "{ const auto battery = board.getBattMilliVolts(); "
                                    "if (battery) telemetry.addVoltage(TELEM_CHANNEL_SELF, battery / 1000.0f); }")
                text = '#include "../FirmwareIdentity.h"\n' + text
                text = text.replace("FIRMWARE_VERSION", "ONCHIP_FIRMWARE_VERSION")
                if role == "repeater":
                    text = bound_owner_info_replies(text)
                pool_size = 16 if role == "companion" else 32
                text = replace_once(text, f"*new StaticPoolPacketManager({pool_size})",
                                    f"onchip::{role}Packets()")
                if role == "companion":
                    text = replace_once(text, "*new ArduinoMillis()", "onchip::companionMillis()")
                text = text.replace("_mgr->getOutboundTotal() > 0",
                                    f"onchip::{role}Radio().hasPendingWork()")
                text = text.replace("_mgr->getOutboundTotal()",
                                    f"onchip::{role}Radio().queuedCount()")
                text = text.replace(
                    "formatCoreStats(reply, board, *_ms, _err_flags, _mgr)",
                    f"formatCoreStats(reply, board, *_ms, _err_flags, onchip::{role}Radio().queuedCount())")
                # Native begin() applies persisted device settings. The shared
                # arbiter alone owns these; role preferences cannot reconfigure it.
                for function in ("setParams", "setTxPower", "setRxBoostedGainMode"):
                    text = re.sub(r"^ +radio_driver\." + function + r"\([^\n]*\);\n",
                                  "", text, flags=re.M)
                text = re.sub(r"^  (?:if \(!)?board\.(?:setLoRaFemLnaEnabled|setLoRaFemPaGainEnabled|setAdcMultiplier)\([^\n]*\);\n",
                              "", text, flags=re.M)
                text = re.sub(r"^  board\.attachDynamicPrefs\([^\n]*\);\n", "", text, flags=re.M)
                if role == "companion":
                    cli_anchor = "  if (_prefs.getRadioPrefs()->handleCommand(command, sender_timestamp, reply))"
                    text = replace_once(text, cli_anchor, """  if (onchip::networkClockCommand(command, reply, 160, false)) return true;
  if (onchip::lifecycleCommand(onchip::Role::Companion, sender_timestamp, command, reply)) return true;
#if !defined(NRF52_PLATFORM)
  if (onchip::sharedRadioReadCommand(onchip::companionRadio(), command, reply, 160)) return true;
#endif
  if (onchip::unsafeCLI(command) || onchip::prefix(command, "set wifi.") ||
      onchip::prefix(command, "get wifi.") || onchip::prefix(command, "set pin ")) {
    strcpy(reply, "Error: use shared device administration for this setting");
    return true;
  }
""" + cli_anchor)
                    text = replace_once(text, """  if (board.handleCommand(command, sender_timestamp, reply)) {
    if (_prefs.isDirty()) { savePrefs(); }
    return true;
  }""", "  // Board-specific changes belong to shared device administration.")
                    text = replace_once(text,
                        '  MESH_DEBUG_PRINTLN("RX Boosted Gain Mode: %s",\n'
                        '                     radio_driver.getRxBoostedGainMode() ? "Enabled" : "Disabled");',
                        '  // Physical RX gain is owned and reported by the shared modem.')
                if role != "companion":
                    # A stream of logins must not postpone an ACL change indefinitely.
                    text = text.replace("dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);",
                                        "if (!dirty_contacts_expiry) dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);")
                    if role == "room":
                        # Only admins are persisted. An admin demotion must still be saved.
                        text = replace_once(text, "      client->permissions &= ~0x03;",
                                            "      const bool was_admin = client->isAdmin();\n"
                                            "      client->permissions &= ~0x03;")
                        text = replace_once(text, "      if (!dirty_contacts_expiry) dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);\n    }",
                                            "      if ((was_admin || client->isAdmin()) && !dirty_contacts_expiry)\n"
                                            "        dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);\n    }")
                    for timer in ("next_flood_advert", "next_local_advert"):
                        text = replace_once(
                            text, f"if ({timer} && millisHasNowPassed({timer}))",
                            f"if (onchip::automaticAdvertsEnabled() && {timer} && millisHasNowPassed({timer}))")
                    text = body(text, f"bool {cls}::formatFileSystem()",
                                '  Serial.println("Use the local deferred role erase command");\n  return false;')
                    text = body(text, f"void {cls}::setTxPower(", '  Serial.println("Role TX power changes are unsupported");')
                    text = body(text, f"bool {cls}::setRxBoostedGain(", "  return false;")
                    text = body(text, f"void {cls}::applyTempRadioParams(",
                                '  Serial.println("Role radio changes are unsupported");')
                    text = body(text, f"void {cls}::saveIdentity(",
                                f"  onchip::stageIdentity(onchip::Role::{role.title()}, new_id);")
                    # These branches are unreachable after rejecting tempradio.
                    text = re.sub(r"^    radio_driver\.setParams\([^\n]*\);\n",
                                  "", text, flags=re.M)
                    text = text.replace("radio_driver.resetStats();", "")
                    anchor = "  // handle ACL related commands"
                    text = replace_once(text, anchor, f"""
  if (onchip::networkClockCommand(command, reply, 160, false)) return;
  if (!strcmp(command, "ver")) {{
    snprintf(reply, 160, "%s (Build: %s)", ONCHIP_FIRMWARE_VERSION, __DATE__);
    return;
  }}
  if (onchip::lifecycleCommand(onchip::Role::{role.title()}, sender_timestamp, command, reply)) return;
""" + f"""
#if !defined(NRF52_PLATFORM)
  if (onchip::sharedRadioReadCommand(onchip::{role}Radio(), command, reply, 160)) return;
#endif
""" + """
  if (onchip::clearsAdminPassword(command)) {
    strcpy(reply, "Error: administrator password must not be empty");
    return;
  }
  if (onchip::unsafeCLI(command)) {
    strcpy(reply, "Error: unsupported on shared device");
    return;
  }
""" + anchor)
                    if role == "repeater":
                        text = '#include "Clock.h"\n#include "RadioTimeProtocol.h"\n' + text
                        gate = "type == PAYLOAD_TYPE_TXT_MSG && len > 5 && client->isAdmin()"
                        guest_gate = """type == PAYLOAD_TYPE_TXT_MSG && len > 5 &&
      (client->isAdmin() || onchip::publicTimeCommand(data, len))"""
                        text = replace_once(text, gate, guest_gate)
                        hook = """  if (packet->getPayloadType() == PAYLOAD_TYPE_ANON_REQ) {"""
                        public_time = """  if (packet->getPayloadType() == PAYLOAD_TYPE_ANON_REQ &&
      packet->isRouteDirect() && packet->getPathHashCount() == 0 &&
      onchip::networkTimeReply(data, len, reply_data)) {
    static uint32_t timeReplyAt = 0;
    static bool timeReplySent = false;
    const uint32_t now = millis();
    if (timeReplySent && uint32_t(now - timeReplyAt) < 10000u) return;
    if (_mgr->getOutboundTotal() || _radio->getEstAirtimeFor(80) > radio_time::MaxAirtimeMs) return;
    timeReplySent = true; timeReplyAt = now;
    auto *reply = createDatagram(PAYLOAD_TYPE_RESPONSE, sender, secret,
                                 reply_data, radio_time::ResponseSize);
    if (reply) sendZeroHop(reply, uint32_t(300));
    return;
  }
"""
                        text = replace_once(text, hook, public_time + hook)
                    text += f"""
bool {cls}::onchipFlush() {{
  const auto *check = onchip::preparedFlush();
  const auto *record = check ? &check->records[unsigned(onchip::Role::{role.title()})] : nullptr;
  if (!(record && record->current(_prefs)) &&
      !onchip::companion_persistence::prefsCurrent(*_fs, _prefs) && !_cli.savePrefs(_fs)) return false;
  if (!onchip::FlushCheck::saveClients(*_fs, acl, {"saveFilter" if role == "room" else "nullptr"},
                                      record && record->valid ? &record->clients : nullptr)) return false;
  dirty_contacts_expiry = 0;
  return true;
}}
bool {cls}::onchipSavePrefs() {{ return _cli.savePrefs(_fs); }}
bool {cls}::onchipAdvertise(bool zeroHop) {{
  auto* packet = createSelfAdvert();
  if (!packet) return false;
  if (zeroHop) sendZeroHop(packet);
  else sendFloodScoped(default_scope, packet, 0, _prefs.path_hash_mode + 1);
  return true;
}}
"""
                else:
                    text = replace_once(text, "  bootstrapRTCfromContacts();",
                                        "  // Use the role clock; contact timestamps may be stale.")
                    text = re.sub(r"^ +sensors\.node_(lat|lon) = _prefs\.node_\1;\n", "", text, flags=re.M)
                    text = text.replace("sensors.node_lat", "_prefs.node_lat")
                    text = text.replace("sensors.node_lon", "_prefs.node_lon")
                    text = re.sub(r"^ +_prefs\.node_(lat|lon) = _prefs\.node_\1;\n", "", text, flags=re.M)
                    text = body(text, f"void {cls}::checkCLIRescueCmd()",
                                '  Serial.println("On-chip serial rescue is disabled");\n  _cli_rescue = false;')
                    # Runtime loads a checked, durable role identity before begin.
                    first = text.index("  if (!_store->loadMainIdentity(self_id))")
                    last = text.index("// if name is provided", first)
                    text = text[:first] + text[last:]
                    anchor = f"void {cls}::handleCmdFrame(size_t len) {{"
                    text = replace_once(text, anchor, anchor + """
  const auto lifecycle = onchip::companionLifecycleCommand(cmd_frame, len);
  if (lifecycle != onchip::CompanionLifecycle::Unhandled) {
    if (lifecycle == onchip::CompanionLifecycle::BadArgument) writeErrFrame(ERR_CODE_ILLEGAL_ARG);
    if (lifecycle == onchip::CompanionLifecycle::Busy) writeErrFrame(ERR_CODE_BAD_STATE);
    return;
  }
  if (onchip::unsafeCompanion(cmd_frame[0])) {
    writeDisabledFrame();
    return;
  }""")
                    text = text.replace("board.reboot();",
                                        "onchip::requestLifecycle(onchip::Role::Companion, onchip::LifecycleAction::Reboot);")
                    text = replace_once(text, "if (success && sendGroupMessage(",
                                        "if (success && channel.name[0] && sendGroupMessage(")
                    text = replace_once(text, "if (!getChannel(channel_idx, channel)) {",
                                        "if (!getChannel(channel_idx, channel) || !channel.name[0]) {")
                    text = replace_once(text, "      saveChannels();\n      writeOKFrame();",
                                        "      if (saveChannels()) writeOKFrame();\n      else writeErrFrame(ERR_CODE_FILE_IO_ERROR);")
                    text = replace_once(text,
                        "    if (setChannel(channel_idx, channel)) {\n      if (saveChannels()) writeOKFrame();\n      else writeErrFrame(ERR_CODE_FILE_IO_ERROR);",
                        "    ChannelDetails previous;\n"
                        "    if (getChannel(channel_idx, previous) && setChannel(channel_idx, channel)) {\n"
                        "      if (saveChannels()) writeOKFrame();\n"
                        "      else { setChannel(channel_idx, previous); writeErrFrame(ERR_CODE_FILE_IO_ERROR); }")
                    start = text.index(f"void {cls}::handleCmdFrame(")
                    end = text.index(f"void {cls}::saveContacts(", start)
                    commands = text[start:end].replace(
                        "savePrefs();", "if (!savePrefsChecked()) { writeErrFrame(ERR_CODE_FILE_IO_ERROR); return; }")
                    text = text[:start] + commands + text[end:]
                    start = text.index(f"bool {cls}::handleCommand(")
                    end = text.index(f"void {cls}::checkCLIRescueCmd(", start)
                    commands = text[start:end].replace(
                        "savePrefs();", 'if (!savePrefsChecked()) { strcpy(reply, "Error: companion preferences save failed"); return true; }')
                    text = text[:start] + commands + text[end:]
                    text += """
bool OnchipCompanion::onchipPrepareFlush(bool start) {
  return checkpoint.prepareFlush(*this, pending_adverts, dirty_contacts_expiry, save_filter, start);
}
bool OnchipCompanion::onchipFlush() {
  checkpoint.finish(pending_adverts, dirty_contacts_expiry, true);
  auto &fs = *_store->getPrimaryFS();
  _prefs.node_lat = sensors.node_lat;
  _prefs.node_lon = sensors.node_lon;
  const auto *check = onchip::preparedFlush();
  if (check && !dirty_contacts_expiry && pending_adverts.empty() &&
      check->records[unsigned(onchip::Role::Companion)].current(_prefs)) {
    onchip::companion_persistence::CheckedStream bytes;
    ChannelDetails ch;
    const uint8_t reserved[4]{};
    for (unsigned i = 0; getChannelForSave(i, ch); ++i) {
      bytes.write(reserved, sizeof(reserved));
      bytes.write(reinterpret_cast<const uint8_t *>(ch.name), 32);
      bytes.write(ch.channel.secret, 32);
    }
    if (check->channels.matches(bytes)) return true;
  }
  if (!onchip::companion_persistence::prefsCurrent(fs, _prefs, true) && !savePrefsChecked())
    return onchip::companionFlushFailed("companion preferences");
  if (dirty_contacts_expiry || !pending_adverts.empty() ||
      !onchip::companion_persistence::contactsCurrent(fs, MAX_CONTACTS)) {
    if (!pending_adverts.flush(*_store)) return onchip::companionFlushFailed("companion advert blob");
    if (!_store->saveContacts(this, save_filter)) return onchip::companionFlushFailed("companion contact metadata");
  }
  // Channels are written through on edit. Also repair absent or stale files.
  const auto current = [&](const char *path) {
    auto file = fs.open(path, "r");
    if (!file) return false;
    ChannelDetails ch;
    unsigned i = 0;
    while (getChannelForSave(i, ch)) {
      uint8_t row[68];
      if (file.read(row, sizeof(row)) != sizeof(row) ||
          memcmp(row + 4, ch.name, 32) || memcmp(row + 36, ch.channel.secret, 32)) return false;
      ++i;
    }
    return file.size() == i * 68;
  };
  if ((!current("/channels2") || !current("/channels2-prev")) && !_store->saveChannels(this))
    return onchip::companionFlushFailed("companion channels");
  dirty_contacts_expiry = 0;
  return true;
}
void OnchipCompanion::onchipRequestFailed() {
  writeErrFrame(ERR_CODE_FILE_IO_ERROR);
}
bool OnchipCompanion::onchipSavePrefs() { return savePrefsChecked(); }
bool OnchipCompanion::onchipAdvertise(bool zeroHop) {
  auto* packet = _prefs.advert_loc_policy == ADVERT_LOC_NONE ?
      createSelfAdvert(_prefs.node_name) :
      createSelfAdvert(_prefs.node_name, _prefs.node_lat, _prefs.node_lon);
  if (!packet) return false;
  if (zeroHop) sendZeroHop(packet);
  else {
    TransportKey default_scope;
    memcpy(default_scope.key, _prefs.default_scope_key, sizeof(default_scope.key));
    sendFloodScoped(default_scope, packet, 0);
  }
  return true;
}
int OnchipCompanion::searchChannelsByHash(const uint8_t* hash, mesh::GroupChannel dest[], int maximum) {
  int count = 0;
  for (int i = 0; i < MAX_GROUP_CHANNELS && count < maximum; ++i) {
    ChannelDetails channel;
    if (getChannel(i, channel) && channel.name[0] && channel.channel.hash[0] == hash[0])
      dest[count++] = channel.channel;
  }
  return count;
}
"""
                text = text.replace("radio_driver.getLast", "radio_driver.physical().getLast")
                text = text.replace("StatsFormatHelper::formatRadioStats(reply, _radio, radio_driver,",
                                    "StatsFormatHelper::formatRadioStats(reply, _radio, radio_driver.physical(),")
                text = text.replace("_radio->getLastSNR()", "onchip::nativeSNR(*_radio)")
                text = text.replace("_radio->getLastRSSI()", "onchip::nativeRSSI(*_radio)")
                text = text.replace("radio_driver", f"onchip::{role}Radio()")
                text = text.replace("rtc_clock", f"onchip::{role}Clock()")
            if role == "companion" and path.name == "MyMesh.h":
                text = replace_once(text, '#include "DataStore.h"',
                                    '#include "DataStore.h"\n#include "CompanionCheckpoint.h"')
                text = replace_once(text, "    return _store->getBlobByKey(key, key_len, dest_buf);",
                                    "    if (key_len == 32 && !advert_index.mayHave(key)) return 0;\n"
                                    "    return pending_adverts.get(*_store, key, key_len, dest_buf);")
                text = replace_once(text, "    return _store->putBlobByKey(key, key_len, src_buf, len);",
                                    "    if (!pending_adverts.put(key, key_len, src_buf, len)) return false;\n"
                                    "    advert_index.note(key);\n"
                                    "    onchipDirtyContacts(); return true;")
                text = replace_once(text, "  unsigned long dirty_contacts_expiry;",
                                    "  unsigned long dirty_contacts_expiry;\n"
                                    "  onchip::CompanionAdvertIndex<2 * MAX_CONTACTS> advert_index;\n"
                                    "  onchip::CompanionAdvertCache<MAX_CONTACTS> pending_adverts;\n"
                                    "  onchip::CompanionCheckpoint<MAX_CONTACTS> checkpoint;\n"
                                    """  onchip::ContactRefresh local_adverts;
  bool local_refresh = false;
  void onAdvertRecv(mesh::Packet* packet, const mesh::Identity& id, uint32_t timestamp,
                    const uint8_t* data, size_t len) override {
    const auto *known = lookupContactByPubKey(id.pub_key, PUB_KEY_SIZE);
    if (!known || timestamp > known->last_advert_timestamp)
      local_refresh = local_adverts.observe(*packet, known && known->type != ADV_TYPE_NONE);
    BaseChatMesh::onAdvertRecv(packet, id, timestamp, data, len);
    local_refresh = false;
  }
  void onchipDirtyContacts() {
    onchip::ContactRefresh::schedule(dirty_contacts_expiry, millis(), local_refresh);
  }""")
                text = replace_once(text, "  void saveContacts();", "  bool saveContacts();")
                # The first slots belong to anonymous requests, outside the saved table.
                text = replace_once(text, "return getContactByIdx(idx, contact);",
                                    "return getContactByIdx(MAX_ANON_CONTACTS + idx, contact);")
            if role == "companion" and path.name == "MyMesh.cpp":
                text = replace_once(text, "void OnchipCompanion::begin() {",
                                    "void OnchipCompanion::begin() {\n  advert_index.scan(SPIFFS);")
                # An app can add a contact immediately after an anonymous request.
                # Allocate a permanent slot before clearing the temporary one.
                text = replace_once(text, """    if (recipient) {
      updateContactFromFrame(*recipient, last_mod, cmd_frame, len);""", """    const bool temporary = cmd_frame[1 + PUB_KEY_SIZE] == ADV_TYPE_NONE;
    if (recipient && recipient->type != ADV_TYPE_NONE && temporary) {
      writeErrFrame(ERR_CODE_ILLEGAL_ARG);
      return;
    }
    if (recipient && (recipient->type != ADV_TYPE_NONE || temporary)) {
      updateContactFromFrame(*recipient, last_mod, cmd_frame, len);""")
                text = replace_once(text, "      if (addContact(contact)) {",
                                    """      if (addContact(contact)) {
        if (recipient) *recipient = ContactInfo{};""")
                # Removing a temporary entry must not shift the saved table.
                text = replace_once(text, "    if (recipient && removeContact(*recipient)) {",
                                    """    if (recipient && recipient->type == ADV_TYPE_NONE) {
      *recipient = ContactInfo{};
      writeOKFrame();
    } else if (recipient && removeContact(*recipient)) {""")

                text = text.replace("dirty_contacts_expiry = futureMillis(LAZY_CONTACTS_WRITE_DELAY);",
                                    "onchipDirtyContacts();")
                text = text.replace("_store->deleteBlobByKey(pub_key, PUB_KEY_SIZE);",
                                    "checkpoint.finish(pending_adverts, dirty_contacts_expiry, true);\n"
                                    "    pending_adverts.forget(pub_key); _store->deleteBlobByKey(pub_key, PUB_KEY_SIZE);")
                text = replace_once(text, "void OnchipCompanion::saveContacts() {\n  _store->saveContacts(this, save_filter);\n}",
                                    "bool OnchipCompanion::saveContacts() {\n"
                                    "  checkpoint.finish(pending_adverts, dirty_contacts_expiry, true);\n"
                                    "  if (!pending_adverts.flush(*_store) || !_store->saveContacts(this, save_filter)) return false;\n"
                                    "  dirty_contacts_expiry = 0; return true;\n}")
                text = replace_once(text, """  if (dirty_contacts_expiry && millisHasNowPassed(dirty_contacts_expiry)) {
    saveContacts();
    dirty_contacts_expiry = 0;
  }""", "  checkpoint.poll(*this, pending_adverts, dirty_contacts_expiry, save_filter);")
            if role == "companion" and path.name == "DataStore.cpp":
                text = body(text, "bool DataStore::formatFileSystem()", "  return false;")
                text = body(text, "bool DataStore::savePrefs(",
                            "  return onchip::companion_persistence::savePrefs(*_fs, _prefs);")
                text = body(text, "void DataStore::loadPrefs(", """  const char *path = nullptr;
  for (const char *candidate : {"/prefs.json", "/prefs.json-prev"}) {
    if (onchip::companion_persistence::prefsStatus<OnchipCompanionPrefs>(*_fs, candidate) ==
        onchip::companion_persistence::Status::Valid) { path = candidate; break; }
  }
  if (path) {
    auto file = openRead(_fs, path);
    if (file) prefs.loadSerial(file);
  } else if (!_fs->exists("/prefs.json") && !_fs->exists("/prefs.json-prev") && _fs->exists("/new_prefs")) {
    loadPrefsInt("/new_prefs", prefs);
    savePrefs(prefs);
  }""")
                start = text.index("void DataStore::saveContacts(")
                end = text.index("\nvoid DataStore::loadChannels(", start)
                save = text[start:end].replace("void DataStore::saveContacts(", "bool DataStore::saveContacts(")
                save = replace_once(save, "      if (!success) break; // write failed",
                                    "      if (!success) { file.close(); return false; }")
                save = replace_once(save, "    file.close();\n  }\n}",
                                    "    file.flush();\n    file.close();\n    return true;\n  }\n  return false;\n}")
                save = replace_once(save, '"/contacts3"', '"/contacts3-writing"')
                save = replace_once(save, "    uint32_t idx = 0;",
                                    "    onchip::companion_persistence::CheckedStream checked(file);\n    uint32_t idx = 0;")
                save = save.replace("file.write(", "checked.write(")
                save = replace_once(save, "    file.flush();",
                                    "    if (!checked.finishContacts()) { file.close(); return false; }")
                save = replace_once(save, "    return true;",
                                    '    return onchip::companion_persistence::publish(*_getContactsChannelsFS(), "/contacts3-writing", "/contacts3",\n'
                                    '        [&](const char *name) { return onchip::companion_persistence::contactsStatus(*_getContactsChannelsFS(), name, MAX_CONTACTS); });')
                text = text[:start] + save + text[end:]
                text = replace_once(text, 'File file = openRead(_getContactsChannelsFS(), "/contacts3");',
                                    'const char *name = onchip::companion_persistence::contactsValid(*_getContactsChannelsFS(), "/contacts3", MAX_CONTACTS) ? "/contacts3" : "/contacts3-prev";\n'
                                    'if (!onchip::companion_persistence::contactsValid(*_getContactsChannelsFS(), name, MAX_CONTACTS)) return;\n'
                                    'File file = openRead(_getContactsChannelsFS(), name);')
                text = '#include "CompanionPersistence.h"\n' + text
                # ESP32 blob methods retain the existing per-key authority and raw export interface.
                start_blob = text.index("uint8_t DataStore::getBlobByKey(", text.index("inline void makeBlobPath("))
                section = text[start_blob:]
                section = body(section, "uint8_t DataStore::getBlobByKey(",
                               "  char path[64]; makeBlobPath(key, key_len, path, sizeof(path));\n"
                               "  return onchip::companion_persistence::blobGet(*_fs, path, dest_buf);")
                section = body(section, "bool DataStore::putBlobByKey(",
                               "  char path[64]; makeBlobPath(key, key_len, path, sizeof(path));\n"
                               "  return onchip::companion_persistence::blobPut(*_fs, path, src_buf, len);")
                section = body(section, "bool DataStore::deleteBlobByKey(",
                               "  char path[64]; makeBlobPath(key, key_len, path, sizeof(path));\n"
                               "  onchip::companion_persistence::blobDelete(*_fs, path); return true;")
                text = text[:start_blob] + section
                start = text.index("void DataStore::saveChannels(")
                end = text.index("\n#if defined(NRF52_PLATFORM)", start)
                save = text[start:end].replace("void DataStore::saveChannels(", "bool DataStore::saveChannels(")
                save = replace_once(save, "      if (!success) break; // write failed",
                                    "      if (!success) { file.close(); return false; }")
                save = replace_once(save, "    file.close();\n  }\n}",
                                    "    checked.flush();\n    file.close();\n"
                                    "    uint8_t digest[32]; checked.hash.finalize(digest, sizeof(digest));\n"
                                    '    return !checked.failed && onchip::companion_persistence::matches(*_getContactsChannelsFS(), "/channels2-writing", checked.written, digest) &&\n'
                                    '        onchip::companion_persistence::publish(*_getContactsChannelsFS(), "/channels2-writing", "/channels2",\n'
                                    '          [&](const char *name) { return onchip::companion_persistence::channelsStatus(*_getContactsChannelsFS(), name, MAX_GROUP_CHANNELS); });\n'
                                    "  }\n  return false;\n}")
                save = replace_once(save, 'openWrite(_getContactsChannelsFS(), "/channels2")',
                                    'openWrite(_getContactsChannelsFS(), "/channels2-writing")')
                save = replace_once(save, "    uint8_t channel_idx = 0;", "    onchip::companion_persistence::CheckedStream checked(file);\n    uint8_t channel_idx = 0;")
                save = save.replace("file.write(", "checked.write(")
                text = text[:start] + save + text[end:]
                text = replace_once(text, '    File file = openRead(_getContactsChannelsFS(), "/channels2");',
                                    '    const char *path = onchip::companion_persistence::channelsStatus(*_getContactsChannelsFS(), "/channels2", MAX_GROUP_CHANNELS) == onchip::companion_persistence::Status::Valid ? "/channels2" : "/channels2-prev";\n'
                                    '    if (onchip::companion_persistence::channelsStatus(*_getContactsChannelsFS(), path, MAX_GROUP_CHANNELS) != onchip::companion_persistence::Status::Valid) return;\n'
                                    '    File file = openRead(_getContactsChannelsFS(), path);')
            if role == "companion" and path.name == "DataStore.h":
                text = replace_once(text, "void saveContacts(", "bool saveContacts(")
                text = replace_once(text, "void saveChannels(", "bool saveChannels(")
            if role == "companion" and path.name == "CompanionNodePrefs.h":
                text = replace_once(text, "  bool isDirty() const override", "  void onchipDirty() { markDirty(); }\n  bool isDirty() const override")
            # Each native application is included by exactly one wrapper TU.
            name = path.name.replace("MyMesh", f"Onchip{role.title()}")
            if role == "companion":
                name = name.replace("CompanionNodePrefs", "OnchipCompanionPrefs")
            (native / name).write_text(text)
        wrapper = f"""// Generated from pinned native application; original notices remain in {role}/.
#include "Runtime.h"
#include "RoleProfile.h"
#include "ScopedFS.h"
#include "FlushCheck.h"
#include "CompanionPersistence.h"
#include "CommandPolicy.h"
#include "CompanionSessions.h"
#include "RoleBoard.h"
#include "RoleStorage.h"
#include "OwnedPacket.h"
#include "Config.h"
#include <SPIFFS.h>
#include <target.h>
#include "PhyConfig.h"
#include <cassert>
#include <new>
#undef ADVERT_NAME
#define ADVERT_NAME ONCHIP_{role.upper()}_NAME
#undef ADMIN_PASSWORD
#define ADMIN_PASSWORD onchip::adminPassword()
namespace onchip {{
{"bool companionFlushFailed(const char *affected);" if role == "companion" else ""}
LocalRadio& {role}Radio() {{ static LocalRadio radio; return radio; }}
namespace {role}_pool {{
#define ONCHIP_PACKET_CAPACITY {16 if role == "companion" else 32}
#include "support/PacketPool.h"
#include "support/PacketPool.inc"
#undef ONCHIP_PACKET_CAPACITY
}}
static ArduinoMillis milliseconds;
{"mesh::MillisecondClock& companionMillis() { return milliseconds; }" if role == "companion" else ""}
}}
#include "{role}/Onchip{role.title()}.cpp"
"""
        if role == "companion":
            wrapper += '#include "companion/DataStore.cpp"\n'
        wrapper += f"""
namespace onchip {{
static ScopedFS roleFS(SPIFFS, "/{role}");
static HardwareRNG rng;
static ScopedErase eraser(SPIFFS, "/{role}");
static RoleBoard roleBoard(board, Role::{role.title()});
struct {role.title()}Storage {{
  SimpleMeshTables tables;
  {role}_pool::StaticPoolPacketManager packets{{{16 if role == "companion" else 32}}};
  alignas(Onchip{role.title()}) uint8_t mesh[sizeof(Onchip{role.title()})];
}};
static {role.title()}Storage* storage;
static Onchip{role.title()}* meshInstance;
{"bool companionPrepareFlush(bool start) { return meshInstance && meshInstance->onchipPrepareFlush(start); }" if role == "companion" else ""}
mesh::PacketManager& {role}Packets() {{ assert(storage); return storage->packets; }}
static void report() {{
  if (!meshInstance) return;
  mesh::QueuedRadioStats stats;
  const bool known = {role}Radio().getQueuedRadioStats(stats);
  reportRoleIdentity(Role::{role.title()}, meshInstance->getNodePrefs()->node_name,
                     meshInstance->self_id.pub_key, {role}Radio().sourceSlot(),
                     known ? stats.generation : 0, {role}Radio().queuedReady());
}}
"""
        if role == "companion":
            wrapper += """bool companionFlushFailed(const char *affected) {
  if (!roleFS.error()) return runtimeFlushFailed(affected);
  char reason[96];
  snprintf(reason, sizeof(reason), "%s errno=%d", affected, roleFS.error());
  return runtimeFlushFailed(reason);
}
"""
            wrapper += f"""static DataStore store(roleFS, {role}Clock());
static void construct() {{
  meshInstance = new (storage->mesh) OnchipCompanion({role}Radio(), rng, {role}Clock(), storage->tables, store);
}}
"""
        else:
            wrapper += f"""static void construct() {{
  meshInstance = new (storage->mesh) Onchip{role.title()}(roleBoard, {role}Radio(), milliseconds, rng, {role}Clock(), storage->tables);
}}
"""
        wrapper += f"""bool {role}Begin(WifiKissMultiplexer& mux) {{
  if (!publicProvisioningReady()) {{
    Serial.println("Public setup unavailable; native role startup refused");
    return false;
  }}
  if (storage) return false;
  storage = allocateRoleStorage<{role.title()}Storage>("{role}");
  if (!storage) return false;
  if (!{role}Radio().attach(mux)) {{
    releaseRoleStorage(storage);
    return false;
  }}
  construct();
  auto& mesh = *meshInstance;
#if defined(MESHCORE_PUBLIC_PROVISIONING) && MESHCORE_PUBLIC_PROVISIONING
  mesh.getNodePrefs()->path_hash_mode = publicProvisioning().pathWidth - 1;
#endif
  if (!loadIdentity("{role}", mesh.self_id)) {{ {role}Stop(); return false; }}
"""
        if role == "companion":
            wrapper += """  store.begin();
  mesh.startInterface(companionSessions());
  mesh.begin();
"""
        else:
            if role == "room":
                wrapper += '  StrHelper::strncpy(mesh.getNodePrefs()->guest_password, onchip::roomPassword(), 16);\n'
            wrapper += """  mesh.begin(&roleFS);
  if (!mesh.getNodePrefs()->password[0]) {
    Serial.println("On-chip role has an empty persisted administrator password; startup refused");
    return false;
  }
"""
        wrapper += f"  reflectSharedConfiguration(*mesh.getNodePrefs(), {role}Radio());\n"
        wrapper += "  report();\n"
        if role != "companion":
            wrapper += "  if (automaticAdvertsEnabled()) mesh.sendSelfAdvertisement(16000, false);\n"
        wrapper += f"""  return true;
}}
void {role}Loop() {{
  if (!meshInstance) return;
  reflectSharedConfiguration(*meshInstance->getNodePrefs(), {role}Radio());
  {role}Clock().tick();
  meshInstance->loop();
  report();
}}
bool {role}Flush() {{
  roleFS.clearErrors();
  return meshInstance && meshInstance->onchipFlush() && !roleFS.failed();
}}
uint8_t {role}PathWidth() {{
  return meshInstance ? meshInstance->getNodePrefs()->path_hash_mode + 1 : 0;
}}
bool {role}SetPathWidth(uint8_t width) {{
  if (!meshInstance || width < 1 || width > 3) return false;
  meshInstance->getNodePrefs()->path_hash_mode = width - 1;
  return {role}Flush();
}}
bool {role}Name(char name[32]) {{
  if (!meshInstance) return false;
  snprintf(name, 32, "%s", meshInstance->getNodePrefs()->node_name);
  return true;
}}
bool {role}Advertise(bool zeroHop) {{
  return meshInstance && {role}Radio().queuedReady() &&
      !{role}Radio().hasPendingWork() && !storage->packets.getOutboundTotal() &&
      meshInstance->onchipAdvertise(zeroHop);
}}
packet_engine::Fault {role}ComposePacket(const packet_engine::ComposeRequest& request,
    const uint8_t* data, uint16_t length, uint8_t* output, uint16_t& capacity) {{
  if (!meshInstance || lifecycleBusy(Role::{role.title()}) || !{role}Radio().queuedReady())
    return packet_engine::Fault::Unavailable;
  {'''ChannelDetails channel{};
  const mesh::GroupChannel* group = nullptr;
  if (request.kind == uint32_t(packet_engine::ComposeKind::Group)) {
    if (request.channel >= MAX_GROUP_CHANNELS ||
        !meshInstance->getChannel(request.channel, channel) || !channel.name[0])
      return packet_engine::Fault::Unavailable;
    group = &channel.channel;
  }''' if role == "companion" else ""}
  return composeOwnedPacket(meshInstance->self_id, {role}Clock().getCurrentTime(),
                            request, data, length, output, capacity{", group" if role == "companion" else ""});
}}
bool {role}SetName(const char* name) {{
  if (!meshInstance || !name || !name[0] || strlen(name) > 31) return false;
  char before[32];
  auto& prefs = *meshInstance->getNodePrefs();
  memcpy(before, prefs.node_name, sizeof(before));
  strcpy(prefs.node_name, name);
  roleFS.clearErrors();
  if (!meshInstance->onchipSavePrefs() || roleFS.failed()) {{
    memcpy(prefs.node_name, before, sizeof(before));
    Serial.println("Role name persistence failed; saved state may be uncertain");
    return false;
  }}
  report();
  return true;
}}
void {role}Stop() {{
  {role}Radio().detach();
  retireRoleSource(Role::{role.title()});
  {"companionSessions().resetNativeSession();" if role == "companion" else ""}
  if (meshInstance) {{
    meshInstance->~Onchip{role.title()}();
    meshInstance = nullptr;
  }}
  releaseRoleStorage(storage);
}}
bool {role}EraseStep(bool& done) {{ return eraser.step(done); }}
{"void companionRequestFailed() { if (meshInstance) meshInstance->onchipRequestFailed(); }" if role == "companion" else ""}
{"int roomGuestAccess() { return !meshInstance ? -1 : meshInstance->getNodePrefs()->guest_password[0] ? 0 : 1; }" if role == "room" else ""}
}}
"""
        if role in ("repeater", "room"):
            wrapper += f"""
namespace onchip {{
RolePasswordUpdate {role}SetPassword(const char* password) {{
  if (!meshInstance) return RolePasswordUpdate::Unavailable;
  auto& prefs = *meshInstance->getNodePrefs();
  char before[sizeof(prefs.password)];
  memcpy(before, prefs.password, sizeof(before));
  memset(prefs.password, 0, sizeof(prefs.password));
  strcpy(prefs.password, password);
  roleFS.clearErrors();
  const bool written = meshInstance->onchipSavePrefs() && !roleFS.failed();
  NodePrefs readback{{}};
  auto file = roleFS.open("/prefs.json", "r");
  const bool verified = file && readback.loadSerial(file) &&
      !strcmp(readback.password, password) && !roleFS.failed();
  file.close();
  const auto clear = [](char* value, size_t size) {{
    auto* secret = reinterpret_cast<volatile char*>(value);
    while (size--) *secret++ = 0;
  }};
  clear(readback.password, sizeof(readback.password));
  clear(readback.guest_password, sizeof(readback.guest_password));
  clear(readback.bridge_secret, sizeof(readback.bridge_secret));
  if (!written || !verified) memcpy(prefs.password, before, sizeof(before));
  clear(before, sizeof(before));
  return written && verified ? RolePasswordUpdate::SavedApplied : RolePasswordUpdate::Uncertain;
}}
}}
"""
        if role == "room":
            wrapper += """
namespace onchip {
bool roomGuestPassword(char out[16]) {
  if (!meshInstance) return false;
  const auto& prefs = *meshInstance->getNodePrefs();
  const size_t length = strnlen(prefs.guest_password, sizeof(prefs.guest_password));
  if (length >= sizeof(prefs.guest_password)) return false;
  memcpy(out, prefs.guest_password, length + 1);
  return true;
}
bool roomSetGuestPassword(const char* password) {
  if (!meshInstance || !password) return false;
  auto& prefs = *meshInstance->getNodePrefs();
  if (strlen(password) >= sizeof(prefs.guest_password)) return false;
  char before[sizeof(prefs.guest_password)];
  memcpy(before, prefs.guest_password, sizeof(before));
  memset(prefs.guest_password, 0, sizeof(prefs.guest_password));
  strcpy(prefs.guest_password, password);
  roleFS.clearErrors();
  const bool written = meshInstance->onchipSavePrefs() && !roleFS.failed();
  NodePrefs readback{};
  auto file = roleFS.open("/prefs.json", "r");
  const bool verified = file && readback.loadSerial(file) &&
      !strcmp(readback.guest_password, password) && !roleFS.failed();
  file.close();
  const auto clear = [](char* value, size_t size) {
    auto* secret = reinterpret_cast<volatile char*>(value);
    while (size--) *secret++ = 0;
  };
  clear(readback.password, sizeof(readback.password));
  clear(readback.guest_password, sizeof(readback.guest_password));
  clear(readback.bridge_secret, sizeof(readback.bridge_secret));
  if (!written || !verified) memcpy(prefs.guest_password, before, sizeof(before));
  clear(before, sizeof(before));
  return written && verified;
}
}
"""
        if role == "companion":
            wrapper += COMPANION_DASHBOARD_BRIDGE + """
namespace onchip {
unsigned companionChannelCount() { return MAX_GROUP_CHANNELS; }
bool companionChannelInfo(unsigned index, char name[32], uint8_t fingerprint[8]) {
  if (!meshInstance || lifecycleBusy(Role::Companion) || index >= MAX_GROUP_CHANNELS) return false;
  ChannelDetails channel;
  if (!meshInstance->getChannel(index, channel)) return false;
  snprintf(name, 32, "%s", channel.name);
  memset(fingerprint, 0, 8);
  bool wide = false;
  for (unsigned i = 16; i < sizeof(channel.channel.secret); ++i) wide = wide || channel.channel.secret[i];
  if (name[0]) mesh::Utils::sha256(fingerprint, 8, channel.channel.secret, wide ? 32 : 16);
  return true;
}
bool companionSetChannel(unsigned index, const char* name, const uint8_t key[16]) {
  if (!meshInstance || lifecycleBusy(Role::Companion) || index >= MAX_GROUP_CHANNELS ||
      !name || strlen(name) > 31) return false;
  ChannelDetails before, channel{};
  if (!meshInstance->getChannel(index, before)) return false;
  strcpy(channel.name, name); memcpy(channel.channel.secret, key, 16);
  roleFS.clearErrors();
  if (!meshInstance->setChannel(index, channel)) return false;
  if (!store.saveChannels(meshInstance) || roleFS.failed()) {
    meshInstance->setChannel(index, before);
    Serial.println("Companion channel persistence failed; saved state may be uncertain");
    return false;
  }
  return true;
}
}
"""
        (dest / f"{role.title()}.cpp").write_text(wrapper)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--upstream", type=Path, required=True)
    parser.add_argument("--target", type=Path, required=True)
    parser.add_argument("--check-target", action="store_true")
    parser.add_argument("--check-packet-bridge", action="store_true")
    parser.add_argument("--field-network", action="store_true",
                        help="refresh dispatch and HTTP sources without regenerating retained role wrappers or clock")
    args = parser.parse_args()
    try:
        check_target(args.upstream, args.target)
    except ValueError as error:
        parser.error(str(error))
    if args.check_packet_bridge:
        from packet_bridge import check
        check(args.target)
    elif args.field_network:
        stage_field_network(args.target)
    elif not args.check_target:
        generate(args.upstream, args.target)
