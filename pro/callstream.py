#!/usr/bin/env python3
"""Forward Trunk Recorder Pro call recordings to PizzaWave's Callstream listener."""

from dataclasses import dataclass
import json
from pathlib import Path
from queue import Empty, Full, Queue
import socket
import struct
import sys
from threading import Event, Lock, Thread
import time
import wave


VERSION = "0.4.0"
SAMPLE_RATE = 8000
MAX_SAMPLES = 0xFFFFFE
MAX_PENDING_CALLS = 64
SEND_TIMEOUT_SECONDS = 2.0
MANIFEST = {
    "id": "pizzawave-callstream",
    "name": "PizzaWave Callstream",
    "version": VERSION,
    "description": "Sends completed WAV recordings to PizzaWave using Callstream.",
    "api": 1,
    "subscribe": ["call.concluded"],
    "audio_formats": ["wav"],
    "repository": "https://github.com/lilhoser/callstream",
    "config": {
        "type": "object",
        "properties": {
            "archive_config": {
                "type": "string",
                "title": "Private SFTP archive configuration file (optional)",
                "default": "",
            },
            "host": {
                "type": "string",
                "title": "PizzaWave host",
                "default": "127.0.0.1",
            },
            "port": {
                "type": "integer",
                "title": "Callstream port",
                "default": 9123,
                "minimum": 1,
                "maximum": 65535,
            },
        },
    },
}


@dataclass(frozen=True)
class Destination:
    host: str
    port: int
    capture_dir: Path

    @classmethod
    def from_hello(cls, message):
        if message.get("type") != "hello" or message.get("api") != MANIFEST["api"]:
            raise ValueError("Expected Trunk Recorder Pro plugin protocol 1")
        settings = message.get("config") or {}
        if not isinstance(settings, dict):
            raise ValueError("PizzaWave plugin settings must be an object")
        host = settings.get("host", "127.0.0.1")
        port = settings.get("port", 9123)
        if not isinstance(host, str) or not host.strip():
            raise ValueError("The PizzaWave host is empty")
        if type(port) is not int or not 1 <= port <= 65535:
            raise ValueError("The Callstream port must be an integer from 1 to 65535")
        capture_dir = Path(message["capture_dir"]).resolve()
        return cls(host.strip(), port, capture_dir)


def integer_field(data, key):
    number = data[key]
    if type(number) is not int or not 0 <= number < 2**63:
        raise ValueError(f"Invalid {key}")
    return number


def saved_transmissions(call, samples, assignment):
    """Map only decoder-delimited, post-trim spans, never rounded srcList positions."""
    saved = call.get("saved_transmissions")
    if not saved:
        return []
    if not isinstance(saved, list) or len(saved) > 4096:
        raise ValueError("Invalid transmission array")
    rows = []
    cursor = 0
    for span in saved:
        offset = integer_field(span, "start_sample")
        size = integer_field(span, "sample_count")
        first = integer_field(span, "first_ms")
        last = integer_field(span, "last_ms")
        if (offset != cursor or not size or size > samples - cursor or
                not first or first > last or (rows and first <= rows[-1]["StopTimeMs"])):
            raise ValueError("Inconsistent saved transmission")
        state = ("unknown" if assignment == "unknown" else
                 "possibly_incomplete" if not rows and assignment == "update" else "observed_boundary")
        src = None if span.get("source") is None else integer_field(span, "source")
        errors = None if span.get("error_count") is None else integer_field(span, "error_count")
        row = dict(SourceId=src or None, SourceIdProvenance="unknown", StartStatus=state,
                   Talkgroup=integer_field(call, "talkgroup"), Frequency=integer_field(call, "freq"),
                   TdmaSlot=integer_field(call, "tdma_slot") if call.get("phase2_tdma") else 0,
                   StartTimeMs=first, StopTimeMs=last, StartSample=offset, SampleCount=size,
                   FrameCount=span.get("frames"), BadFrameCount=span.get("bad_frames"),
                   ErrorCountAvailable=errors is not None, SpikeCountAvailable=False)
        if errors is not None:
            row["ErrorCount"] = errors
        rows.append(row)
        cursor += size
    if cursor != samples:
        raise ValueError("Incomplete transmission coverage")
    return rows


