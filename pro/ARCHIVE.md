# Archiving completed Pro recordings

The optional SFTP copy is off by default. The adapter always builds one packet
for a valid recording. With archiving enabled, the bytes sent to PizzaWave over
TCP also go to a private disk queue even if the TCP connection fails. An
independent worker transfers queued packets. A successful TCP result says
nothing about SFTP delivery or database persistence.

## Configure an isolated trial

1. Keep Pro's WAV archive enabled. Place `callstream_archive.py` next to
   `callstream.py`. Install the dependency with
   `python3 -m pip install -r pro/requirements-archive.txt` in the Python
   environment used by the plugin. A TCP-only installation needs no packages.
2. Give the plugin a dedicated spool directory on a local filesystem with
   hard links, directory sync and file locking. Use mode 0700 and the plugin
   account as owner. Keep the parent private. Allow room outside the spool
   for ongoing recording and local retention.
3. Use a separate upload account with access limited to its archive.
   Independently verify the server's SSH key fingerprint. Store the JSON and
   either an unencrypted SSH private key or a password in separate regular
   files readable only by their owner (mode 0600, service account or root).
   Use absolute paths. Keep them out of source control and the plugin UI.
4. Set only the path to this JSON as `archive_config` in the existing
   plugin settings alongside `host` and `port`. Leaving the path empty
   disables archiving. Use a separate account, root and spool for each trial.

This example uses a placeholder fingerprint.

```json
{
  "host": "archive.example.invalid",
  "port": 22,
  "user": "radio",
  "root": "recordings",
  "host_key_sha256": "SHA256:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
  "identity_file": "/etc/callstream/upload_key",
  "spool_dir": "/var/lib/callstream/archive",
  "max_pending_bytes": 536870912
}
```

For password authentication replace `identity_file` with `password_file`.
Use one ASCII alphanumeric root component relative to the SFTP home. Match
the sender's local time zone to the archive reader. Files use the classic
layout `root/year/month/day/hour/YYYY-MM-DD-HHMMSS-uuid.bin` with unpadded
directory numbers. A temporary `.bin.part` becomes visible as a completed
packet by standard SFTP rename after the size check. The server must support
directory creation, stat, exclusive create, read, removal of partial files and
non-overwriting rename.

## Check delivery and recovery

Run `python3 -m unittest discover -s pro -v` with the optional dependency
installed to include the loopback SSH tests. Then try a disposable receiver
and archive. Verify that simultaneous calls have distinct filenames, the
TCP packet and SFTP file match byte for byte, and the catalog can verify
schema 4. Check the actual playback endpoint before enabling any local
retention policy. Keep the WAV unless the corresponding archive packet has
the same call identity, sample rate, sample count and PCM digest.

Monitor the Pro log, pending `.bin` count, oldest pending file and available
disk space. Configuration errors disable the copy for that plugin session.
Transport failures retry with a delay of 1 to 60 seconds. Completed local
packets survive restarts. A retry accepts an existing remote file only if
all bytes match. A conflict leaves both copies in place for investigation.
The spool binds to the destination including its host key. Drain it before
changing destinations or rotating keys. Never delete its lock to redirect
queued packets.

The queue holds up to 4,096 files or the configured byte limit (default
512 MiB) and leaves a 128 MiB free-space reserve. If a new copy cannot be
queued, the adapter logs a warning and continues TCP delivery. It does
not evict earlier packets or automatically reconstruct a missed copy from
the WAV. Preserve the recordings and reconcile any gap before rotation.
