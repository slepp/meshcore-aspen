# SPDX-License-Identifier: Apache-2.0
from concurrent.futures import ThreadPoolExecutor
import hashlib
import io
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import time
from pathlib import Path
import socket
import struct
import sys
import tarfile
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from tools.hardware import esp32_maintenance as maintenance
from tools.hardware.rf import _shared_secret, public_hex
from tools import node_backup
from tools import admin as cli


def backup(seed):
    archive = io.BytesIO()
    with tarfile.open(fileobj=archive, mode="w") as stream:
        for name, content in {"manifest.json": b'{"schema_version":1,"format":"meshcore-node-backup"}',
                              "identities/repeater": bytes(64)}.items():
            entry = tarfile.TarInfo(name)
            entry.size = len(content)
            stream.addfile(entry, io.BytesIO(content))
    raw = archive.getvalue()
    encoded = b"".join(bytes((len(raw[offset:offset + 128]) - 1,)) + raw[offset:offset + 128]
                       for offset in range(0, len(raw), 128))
    ephemeral = bytes(reversed(seed))
    shared = _shared_secret(Ed25519PrivateKey.from_private_bytes(ephemeral), bytes.fromhex(public_hex(seed)))
    iv = bytes(16)
    key = hashlib.sha256(node_backup.ENCRYPTION_DOMAIN + shared).digest()[:16]
    cipher = Cipher(algorithms.AES(key), modes.CTR(iv)).encryptor()
    raw = (b"MCB\x01\x01\0\0\0" + bytes.fromhex(public_hex(ephemeral)) +
           bytes.fromhex(public_hex(seed)) + iv + cipher.update(encoded) + cipher.finalize())
    return raw + hmac.new(hashlib.sha256(node_backup.AUTHENTICATION_DOMAIN + shared).digest(), raw,
                          hashlib.sha256).digest()


def image():
    payload = b"meshcore-esp-target-v1:xiao-esp32s3:firmware"
    header = bytearray(24)
    header[0:2] = bytes((0xe9, 1))
    struct.pack_into("<H", header, 12, 9)
    raw = bytes(header) + struct.pack("<II", 0x3f400000, len(payload)) + payload
    checksum = 0xef
    for byte in payload:
        checksum ^= byte
    return raw + bytes(15 - len(raw) % 16) + bytes((checksum,))


