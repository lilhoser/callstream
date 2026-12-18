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
    def payload(self, assignment, spans):
        with TemporaryDirectory() as folder:
            root = Path(folder).resolve()
            event = write_call(root)
            event["call"].update(channel_assignment_start=assignment, saved_transmissions=spans,
                                 phase2_tdma=1, tdma_slot=1, clean_voice_pct=93.5,
                                 audio_normalized=True, errorList=[{"pos": 0, "frames": 2}])
            header, data, pcm = callstream.make_payload(event, root)
            self.assertEqual(struct.unpack("<4sQI", header), (b"PZZA", len(data), 8))
            self.assertEqual(len(pcm), 16)
            return json.loads(data)

    def test_saved_ranges_and_assignment(self):
        spans = [dict(start_sample=0, sample_count=3, first_ms=1000123, last_ms=1000123,
                      source=7, error_count=2, frames=3, bad_frames=1),
                 dict(start_sample=3, sample_count=5, first_ms=1000124, last_ms=1000124)]
        for label in ("grant", "update", "unknown"):
            meta = self.payload(label, spans)
            a, b = meta["Transmissions"]
            self.assertEqual(meta["AudioMappingStatus"], "exact_reconstructed")
            self.assertEqual(meta["PossiblyIncompleteTransmissionStartTimeMs"],
                             1000123 if label == "update" else None)
            self.assertEqual(a["StartStatus"], {"grant": "observed_boundary", "update": "possibly_incomplete",
                                               "unknown": "unknown"}[label])
            self.assertEqual(b["StartStatus"], "unknown" if label == "unknown" else "observed_boundary")
            self.assertEqual((a["SourceId"], a["ErrorCount"], a["BadFrameCount"], a["TdmaSlot"]), (7, 2, 1, 1))
            self.assertIsNone(b["SourceId"])
            self.assertFalse(b["ErrorCountAvailable"])
            self.assertFalse(a["SpikeCountAvailable"])
            self.assertTrue(meta["ProReception"]["audio_normalized"])
            self.assertEqual(meta["ProReception"]["clean_voice_pct"], 93.5)

    def test_invalid_span_preserves_only_the_parent(self):
        for change in (dict(start_sample=1), dict(sample_count=7), dict(sample_count=9),
                       dict(last_ms=1), dict(source=-1), dict(sample_count=True)):
            span = dict(start_sample=0, sample_count=8, first_ms=1000123, last_ms=1000124)
            span.update(change)
            meta = self.payload("update", [span])
            self.assertEqual(meta["AudioMappingStatus"], "unavailable")
            self.assertEqual(meta["Transmissions"], [])
            self.assertIn("mapping_error", meta["ProReception"])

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