def make_payload(event, capture_dir):
    call = event["call"]
    wav_path = Path(event["files"]["wav"]).resolve(strict=True)
    if not wav_path.is_relative_to(capture_dir):
        raise ValueError("Pro's WAV file is outside its capture directory")

    start_time = integer_field(call, "start_time")
    stop_time = integer_field(call, "stop_time")
    start_ms = integer_field(call, "start_time_ms") if call.get("start_time_ms") else start_time * 1000
    stop_ms = integer_field(call, "stop_time_ms") if call.get("stop_time_ms") else stop_time * 1000
    system = call["short_name"]
    system_number = integer_field(event, "system")
    if (not isinstance(system, str) or not system.strip() or len(system) > 200 or
            stop_time < start_time or not start_ms <= stop_ms < 2**63 or
            system_number >= 2**31):
        raise ValueError("Invalid call identity or time range")

    with wave.open(str(wav_path), "rb") as audio:
        if (audio.getnchannels(), audio.getsampwidth(), audio.getframerate()) != (1, 2, SAMPLE_RATE):
            raise ValueError("Expected an 8000 Hz mono 16-bit PCM WAV")
        sample_count = audio.getnframes()
        if not 0 < sample_count <= MAX_SAMPLES:
            raise ValueError("WAV sample count is outside the Callstream limit")
        pcm = audio.readframes(sample_count)
        if len(pcm) != sample_count * 2:
            raise ValueError("WAV ended before its declared sample count")

    assignment = call.get("channel_assignment_start")
    if assignment not in ("grant", "update"):
        assignment = "unknown"

    quality = {key: call[key] for key in (
        "signal", "noise", "snr", "clean_voice_pct", "errorList", "audio_normalized",
        "transmission_id", "phase2_tdma", "tdma_slot") if key in call}
    try:
        rows = saved_transmissions(call, sample_count, assignment)
    except (KeyError, TypeError, ValueError):
        # A corrupt extension must not discard a good parent call or fabricate a span.
        rows = []
        quality["mapping_error"] = "invalid_saved_transmissions"
    metadata = {
        "SchemaVersion": 4,
        "SystemNumber": system_number,
        "SystemShortName": system,
        "CallId": integer_field(call, "call_num"),
        "Talkgroup": integer_field(call, "talkgroup"),
        "Frequency": integer_field(call, "freq"),
        "StartTime": start_time,
        "StopTime": stop_time,
        "StartTimeMs": start_ms,
        "StopTimeMs": stop_ms,
        "SampleRate": SAMPLE_RATE,
        "PatchedTalkgroups": call.get("patched_talkgroups") or [],
        "AudioMappingStatus": "exact_reconstructed" if rows else "unavailable",
        "ProReception": quality,
        "ChannelAssignmentStart": assignment,
        "BeginsChannelAssignment": assignment == "grant",
        "PossiblyIncompleteTransmissionStartTimeMs": (
            rows[0]["StartTimeMs"] if rows and assignment == "update" else None),
        "Transmissions": rows,
    }
    encoded = json.dumps(metadata, separators=(",", ":")).encode("utf-8")
    if len(encoded) > 1024 * 1024:
        raise ValueError("Callstream metadata exceeds one MiB")
    return struct.pack("<4sQI", b"PZZA", len(encoded), sample_count), encoded, pcm


def send_call(event, destination, archive=None):
    parts = make_payload(event, destination.capture_dir)
    try:
        with socket.create_connection(
            (destination.host, destination.port), timeout=SEND_TIMEOUT_SECONDS
        ) as connection:
            for part in parts:
                connection.sendall(part)
    finally:
        # A failed or ambiguous TCP delivery must not drop the archive copy.
        if archive is not None:
            try:
                archive.enqueue(parts)
            except BufferError as error:
                archive.warn(f"Archive copy could not be queued (BufferError: {error})")
            except Exception as error:
                archive.warn(f"Archive copy could not be queued ({type(error).__name__})")


def run_plugin(source, output):
    lock = Lock()

    def emit(kind, **fields):
        with lock:
            print(json.dumps({"type": kind, **fields}), file=output, flush=True)

    try:
        hello = json.loads(source.readline())
        destination = Destination.from_hello(hello)
    except (AttributeError, KeyError, TypeError, ValueError) as error:
        emit("status", state="error", message=str(error))
        return 78

    def warn(message):
        emit("log", level="warning", message=message)

    archive = None
    archive_config = (hello.get("config") or {}).get("archive_config")
    if archive_config:
        try:
            from callstream_archive import Archive, Settings
            archive = Archive(Settings.read(archive_config), warn)
        except Exception as error:
            warn(f"Archive disabled, check configuration ({type(error).__name__})")

    pending = Queue(maxsize=MAX_PENDING_CALLS)
    stopping = Event()

    def deliver():
        while True:
            try:
                event = pending.get(timeout=0.2)
            except Empty:
                if stopping.is_set():
                    break
                continue
            stamp = time.monotonic()
            try:
                send_call(event, destination, archive)
            except (EOFError, KeyError, OSError, TypeError, ValueError, wave.Error) as error:
                emit("log", level="warning", message=f"Callstream send failed: {error}")
                emit("call.result", path=event["path"], outcome="failed", message="Callstream send failed")
            else:
                emit("call.result", path=event["path"], outcome="ok",
                     took_ms=round((time.monotonic() - stamp) * 1000))

    worker = Thread(target=deliver, daemon=True)
    worker.start()
    emit("ready")
    emit("log", level="info", message="Pro calls without assignment evidence are sent as unverified.")

    grace = 3.0
    try:
        for line in source:
            try:
                event = json.loads(line)
                kind = event.get("type")
            except (AttributeError, ValueError):
                emit("log", level="warning", message="Ignored a malformed Pro message")
                continue
            if kind == "shutdown":
                seconds = event.get("grace_s", grace)
                if type(seconds) in (int, float):
                    grace = max(0, min(30, seconds - 0.2))
                break
            if kind != "call.concluded":
                continue
            path = event.get("path")
            if not isinstance(path, str) or not path:
                emit("log", level="warning", message="Pro sent a call without a recording key")
                continue
            if not isinstance(event.get("files"), dict) or not event["files"].get("wav"):
                emit("call.result", path=path, outcome="skipped", message="No WAV audio")
                continue
            if isinstance(event.get("call"), dict) and event["call"].get("encrypted"):
                emit("call.result", path=path, outcome="skipped", message="Encrypted call")
                continue
            try:
                pending.put_nowait(event)
            except Full:
                emit("call.result", path=path, outcome="failed", message="Callstream queue full")
    finally:
        stopping.set()
        deadline = time.monotonic() + grace
        worker.join(timeout=grace)
        if archive is not None:
            archive.close(deadline - time.monotonic())
    return 0


def main():
    if sys.argv[1:] == ["--describe"]:
        print(json.dumps(MANIFEST))
        return 0
    if sys.argv[1:] == ["--version"]:
        print(VERSION)
        return 0
    if sys.argv[1:]:
        print("Usage: callstream.py [--describe | --version]", file=sys.stderr)
        return 2
    return run_plugin(sys.stdin, sys.stdout)


if __name__ == "__main__":
    sys.exit(main())