class RadioHandler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, value, code=200):
        raw = json.dumps(value).encode() if isinstance(value, dict) else value.encode()
        self.send_response(code)
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def disconnect(self):
        self.connection.shutdown(socket.SHUT_RDWR)
        self.connection.close()

    def do_GET(self):
        radio = self.server.radio
        if self.path == "/admin/update":
            self.reply(radio.status())
        elif self.path == "/api/status":
            now = time.monotonic()
            if now - radio.last_dashboard < radio.dashboard_min_interval:
                self.reply({"error": "poll no faster than twice per second"}, 429)
                return
            radio.last_dashboard = now
            radio.dashboard_successes += 1
            if radio.dashboard_unavailable_before_restart and not radio.booted:
                self.reply({"error": "Dashboard unavailable before restart"}, 503)
                return
            key = "f" * 64 if radio.changed_identity and radio.booted else "1" * 64
            self.reply({"roles": [{"role": "repeater", "name": "test-radio", "public_key": key, "ready": True}],
                        "uptime_ms": radio.boot_uptime_ms if radio.booted else radio.initial_uptime_ms,
                        "profile": {"frequency_hz": 900000000, "generation": int(radio.booted)}})
        else:
            self.reply("unknown", 404)

    def do_POST(self):
        radio = self.server.radio
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        radio.posts.append((self.path, body))
        if self.path == "/admin/login":
            now = time.monotonic()
            if radio.reboots and radio.limit_reconnect:
                radio.limit_reconnect = False
                self.reply("Wait before login", 429)
                return
            if now - radio.last_login < radio.min_login_interval:
                self.reply({"error": "Administrator login rate limit; try later"}, 429)
                return
            radio.last_login = now
            self.reply("a" * 32)
        elif self.path == "/admin/logout":
            self.reply("OK")
        elif self.path == "/admin/command":
            command = body.decode()
            if command.startswith("key ") and command.endswith(" pending"):
                self.reply("KEY pending" if radio.pending_identity else "Error: identity or pending key unavailable")
            elif command == "ver":
                self.reply(radio.version)
            elif command == "bot contacts flush":
                self.reply("Error: learned contacts checkpoint failed; dirty=1" if radio.flush_failure
                           else "Saved learned contacts; dirty=0")
            elif command == "packet 1 status":
                self.reply("runtime=none saved=0 live=0 sealed=0")
            elif command == "packet 1 hash":
                self.reply("empty")
            elif command == "packet 1 budget":
                self.reply("1 100000 20000 9")
            elif command == "packet 0 status":
                self.reply(f"runtime=wasm saved={int(radio.sampler_enabled)} live={int(radio.sampler_enabled)} sealed=0")
            elif command == "packet 0 hash":
                self.reply("b" * 64)
            elif command == "packet 0 budget":
                self.reply("1 100000 20000 9")
            elif command.startswith("packet 0 enable "):
                radio.sampler_enabled = command.endswith("on")
                self.reply("Saved packet enable state")
            elif command.endswith(" status") and command.startswith("source"):
                size = 200 if radio.booted else 100
                slot = 3 if radio.bundled else 0
                self.reply(f"gen=7 active={slot} prev=3 size={size if radio.bundled else 100} upload=none next=0/0; source durably saved and active")
            elif command.endswith(" hash") and command.startswith("source"):
                hashed = "d" * 64 if radio.booted and (radio.changed_source or radio.bundled) else "c" * 64
                self.reply("SHA256 " + hashed + " gen=7")
            elif " list " in command:
                offset = command.rsplit(" ", 1)[1]
                self.reply("rules=0 next=" + offset)
            else:
                self.reply("saved " + command)
        elif self.path == "/admin/update":
            record = json.loads(radio.receipt.read_text())
            assert record["upload_attempted"] is True
            assert record.get("sampler_restore_pending", False) == record.get("sampler", {}).get("enabled", False)
            assert bool(self.headers.get("X-Mast-Allow-Unsaved-State")) == record["allow_unsaved_state"]
            radio.uploads += 1
            if radio.http_flush_failure:
                self.reply({"error": "Native state flush failed before update; inspect native role storage and bot contacts"}, 503)
                return
            radio.uploaded = True
            radio.digest = self.headers["X-Mast-SHA256"]
            radio.size = len(body)
            if radio.lost_upload:
                self.disconnect()
            else:
                self.reply(radio.status())
        elif self.path == "/admin/restart/force":
            record = json.loads(radio.receipt.read_text())
            assert record["restart_attempted"] is True
            assert body == b""
            radio.force_requests += 1
            radio.force_pending = True
            if radio.force_lost_reply:
                self.disconnect()
            else:
                self.reply({"force_restart_pending": True}, 202)
        elif self.path == "/admin/update/reboot":
            record = json.loads(radio.receipt.read_text())
            assert record["reboot_attempted"] is True
            radio.reboots += 1
            if radio.reboot_release is not None:
                radio.reboot_started.set()
                radio.reboot_release.wait(5)
            radio.booted = not radio.stuck_reboot
            if radio.lost_reboot:
                self.disconnect()
            else:
                self.reply({"reboot": True})
        else:
            self.reply("unknown", 404)


