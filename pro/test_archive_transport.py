"""Exercise the archive client over real SSH/SFTP without a deployment or account."""

from concurrent.futures import ThreadPoolExecutor
from io import BytesIO
import logging
import os
from pathlib import Path, PurePosixPath
import secrets
import socket
import stat
from tempfile import TemporaryDirectory
from threading import Event
import unittest

try:
    import paramiko
except ModuleNotFoundError as exc:
    if exc.name != "paramiko":
        raise
    paramiko = None


if paramiko:
    from callstream_archive import Settings, upload

    # A normal client disconnect can surface as WSAECONNRESET on the test server.
    logging.getLogger(__name__).addHandler(logging.NullHandler())

    class Login(paramiko.ServerInterface):
        def __init__(self):
            self.password = secrets.token_urlsafe()
            self.attempts = []
            self.files = {}
            self.public_key = None

        def get_allowed_auths(self, username):
            self.attempts.append(username)  # Also catch failed non-password attempts.
            return "password,publickey"

        def check_auth_publickey(self, username, key):
            self.attempts.append(username)
            if username == "sender" and key == self.public_key:
                return paramiko.AUTH_SUCCESSFUL
            return paramiko.AUTH_FAILED

        def check_auth_password(self, username, password):
            self.attempts.append(username)
            if username == "sender" and password == self.password:
                return paramiko.AUTH_SUCCESSFUL
            return paramiko.AUTH_FAILED

        def check_channel_request(self, kind, chanid):
            if kind == "session":
                return paramiko.OPEN_SUCCEEDED
            return paramiko.OPEN_FAILED_ADMINISTRATIVELY_PROHIBITED

    class Files(paramiko.SFTPServerInterface):
        def __init__(self, server):
            super().__init__(server)
            server.remote = self
            self.directories = {"."}
            self.files = server.files
            self.renames = []

        def mkdir(self, path, attr):
            if str(PurePosixPath(path).parent) not in self.directories or path in self.directories:
                return paramiko.SFTP_FAILURE
            self.directories.add(path)
            return paramiko.SFTP_OK

        def stat(self, path):
            attr = paramiko.SFTPAttributes()
            if path in self.directories:
                attr.st_mode = stat.S_IFDIR | 0o700
            elif path in self.files:
                attr.st_mode = stat.S_IFREG | 0o600
                attr.st_size = len(self.files[path])
            else:
                return paramiko.SFTP_NO_SUCH_FILE
            return attr

        def open(self, path, flags, attr):
            if str(PurePosixPath(path).parent) not in self.directories:
                return paramiko.SFTP_NO_SUCH_FILE
            if flags & os.O_EXCL and path in self.files:
                return paramiko.SFTP_FAILURE
            if not flags & (os.O_WRONLY | os.O_RDWR):
                if path not in self.files:
                    return paramiko.SFTP_NO_SUCH_FILE
                handle = paramiko.SFTPHandle(flags)
                handle.readfile = BytesIO(self.files[path])
                return handle

            class Writer(paramiko.SFTPHandle):
                def close(handle):
                    self.files[path] = handle.writefile.getvalue()
                    super().close()

            handle = Writer(flags)
            handle.writefile = BytesIO()
            return handle

        def remove(self, path):
            if path not in self.files:
                return paramiko.SFTP_NO_SUCH_FILE
            del self.files[path]
            return paramiko.SFTP_OK

        def rename(self, old, new):
            if old not in self.files or new in self.files:
                return paramiko.SFTP_FAILURE
            self.renames.append((old, new))
            self.files[new] = self.files.pop(old)
            return paramiko.SFTP_OK


@unittest.skipUnless(paramiko, "Archive transport tests require Paramiko")
class ArchiveTransportTest(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.source = Path(temp.name) / "2026-12-01-050709-01234567-89ab-4cde-8012-3456789abcde.bin"
        self.final = "archive/2026/12/1/5/" + self.source.name
        self.payload = bytes(range(256)) * 257 + b"\x00"
        self.source.write_bytes(self.payload)
        self.login = Login()
        self.password_file = Path(temp.name) / "password"
        self.password_file.write_text(self.login.password + "\n", encoding="utf-8")
        self.password_file.chmod(0o600)
        self.key = paramiko.ECDSAKey.generate()

    def send(self, pin, identity=None):
        with socket.socket() as listener, ThreadPoolExecutor(max_workers=1) as pool:
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.settimeout(5)
            host, port = listener.getsockname()
            settings = Settings(host=host, port=port, user="sender", root="archive",
                                host_key_sha256=pin, identity_file=identity,
                                password_file=None if identity else self.password_file)

            def serve():
                with listener.accept()[0] as peer, paramiko.Transport(peer) as session:
                    session.set_log_channel(__name__)
                    session.add_server_key(self.key)
                    session.set_subsystem_handler("sftp", paramiko.SFTPServer, Files)
                    session.start_server(event=Event(), server=self.login)
                    session.join(timeout=5)
                    self.assertFalse(session.is_alive(), "Archive client left SSH session open")

            server = pool.submit(serve)
            try:
                upload(settings, self.source)
            finally:
                server.result()

    def test_upload_publishes_complete_bytes_by_rename(self):
        self.login.files[self.final + ".part"] = b"interrupted"
        self.send(self.key.fingerprint)
        remote = self.login.remote
        self.assertEqual(["sender"], self.login.attempts)
        self.assertEqual([(self.final + ".part", self.final)], remote.renames)
        self.assertEqual([self.final], list(remote.files))
        self.assertEqual(self.payload, remote.files[self.final])

    def test_retry_compares_existing_bytes_without_replacing_them(self):
        self.login.files[self.final] = self.payload
        self.send(self.key.fingerprint)
        self.assertEqual([], self.login.remote.renames)
        self.source.write_bytes(self.payload[:-1] + b"X")
        with self.assertRaises(FileExistsError):
            self.send(self.key.fingerprint)
        self.assertEqual(self.payload, self.login.files[self.final])

    def test_upload_with_explicit_identity(self):
        identity = self.source.parent / "upload-key"
        self.login.public_key = paramiko.ECDSAKey.generate()
        self.login.public_key.write_private_key_file(str(identity))
        identity.chmod(0o600)
        self.send(self.key.fingerprint, identity)
        self.assertEqual(["sender"], self.login.attempts)
        self.assertEqual(self.payload, self.login.files[self.final])

    def test_wrong_host_pin_rejected_before_password_auth(self):
        with self.assertRaisesRegex(paramiko.SSHException, "(?i)host key|fingerprint"):
            self.send(paramiko.ECDSAKey.generate().fingerprint)
        self.assertEqual([], self.login.attempts)


if __name__ == "__main__":
    unittest.main()
