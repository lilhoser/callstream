import io
import json
from pathlib import Path
import socket
import struct
from tempfile import TemporaryDirectory
from threading import Thread
import unittest
import wave

import callstream


def write_call(root, sample_rate=8000):
    wav_file = root / "test.wav"
    with wave.open(str(wav_file), "wb") as wav:
        wav.setparams((1, 2, sample_rate, 0, "NONE", "not compressed"))
        wav.writeframes(b"\x08\x00\xfe\xff" * 4)
    return {
        "type": "call.concluded",
        "path": "test",
        "system": 0,
        "call": {
            "call_num": 11, "short_name": "test", "talkgroup": 123, "freq": 773781250,
            "start_time": 1000, "stop_time": 1000,
            "start_time_ms": 1000123, "stop_time_ms": 1000124,
        },
        "files": {"wav": str(wav_file)},
    }


class CallstreamPluginTest(unittest.TestCase):
    def test_rejects_wav_with_the_wrong_sample_rate(self):
        with TemporaryDirectory() as folder:
            root = Path(folder).resolve()
            with self.assertRaisesRegex(ValueError, "8000 Hz"):
                callstream.make_payload(write_call(root, sample_rate=16000), root)

    def test_sends_a_concluded_recording_with_unverified_evidence(self):
        with TemporaryDirectory() as folder, socket.socket() as listener:
            root = Path(folder).resolve()
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(4)
            received = []

            def receive():
                with listener.accept()[0] as client:
                    client.settimeout(4)
                    with client.makefile("rb") as stream:
                        received.append(stream.read())

            peer = Thread(target=receive, daemon=True)
            peer.start()
            events = [
                {"type": "hello", "api": 1, "capture_dir": str(root),
                 "config": {"port": listener.getsockname()[1]}},
                write_call(root),
                {"type": "shutdown", "grace_s": 3},
            ]
            response = io.StringIO()
            status = callstream.run_plugin(io.StringIO("\n".join(map(json.dumps, events))), response)
            peer.join(timeout=4)

            self.assertEqual(0, status)
            self.assertFalse(peer.is_alive())
            self.assertEqual(1, len(received))
            data = received[0]
            magic, json_length, samples = struct.unpack("<4sQI", data[:16])
            metadata = json.loads(data[16:16 + json_length])
            self.assertEqual((b"PZZA", 8), (magic, samples))
            self.assertEqual(b"\x08\x00\xfe\xff" * 4, data[16 + json_length:])
            self.assertEqual(4, metadata["SchemaVersion"])
            self.assertEqual("unknown", metadata["ChannelAssignmentStart"])
            self.assertFalse(metadata["BeginsChannelAssignment"])
            self.assertEqual(1000123, metadata["StartTimeMs"])
            self.assertEqual([], metadata["Transmissions"])
            self.assertIn('"outcome": "ok"', response.getvalue())


if __name__ == "__main__":
    unittest.main()
