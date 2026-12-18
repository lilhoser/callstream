import dataclasses
import io
import json
import os
from pathlib import Path
import socket
from tempfile import TemporaryDirectory
from threading import Event
import unittest
from unittest.mock import patch

import callstream
import callstream_archive as ar
from test_callstream import write_call


class ArchiveTests(unittest.TestCase):
    def setUp(self):
        work = TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name).resolve()
        self.folder = self.root / "queue"
        self.config = self.root / "private.json"
        self.options = dict(host="archive.example.invalid", user="test", root="radio",
                            host_key_sha256="SHA256:" + "A" * 43, spool_dir=str(self.folder),
                            password_file=str(self.root / "unavailable"))
        self.config.write_text(json.dumps(self.options))
        self.config.chmod(0o600)
        self.settings = ar.Settings.read(self.config)
        self.event = write_call(self.root)
        self.warnings = []

    def start(self, settings=None):
        queue = ar.Archive(settings or self.settings, self.warnings.append)
        self.addCleanup(queue.close, 1)
        return queue

    def test_tcp_receives_exactly_the_archived_packet_during_an_outage(self):
        failed = Event()

        def offline(*args):
            failed.set()
            raise OSError("sensitive error")

        with socket.socket() as server, patch.object(ar, "upload", offline):
            server.bind(("127.0.0.1", 0))
            server.listen()
            server.settimeout(3)
            queue = self.start()
            dest = callstream.Destination(*server.getsockname(), self.root)
            callstream.send_call(self.event, dest, queue)
            with server.accept()[0] as conn, conn.makefile("rb") as f:
                sent = f.read()
            self.assertTrue(failed.wait(2))
            queue.close(2)
        self.assertFalse(queue.worker.is_alive())
        self.assertEqual(sent, b"".join(callstream.make_payload(self.event, self.root)))
        self.assertEqual([sent], [path.read_bytes() for path in self.folder.glob("*.bin")])
        self.assertNotIn("sensitive", str(self.warnings))
        self.assertIn("pending", str(self.warnings))

        replayed = []
        done = Event()

        def retry(cfg, path):
            replayed.append(path.read_bytes())
            done.set()

        with patch.object(ar, "upload", retry):
            restarted = self.start()
            self.assertTrue(done.wait(2))
            restarted.close(2)
        self.assertEqual([sent], replayed)
        self.assertEqual([], list(self.folder.glob("*.bin")))
        self.assertEqual(0, restarted.used)

    def test_failed_tcp_preserves_archive_and_same_second_calls_are_unique(self):
        with patch.object(ar, "upload", side_effect=OSError), \
                patch.object(socket, "create_connection", side_effect=ConnectionRefusedError), \
                patch.object(ar, "datetime", wraps=ar.datetime) as clock:
            from datetime import datetime
            clock.now.return_value = datetime(2026, 1, 3, 4, 10, 11)
            q = self.start()
            dest = callstream.Destination("127.0.0.1", 1234, self.root)
            for _ in range(2):
                with self.assertRaises(ConnectionRefusedError):
                    callstream.send_call(self.event, dest, q)
            q.close(2)
        files = list(self.folder.glob("*.bin"))
        self.assertEqual(2, len(files))
        self.assertTrue(all(f.name.startswith("2026-01-03-041011-") for f in files))
        for f in files:
            self.assertEqual("radio/2026/1/3/4/" + f.name, ar._remote_path("radio", f.name))
            self.assertEqual(f.read_bytes(), b"".join(callstream.make_payload(self.event, self.root)))
        with self.assertRaises(ValueError):
            self.start(dataclasses.replace(self.settings, host="other.example.invalid"))

    def test_quota_rejection_does_not_turn_successful_tcp_into_a_failure(self):
        with patch.object(ar, "upload") as upload, patch.object(socket, "create_connection") as connect:
            queue = self.start(dataclasses.replace(self.settings, max_pending_bytes=1))
            callstream.send_call(self.event, callstream.Destination("localhost", 1000, self.root), queue)
            self.assertEqual(3, connect.return_value.__enter__.return_value.sendall.call_count)
            upload.assert_not_called()
            self.assertIn("BufferError", str(self.warnings))
            self.assertFalse(list(self.folder.glob("*.bin")))

    def test_message_loop_survives_a_missing_credential_config(self):
        with patch.object(socket, "create_connection") as connect:
            hello = dict(type="hello", api=1, capture_dir=str(self.root),
                         config=dict(archive_config=str(self.root / "no-secret-here")))
            messages = (hello, self.event, dict(type="shutdown", grace_s=2))
            out = io.StringIO()
            self.assertEqual(callstream.run_plugin(io.StringIO("\n".join(map(json.dumps, messages))), out), 0)
            self.assertEqual(3, connect.return_value.__enter__.return_value.sendall.call_count)
            self.assertIn("Archive disabled", out.getvalue())
            self.assertIn('"outcome": "ok"', out.getvalue())
            self.assertNotIn("no-secret-here", out.getvalue())

    def test_private_settings_and_destination_validation(self):
        for change in (dict(port=True), dict(root="../bad"), dict(root="x/y"), dict(port=0),
                       dict(root="α"), dict(host_key_sha256="untrusted"),
                       dict(identity_file="/tmp/other"), dict(max_pending_bytes=10**100),
                       dict(spool_dir="../outside"), dict(password_file="relative")):
            self.config.write_text(json.dumps({**self.options, **change}))
            with self.subTest(change=change), self.assertRaises(ValueError):
                ar.Settings.read(self.config)

    @unittest.skipUnless(os.name == "posix", "Linux permissions and process lock")
    def test_private_permissions_and_single_writer(self):
        self.config.chmod(0o644)
        with self.assertRaises(ValueError):
            ar.Settings.read(self.config)
        self.folder.mkdir(mode=0o700)
        self.folder.chmod(0o755)
        with self.assertRaises(ValueError):
            self.start()
        self.folder.chmod(0o700)
        self.start()
        with self.assertRaises(BlockingIOError):
            self.start()


if __name__ == "__main__":
    unittest.main()