class Radio:
    def __init__(self):
        self.posts = []
        self.last_login = self.min_login_interval = 0
        self.limit_reconnect = False
        self.uploads = self.reboots = 0
        self.uploaded = self.booted = False
        self.digest, self.size = "", 0
        self.current = "0" * 64
        self.initial_state = "idle"
        self.sampler_enabled = True
        self.reboot_started = threading.Event()
        self.reboot_release = None
        self.flush_failure = self.lost_upload = self.lost_reboot = self.stuck_reboot = False
        self.dashboard_unavailable_before_restart = False
        self.last_dashboard = self.dashboard_min_interval = self.dashboard_successes = 0
        self.initial_uptime_ms, self.boot_uptime_ms = 100000, 1000
        self.force_wrong_image = self.force_missing_boot_id = False
        self.force_supported = True
        self.force_pending = self.force_hold = self.force_lost_reply = False
        self.force_requests = 0
        self.force_polls = 3
        self.unsaved_supported = True
        self.http_flush_failure = False
        self.version = "aspen-0.1.21 (build)"
        self.changed_identity = self.changed_source = self.bundled = self.pending_identity = False

    def status(self):
        if self.force_pending and not self.force_hold:
            self.force_polls -= 1
            if self.force_polls <= 0:
                self.booted = True
                self.force_pending = False
        return {"running_sha256": self.digest if self.booted and self.uploaded and not self.force_wrong_image else self.current,
                "running_size": self.size if self.booted and self.uploaded else 100, "running_hash_error": "",
                "state": "idle" if self.booted else ("verified" if self.uploaded else self.initial_state),
                "boot_id": None if self.force_missing_boot_id else ("1" * 16 if self.booted else "0" * 16),
                "force_restart_supported": self.force_supported, "force_restart_pending": self.force_pending,
                "unsaved_state_supported": self.unsaved_supported, "boot_health": "healthy", "reboot_ready": self.uploaded and not self.booted,
                "sha256": self.digest, "received": self.size, "size": self.size}


