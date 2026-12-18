"""Optional, disk-backed SFTP copy of the exact Callstream wire packet."""

from collections import deque
from dataclasses import dataclass
from datetime import datetime
import base64
import hashlib
import hmac
import json
import os
from pathlib import Path
import shutil
import stat
from threading import Condition, Event, Thread
from typing import Optional
import uuid


def _protected(path):
    """Require a regular private file on the Linux recorder."""
    if not path.is_absolute():
        raise ValueError("Expected an absolute private path")
    st = path.lstat()
    if not stat.S_ISREG(st.st_mode) or st.st_size > 65536:
        raise ValueError("Invalid credential file")
    if os.name == "posix" and (st.st_mode & 0o077 or st.st_uid not in (0, os.geteuid())):
        raise ValueError("Unsafe credential file permissions")
    return path


@dataclass(frozen=True)
class Settings:
    host: str
    port: int
    user: str
    root: str
    host_key_sha256: str
    password_file: Optional[Path] = None
    identity_file: Optional[Path] = None
    spool_dir: Optional[Path] = None
    max_pending_bytes: int = 512 * 1024 * 1024

    @classmethod
    def read(cls, filename):
        data = json.loads(_protected(Path(filename)).read_text(encoding="utf-8"))
        if not isinstance(data, dict):
            raise ValueError("Invalid archive configuration")
        data.setdefault("port", 22)
        for key in ("password_file", "identity_file", "spool_dir"):
            if key in data:
                data[key] = Path(data[key])
        cfg = cls(**data)
        if (not all(isinstance(v, str) and v.strip() for v in
                    (cfg.host, cfg.user, cfg.root, cfg.host_key_sha256)) or
                not cfg.root.isascii() or not cfg.root.isalnum() or
                type(cfg.port) is not int or not 1 <= cfg.port <= 65535 or
                type(cfg.max_pending_bytes) is not int or not 0 < cfg.max_pending_bytes < 2**63 or
                not cfg.spool_dir or not cfg.spool_dir.is_absolute() or
                not (cfg.identity_file or cfg.password_file or Path()).is_absolute() or
                bool(cfg.password_file) == bool(cfg.identity_file)):
            raise ValueError("Invalid archive configuration")
        pin = cfg.host_key_sha256
        if (not pin.startswith("SHA256:") or len(pin) != 50 or
                len(base64.b64decode(pin[7:] + "=", validate=True)) != 32):
            raise ValueError("Invalid host key fingerprint")
        return cfg


def _remote_path(root, name):
    # The rotation scanner uses unpadded local calendar directories.
    stamp, suffix = name[:17], name[18:]
    when = datetime.strptime(stamp, "%Y-%m-%d-%H%M%S")
    if (name[17:18] != "-" or len(suffix) != 40 or not name.endswith(".bin")
            or str(uuid.UUID(suffix[:-4])) != suffix[:-4]):
        raise ValueError("Invalid queued filename")
    return f"{root}/{when.year:04d}/{when.month}/{when.day}/{when.hour}/{name}"


def _exists(sftp, path):
    try:
        return sftp.stat(path)
    except FileNotFoundError:
        return None


def _publish(sftp, source, root):
    final = _remote_path(root, source.name)
    partial = final + ".part"
    directory = ""
    for component in final.split("/")[:-1]:
        directory = f"{directory}/{component}" if directory else component
        if _exists(sftp, directory) is None:
            try:
                sftp.mkdir(directory)
            except OSError:
                if _exists(sftp, directory) is None:
                    raise

    size = source.stat().st_size
    existing = _exists(sftp, final)
    if existing is not None:
        # A previous connection might have failed after the server renamed it.
        if existing.st_size == size:
            with source.open("rb") as a, sftp.open(final, "rb") as b:
                for block in iter(lambda: a.read(65536), b""):
                    if block != b.read(len(block)):
                        break
                else:
                    if not b.read(1):
                        return
        raise FileExistsError("Archive destination has different contents")

    if _exists(sftp, partial) is not None:
        sftp.remove(partial)
    # Exclusive create plus standard SFTP rename (not overwriting posix_rename).
    with source.open("rb") as inp, sftp.open(partial, "wx") as dest:
        dest.set_pipelined(True)
        shutil.copyfileobj(inp, dest, length=65536)
    if sftp.stat(partial).st_size != size:
        raise IOError("Incomplete archive upload")
    sftp.rename(partial, final)