class MaintenanceTests(unittest.TestCase):
    def setUp(self):
        delay = patch.object(maintenance, "COMMAND_DELAY", 0)
        delay.start()
        self.addCleanup(delay.stop)
        self.directory = tempfile.TemporaryDirectory()
        root = Path(self.directory.name)
        self.radio = Radio()
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), RadioHandler)
        self.server.radio = self.radio
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.args = SimpleNamespace(action="update", url=f"http://127.0.0.1:{self.server.server_port}",
                                    password_file=root / "password", receipt=root / "receipt.json", wait=1,
                                    poll_interval=.1, image=root / "firmware.bin", build_manifest=root / "manifest.json",
                                    key_file=root / "operator.seed", backup=root / "backup.mcb",
                                    expected_current_sha256="0" * 64, target="xiao-esp32s3",
                                    retain_command=[], sampler_slot=0, sampler_sha256="b" * 64,
                                    allow_unsaved_state=False)
        seed = bytes(range(32))
        for path, raw in ((self.args.password_file, b"password"), (self.args.key_file, seed),
                          (self.args.backup, backup(seed)), (self.args.image, image())):
            path.write_bytes(raw)
            path.chmod(0o600)
        self.radio.receipt = self.args.receipt
        self.args.build_manifest.write_text(json.dumps({"files": [{"name": "firmware.bin",
            "bytes": len(image()), "sha256": hashlib.sha256(image()).hexdigest()}]}))

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()
        self.directory.cleanup()

    def receipt(self):
        return json.loads(self.args.receipt.read_text())

    def force_args(self):
        return SimpleNamespace(action="force-restart", url=self.args.url,
                               password_file=self.args.password_file, receipt=self.args.receipt,
                               wait=1, poll_interval=.1, expected_current_sha256=self.radio.current)

    def test_radio_state_accepts_disabled_roles_only(self):
        key = "ab" * 32
        roles = [{"role": "repeater", "name": "r", "public_key": key, "ready": True, "state": "running"},
                 {"role": "observer", "name": "o", "public_key": None, "ready": False, "state": "disabled"}]
        state = maintenance.radio_state(None, {"roles": roles, "profile": {"generation": 1}})
        self.assertFalse(state["identities"]["observer"]["ready"])
        roles[1]["state"] = "starting"
        with self.assertRaisesRegex(ValueError, "not all ready"):
            maintenance.radio_state(None, {"roles": roles, "profile": {}})

    def test_force_restart_refuses_unsupported_radio_before_restart_post(self):
        self.radio.force_supported = False
        with self.assertRaisesRegex(ValueError, "does not support"):
            maintenance.maintain(self.force_args())
        self.assertEqual(self.radio.force_requests, 0)
        self.assertNotIn("restart_attempted", self.receipt())

    def test_force_restart_refuses_wrong_current_hash(self):
        args = self.force_args()
        args.expected_current_sha256 = "f" * 64
        with self.assertRaisesRegex(ValueError, "Running application differs"):
            maintenance.maintain(args)
        self.assertEqual(self.radio.force_requests, 0)

    def test_force_restart_current_image_waits_for_uptime_drop_without_flush(self):
        self.radio.flush_failure = True
        self.radio.min_login_interval = 60
        self.assertTrue(maintenance.maintain(self.force_args()))
        record = self.receipt()
        self.assertTrue(record["complete"])
        self.assertEqual(record["before_update"]["running_sha256"], record["after_update"]["running_sha256"])
        self.assertNotEqual(record["before_update"]["boot_id"], record["after_update"]["boot_id"])
        self.assertEqual(self.radio.force_requests, 1)
        self.assertFalse(any(path == "/admin/command" for path, _ in self.radio.posts))
        self.assertEqual(sum(path == "/admin/login" for path, _ in self.radio.posts), 1)

    def test_force_restart_boots_staged_verified_application(self):
        self.radio.uploaded = True
        self.radio.digest, self.radio.size = "e" * 64, 200
        maintenance.maintain(self.force_args())
        self.assertEqual(self.receipt()["expected_target"], {"sha256": "e" * 64, "size": 200})
        self.assertEqual(self.receipt()["after_update"]["running_sha256"], "e" * 64)
        self.assertEqual(self.radio.uploads, 0)

    def test_force_restart_lost_reply_resume_never_repeats_request(self):
        self.radio.force_hold = self.radio.force_lost_reply = True
        args = self.force_args()
        with self.assertRaisesRegex(TimeoutError, "restart has not returned healthy"):
            maintenance.maintain(args)
        self.assertFalse(self.receipt()["complete"])
        self.assertTrue(self.receipt()["restart_attempted"])
        self.assertIn("restart_failure", self.receipt())
        self.radio.booted = True
        args.action = "resume"
        maintenance.maintain(args)
        self.assertTrue(self.receipt()["complete"])
        self.assertEqual(self.radio.force_requests, 1)

    def test_force_restart_recovers_with_dashboard_unavailable_before_boot(self):
        self.radio.dashboard_unavailable_before_restart = True
        maintenance.maintain(self.force_args())
        self.assertTrue(self.receipt()["complete"])
        self.assertEqual(self.radio.force_requests, 1)

    def test_force_restart_low_initial_uptime_uses_boot_identifier(self):
        self.radio.initial_uptime_ms = 10
        self.radio.boot_uptime_ms = 40000
        maintenance.maintain(self.force_args())
        self.assertTrue(self.receipt()["complete"])
        self.assertGreater(self.receipt()["after_uptime_ms"], self.radio.initial_uptime_ms)
        self.assertNotEqual(self.receipt()["before_update"]["boot_id"], self.receipt()["after_update"]["boot_id"])

    def test_force_restart_refuses_missing_boot_identifier(self):
        self.radio.force_missing_boot_id = True
        with self.assertRaisesRegex(ValueError, "boot identifier unavailable"):
            maintenance.maintain(self.force_args())
        self.assertEqual(self.radio.force_requests, 0)

    def test_force_restart_wrong_staged_application_does_not_complete(self):
        self.radio.uploaded = True
        self.radio.digest, self.radio.size = "e" * 64, 200
        self.radio.force_wrong_image = True
        with self.assertRaisesRegex(TimeoutError, "restart has not returned healthy"):
            maintenance.maintain(self.force_args())
        self.assertFalse(self.receipt()["complete"])
        self.assertEqual(self.radio.force_requests, 1)

    def test_force_restart_healthy_old_image_is_not_restart_success(self):
        self.radio.force_hold = True
        with self.assertRaisesRegex(TimeoutError, "restart has not returned healthy"):
            maintenance.maintain(self.force_args())
        self.assertFalse(self.receipt()["complete"])
        self.assertEqual(self.radio.force_requests, 1)

    def test_application_update_authenticates_backup_and_retains_state(self):
        # Use the public CLI for one representative backup -> status -> update workflow.
        with patch.object(sys, "argv", ["admin.py", "backup", "inspect", str(self.args.backup),
                                       "--key-file", str(self.args.key_file)]), \
                patch("sys.stdout", new_callable=io.StringIO) as output:
            cli.main()
            self.assertEqual(json.loads(output.getvalue())["records"], 2)
        connection = ["admin.py", "--web", self.args.url, "--password-file", str(self.args.password_file)]
        with patch.object(sys, "argv", connection + ["firmware", "status"]), \
                patch("sys.stdout", new_callable=io.StringIO) as output:
            cli.main()
            self.assertEqual(json.loads(output.getvalue())["running_sha256"], self.radio.current)
        arguments = connection + ["firmware", "update", "--image", str(self.args.image),
            "--build-manifest", str(self.args.build_manifest), "--key-file", str(self.args.key_file),
            "--backup", str(self.args.backup), "--receipt", str(self.args.receipt),
            "--expected-current-sha256", self.args.expected_current_sha256,
            "--sampler-slot", "0", "--sampler-sha256", "b" * 64, "--wait", "1", "--poll-interval", ".1"]
        with patch.object(sys, "argv", arguments), patch("sys.stdout", new_callable=io.StringIO):
            cli.main()
        record = self.receipt()
        self.assertTrue(record["complete"])
        self.assertTrue(record["contacts_flushed"])
        self.assertEqual(record["backup"]["records"], 2)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))
        self.assertTrue(self.radio.sampler_enabled)
        self.assertFalse(record["sampler_restore_pending"])
        self.assertEqual(self.args.receipt.stat().st_mode & 0o777, 0o600)
        self.assertNotIn("password", self.args.receipt.read_text())
        self.assertNotIn(bytes(range(32)).hex(), self.args.receipt.read_text())

    def test_rate_limited_login_after_reboot_only_retries_the_health_poll(self):
        self.radio.limit_reconnect = True
        maintenance.maintain(self.args)
        self.assertFalse(self.radio.limit_reconnect)
        self.assertTrue(self.receipt()["complete"])
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))

    def test_lost_upload_and_reboot_replies_are_never_replayed(self):
        self.radio.lost_upload = self.radio.lost_reboot = True
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))
        self.args.action = "resume"
        maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))

    def test_uncertain_reboot_resume_checks_only(self):
        self.radio.stuck_reboot = True
        with self.assertRaisesRegex(TimeoutError, "has not returned healthy"):
            maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["reboot_attempted"])
        self.assertTrue(self.receipt()["sampler_restore_pending"])
        self.radio.booted = True
        self.args.action = "resume"
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertTrue(self.radio.sampler_enabled)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))

    def test_resume_reuses_session_under_login_rate_limit(self):
        self.radio.stuck_reboot = True
        with self.assertRaises(TimeoutError):
            maintenance.maintain(self.args)
        self.radio.booted = True
        self.radio.last_login = 0
        self.radio.min_login_interval = 60
        self.radio.posts.clear()
        self.args.action = "resume"
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertTrue(self.radio.sampler_enabled)
        paths = [path for path, _ in self.radio.posts]
        self.assertEqual(paths.count("/admin/login"), 1)
        self.assertEqual(paths.count("/admin/logout"), 1)
        self.assertNotIn("/admin/update/reboot", paths)
        self.assertNotIn("/admin/update", paths)

    def test_retention_reuses_ready_snapshot_under_dashboard_rate_limit(self):
        self.radio.dashboard_min_interval = .5
        self.args.wait = 2
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertEqual(self.radio.dashboard_successes, 2)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))

    def test_finish_initial_failure_closes_session_once(self):
        maintenance.maintain(self.args)
        record = self.receipt()
        record.pop("reboot_attempted")
        self.radio.booted = False
        self.radio.current = "f" * 64
        self.radio.posts.clear()
        client = node_backup.HttpClient(self.args.url, b"password")
        with self.assertRaisesRegex(ValueError, "Running application changed"):
            maintenance.finish(client, record, self.args.receipt,
                               lambda: self.fail("Initial failure must not reconnect"),
                               time.monotonic() + 1, .1)
        paths = [path for path, _ in self.radio.posts]
        self.assertEqual(paths.count("/admin/login"), 1)
        self.assertEqual(paths.count("/admin/logout"), 1)

    def test_resume_after_verified_upload_sends_one_unattempted_reboot(self):
        with patch.object(maintenance, "finish", side_effect=TimeoutError("interrupted before reboot")):
            with self.assertRaisesRegex(TimeoutError, "interrupted before reboot"):
                maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["upload_attempted"])
        self.assertNotIn("reboot_attempted", self.receipt())
        self.args.action = "resume"
        maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))
        self.assertTrue(self.receipt()["complete"])

    def test_concurrent_resumes_share_one_receipt_lock_and_only_one_reboot(self):
        with patch.object(maintenance, "finish", side_effect=TimeoutError("interrupted before reboot")):
            with self.assertRaises(TimeoutError):
                maintenance.maintain(self.args)
        self.args.action = "resume"
        self.args.wait = 5
        self.radio.reboot_release = threading.Event()
        barrier = threading.Barrier(3)
        def resume():
            barrier.wait(timeout=5)
            try:
                maintenance.maintain(self.args)
            except ValueError as error:
                return str(error)
            return "complete"
        with ThreadPoolExecutor(max_workers=2) as executor:
            futures = [executor.submit(resume) for _ in range(2)]
            barrier.wait(timeout=5)
            try:
                self.assertTrue(self.radio.reboot_started.wait(5))
            finally:
                self.radio.reboot_release.set()
            results = [future.result(timeout=5) for future in futures]
        self.assertEqual(results.count("complete"), 1)
        self.assertTrue(any("receipt is already in use" in result for result in results))
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 1))
        self.assertTrue(self.receipt()["complete"])
        lock = Path(str(self.args.receipt) + ".lock")
        self.assertEqual(lock.stat().st_mode & 0o777, 0o600)

    def test_resume_refuses_reboot_if_baseline_changed(self):
        with patch.object(maintenance, "finish", side_effect=TimeoutError("interrupted before reboot")):
            with self.assertRaises(TimeoutError):
                maintenance.maintain(self.args)
        self.radio.current = "a" * 64
        self.args.action = "resume"
        with self.assertRaisesRegex(ValueError, "changed since preflight"):
            maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (1, 0))

    def test_baseline_hash_mismatch_refuses_every_radio_write(self):
        self.radio.current = "a" * 64
        with self.assertRaisesRegex(ValueError, "Running application differs"):
            maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (0, 0))
        self.assertTrue(self.radio.sampler_enabled)
        self.assertFalse(any(path == "/admin/command" for path, _ in self.radio.posts))

    def test_build_manifest_mismatch_refuses_connection(self):
        self.args.build_manifest.write_text('{"files":[]}')
        with self.assertRaisesRegex(ValueError, "build manifest"):
            maintenance.maintain(self.args)
        self.assertEqual(self.radio.posts, [])

    def test_corrupt_authenticated_backup_refuses_connection(self):
        raw = bytearray(self.args.backup.read_bytes())
        raw[-1] ^= 1
        self.args.backup.write_bytes(raw)
        with self.assertRaisesRegex(ValueError, "authentication failed"):
            maintenance.maintain(self.args)
        self.assertEqual(self.radio.posts, [])

    def identity(self, value):
        metadata = json.loads(self.args.build_manifest.read_text())
        metadata["identity"] = value
        self.args.build_manifest.write_text(json.dumps(metadata))

    def test_older_application_is_refused_before_upload_or_sampler_pause(self):
        self.identity("aspen-0.1.20")
        with self.assertRaisesRegex(ValueError, "older than the running 0.1.21.*--allow-downgrade"):
            maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (0, 0))
        commands = [body for path, body in self.radio.posts if path == "/admin/command"]
        self.assertNotIn(b"packet 0 enable off", commands)
        self.assertNotIn(b"bot contacts flush", commands)

    def test_explicit_downgrade_is_recorded_and_proceeds(self):
        self.identity("aspen-0.1.20")
        self.args.allow_downgrade = True
        maintenance.maintain(self.args)
        record = self.receipt()
        self.assertEqual((record["candidate_version"], record["running_version"]), ("0.1.20", "0.1.21"))
        self.assertEqual(self.radio.uploads, 1)

    def test_same_version_needs_no_flag(self):
        self.identity("aspen-0.1.21")
        maintenance.maintain(self.args)
        self.assertEqual(self.radio.uploads, 1)

    def test_newer_version_needs_no_flag(self):
        self.identity("aspen-0.2.0")
        maintenance.maintain(self.args)
        self.assertEqual(self.radio.uploads, 1)

    def test_manifest_without_identity_keeps_existing_behaviour(self):
        maintenance.maintain(self.args)
        self.assertNotIn("candidate_version", self.receipt())

    def test_failed_contact_flush_refuses_upload_and_leaves_sampler_enabled(self):
        self.radio.flush_failure = True
        with self.assertRaisesRegex(ValueError, "checkpoint failed"):
            maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (0, 0))
        self.assertTrue(self.radio.sampler_enabled)
        commands = [body for path, body in self.radio.posts if path == "/admin/command"]
        self.assertLess(commands.index(b"packet 0 enable off"), commands.index(b"bot contacts flush"))
        self.assertLess(commands.index(b"bot contacts flush"), commands.index(b"packet 0 enable on"))
        self.assertFalse(self.receipt()["sampler_restore_pending"])

    def test_explicit_unsaved_state_recovery_records_intent_before_upload(self):
        self.args.allow_unsaved_state = True
        self.radio.flush_failure = True
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["allow_unsaved_state"])
        self.assertFalse(self.receipt()["contacts_flushed"])
        self.assertEqual(self.radio.uploads, 1)

    def test_new_recovery_after_failed_update_uses_a_new_receipt(self):
        self.radio.initial_state = "failed"
        self.args.allow_unsaved_state = True
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertEqual(self.receipt()["before_update"]["state"], "failed")
        self.assertEqual(self.radio.uploads, 1)
        self.assertEqual(self.radio.reboots, 1)

    def test_active_update_refuses_a_new_upload(self):
        for state in ("receiving", "verified"):
            with self.subTest(state=state):
                self.radio.initial_state = state
                self.args.receipt = self.args.receipt.with_name(state + ".json")
                with self.assertRaisesRegex(ValueError, "update active"):
                    maintenance.maintain(self.args)
                self.assertEqual(self.radio.uploads, 0)

    def test_unsaved_recovery_refuses_old_backup(self):
        self.args.allow_unsaved_state = True
        old = time.time() - 3601
        os.utime(self.args.backup, (old, old))
        with self.assertRaisesRegex(ValueError, "last hour"):
            maintenance.maintain(self.args)
        self.assertEqual(self.radio.posts, [])

    def test_unsaved_recovery_refuses_unsupported_radio(self):
        self.args.allow_unsaved_state = True
        self.radio.unsaved_supported = False
        with self.assertRaisesRegex(ValueError, "does not support"):
            maintenance.maintain(self.args)
        self.assertEqual(self.radio.uploads, 0)

    def test_http_failure_records_actionable_error_without_replaying_upload(self):
        self.radio.http_flush_failure = True
        with self.assertRaisesRegex(ValueError, "Upload is not verified"):
            maintenance.maintain(self.args)
        self.assertEqual(self.receipt()["upload_failure"]["status"], 503)
        self.assertIn("Native state flush failed", self.receipt()["upload_failure"]["error"])
        self.assertEqual(self.radio.uploads, 1)
        self.assertNotIn("reboot_attempted", self.receipt())


    def test_retained_identity_mismatch_fails_with_sampler_restored(self):
        self.radio.changed_identity = True
        with self.assertRaisesRegex(ValueError, "role identities"):
            maintenance.maintain(self.args)
        self.assertFalse(self.receipt()["complete"])
        self.assertTrue(self.radio.sampler_enabled)

    def test_bundled_program_can_change_but_selected_custom_program_cannot(self):
        self.radio.bundled = True
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.args.receipt.unlink()
        self.radio.booted = self.radio.uploaded = self.radio.bundled = False
        self.radio.changed_source = True
        with self.assertRaisesRegex(ValueError, "source, source wasm"):
            maintenance.maintain(self.args)
        self.assertFalse(self.receipt()["complete"])

    def test_existing_receipt_is_never_overwritten(self):
        self.args.receipt.write_text("existing receipt")
        self.args.receipt.chmod(0o600)
        with self.assertRaises(FileExistsError):
            maintenance.maintain(self.args)
        self.assertEqual(self.args.receipt.read_text(), "existing receipt")
        self.assertEqual(self.radio.posts, [])

    def test_default_update_preserves_packet_program_without_pausing_it(self):
        self.args.sampler_slot = self.args.sampler_sha256 = None
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertTrue(self.radio.sampler_enabled)
        self.assertFalse(any(body.startswith(b"packet 0 enable") for _, body in self.radio.posts))

    def test_disabled_pinned_sampler_stays_disabled(self):
        self.radio.sampler_enabled = False
        maintenance.maintain(self.args)
        self.assertTrue(self.receipt()["complete"])
        self.assertFalse(self.radio.sampler_enabled)
        self.assertFalse(any(body.startswith(b"packet 0 enable") for _, body in self.radio.posts))

    def test_pending_identity_refuses_upload_before_restart_can_apply_it(self):
        self.radio.pending_identity = True
        with self.assertRaisesRegex(ValueError, "Pending identity"):
            maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (0, 0))
        self.assertTrue(self.radio.sampler_enabled)

    def test_unknown_sampler_is_not_paused(self):
        self.args.sampler_sha256 = "a" * 64
        with self.assertRaisesRegex(ValueError, "sampler hash differs"):
            maintenance.maintain(self.args)
        self.assertEqual((self.radio.uploads, self.radio.reboots), (0, 0))
        self.assertTrue(self.radio.sampler_enabled)


class RoleFaultTests(unittest.TestCase):
    def test_unready_roles_keep_the_reported_fault(self):
        roles = [{"role": "bot", "state": "running", "ready": True, "fault": None},
                 {"role": "observer", "state": "disabled", "ready": False, "fault": None},
                 {"role": "command-bot", "state": "fault", "ready": False,
                  "fault": "Repeater monitor policy unavailable"}]
        self.assertEqual(maintenance.unready_roles(roles), [
            {"role": "command-bot", "state": "fault", "fault": "Repeater monitor policy unavailable"}])
        self.assertEqual(maintenance.unready_roles(None), [])


if __name__ == "__main__":
    unittest.main()