def upload(settings, source):
    import paramiko

    class PinnedKey(paramiko.MissingHostKeyPolicy):
        def missing_host_key(self, client, hostname, key):
            digest = hashlib.sha256(key.asbytes()).digest()
            actual = "SHA256:" + base64.b64encode(digest).decode().rstrip("=")
            if not hmac.compare_digest(actual, settings.host_key_sha256):
                raise paramiko.SSHException("Archive host key mismatch")

    if settings.password_file:
        password = _protected(settings.password_file).read_text(encoding="utf-8").rstrip("\r\n")
        if not password:
            raise ValueError("Empty archive password")
        auth = {"password": password}
    else:
        auth = {"pkey": paramiko.PKey.from_path(_protected(settings.identity_file))}
    with paramiko.SSHClient() as client:
        client.set_missing_host_key_policy(PinnedKey())
        client.connect(settings.host, port=settings.port, username=settings.user,
                       look_for_keys=False, allow_agent=False, timeout=6, banner_timeout=6,
                       auth_timeout=6, channel_timeout=6, **auth)
        with client.open_sftp() as sftp:
            sftp.get_channel().settimeout(12)
            _publish(sftp, source, settings.root)


def _sync_directory(folder):
    if os.name == "posix":
        fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


class Archive:
    """One local producer and one independent uploader per private spool."""

    def __init__(self, settings, warn):
        self.settings = settings
        self.warn = warn
        self.folder = settings.spool_dir
        self.folder.mkdir(mode=0o700, exist_ok=True)
        st = self.folder.lstat()
        if not stat.S_ISDIR(st.st_mode) or (os.name == "posix" and
                (st.st_uid != os.geteuid() or st.st_mode & 0o077)):
            raise ValueError("Use a dedicated private spool owned by the plugin")
        self.guard = (self.folder / ".lock").open("a+b")
        try:
            if os.name == "posix":
                import fcntl
                fcntl.flock(self.guard.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            # Never replay a prior destination's queue to a different account.
            target = json.dumps([settings.host, settings.port, settings.user, settings.root,
                                 settings.host_key_sha256]).encode()
            binding = hashlib.sha256(target).hexdigest().encode()
            self.guard.seek(0)
            old = self.guard.read()
            if old and old != binding:
                raise ValueError("Use a separate spool for each archive destination")
            if not old:
                self.guard.write(binding)
                self.guard.flush()
                os.fsync(self.guard.fileno())
            self.pending = deque()
            self.used = 0
            # A binary is visible here only after local persistence is complete.
            for path in self.folder.glob("*.tmp"):
                # A crash during the write leaves only the incomplete link.
                try:
                    _remote_path(settings.root, path.with_suffix(".bin").name)
                except ValueError:
                    continue
                if stat.S_ISREG(path.lstat().st_mode):
                    path.unlink()
            for path in sorted(self.folder.glob("*.bin")):
                _remote_path(settings.root, path.name)
                info = path.lstat()
                if not stat.S_ISREG(info.st_mode):
                    raise ValueError("Unexpected spool entry")
                self.pending.append((path, info.st_size))
                self.used += info.st_size
            self.stopping = Event()
            self.ready = Condition()
            self.worker = Thread(target=self._deliver, name="archive", daemon=True)
            self.worker.start()
        except Exception:
            self.guard.close()
            raise

    def enqueue(self, parts):
        size = sum(len(part) for part in parts)
        with self.ready:
            if len(self.pending) >= 4096 or self.used + size > self.settings.max_pending_bytes:
                raise BufferError("Archive spool full")
        if shutil.disk_usage(self.folder).free < size + 128 * 1024 * 1024:
            raise BufferError("Low disk space")
        path = self.folder / (datetime.now().strftime("%Y-%m-%d-%H%M%S-") + str(uuid.uuid4()) + ".bin")
        temp = path.with_suffix(".tmp")
        writer = temp.open("xb")
        try:
            with writer:
                for part in parts:
                    writer.write(part)
                writer.flush()
                os.fsync(writer.fileno())
            os.link(temp, path)
        finally:
            temp.unlink(missing_ok=True)
        _sync_directory(self.folder)
        with self.ready:
            self.pending.append((path, size))
            self.used += size
            self.ready.notify()

    def _deliver(self):
        delay = 1
        try:
            while True:
                with self.ready:
                    self.ready.wait_for(lambda: self.pending or self.stopping.is_set())
                    if self.stopping.is_set():
                        return
                    path, size = self.pending[0]
                try:
                    upload(self.settings, path)
                    path.unlink()
                except Exception as exc:
                    # Never log endpoint names, file paths, credentials or SSH server text.
                    # A conflict on one name must not strand later packets.
                    with self.ready:
                        self.pending.rotate(-1)
                    self.warn(f"Archive upload pending ({type(exc).__name__}), retry in {delay}s")
                    self.stopping.wait(delay)
                    delay = min(60, delay * 2)
                else:
                    with self.ready:
                        self.pending.popleft()
                        self.used -= size
                    delay = 1
        finally:
            self.guard.close()

    def close(self, timeout):
        self.stopping.set()
        with self.ready:
            self.ready.notify()
        self.worker.join(timeout=max(0, timeout))
