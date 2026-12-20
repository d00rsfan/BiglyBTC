"""Offline checks for cache integrity and APT download-only failover."""
import gzip
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from verified_download import fetch, verified_download

TOOLS = Path(__file__).resolve().parent


class DownloadTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = patch.dict(os.environ, BIGLYBTC_DOWNLOAD_CACHE=work.name,
                              PATH=work.name + os.pathsep + os.environ["PATH"])
        self.env.start()
        self.addCleanup(self.env.stop)

    def test_hit_corruption_and_failed_refresh(self):
        path = self.root / "archive"
        expected = hashlib.sha256(b"archive").hexdigest()
        entry = self.root / "files" / expected
        verified_download(path, expected, lambda: path.write_bytes(b"archive"))
        path.unlink()
        verified_download(path, expected, self.fail)
        self.assertEqual(path.read_bytes(), b"archive")
        entry.write_bytes(b"bad")
        with self.assertRaises(ValueError):
            verified_download(path, expected, lambda: path.write_bytes(b"wrong"))
        self.assertEqual(entry.read_bytes(), b"bad")
        verified_download(path, expected, lambda: path.write_bytes(b"archive"))
        self.assertEqual(entry.read_bytes(), b"archive")

    def test_database_is_checked_after_decompression(self):
        path = self.root / "database"
        expected = hashlib.sha256(b"database").hexdigest()
        with patch("subprocess.run") as run:
            run.side_effect = lambda args, **kwargs: Path(args[-2]).write_bytes(gzip.compress(b"database"))
            fetch("https://example.invalid", str(path), expected, "gzip")
            self.assertFalse(path.with_suffix(".gz").exists())
            path.unlink()
            fetch("https://example.invalid", str(path), expected, "gzip")
            run.assert_called_once()
            self.assertEqual(path.read_bytes(), b"database")

    def test_failed_database_download_leaves_no_compressed_artifact(self):
        path = self.root / "database"
        expected = hashlib.sha256(b"database").hexdigest()
        with patch("subprocess.run") as run:
            run.side_effect = lambda args, **kwargs: Path(args[-2]).write_bytes(b"invalid gzip")
            with self.assertRaises(gzip.BadGzipFile):
                fetch("https://example.invalid", str(path), expected, "gzip")
            self.assertFalse(path.exists())
            self.assertFalse(Path(run.call_args.args[0][-2]).exists())
            self.assertFalse((self.root / "files" / expected).exists())

    def command(self, name, script):
        executable = self.root / name
        executable.write_text("#!/bin/bash\nset -eu\n" + script)
        executable.chmod(0o755)

    def test_apt_checks_current_version_and_digest(self):
        cache = self.root / "cache"
        cache.mkdir()
        (self.root / "archives").mkdir()
        digest = hashlib.sha256(b"deb").hexdigest()
        self.command("apt-cache", f"""echo 'Package: pkg
Version: 1:2
Architecture: all
SHA256: {digest}
'""")
        name = "pkg_1%3a2_all.deb"
        (cache / name).write_bytes(b"old")
        (cache / "pkg_1_all.deb").write_bytes(b"deb")
        script = 'set -eu; source "$1"; restore_apt_archives cache archives'
        args = ["bash", "-c", script, "test", TOOLS / "apt_archives.sh"]
        subprocess.run(args, cwd=self.root, check=True)
        self.assertFalse(list((self.root / "archives").iterdir()))
        (cache / name).write_bytes(b"deb")
        subprocess.run(args, cwd=self.root, check=True)
        self.assertEqual((self.root / "archives" / name).read_bytes(), b"deb")

    def test_timeout_switches_mirrors_before_install(self):
        (self.root / "mirrors").write_text("one\tpriority:1\ntwo\tpriority:2\n")
        self.command("apt-get", """echo "$*" >> calls
if grep -q 'one.*priority:1' mirrors; then sleep 10; fi""")
        subprocess.run(["bash", TOOLS / "apt_archives.sh", "mirrors", "1s", "install", "pkg"],
                       check=True, cwd=self.root, timeout=5)
        self.assertEqual((self.root / "calls").read_text().splitlines(),
                         ["--download-only install pkg"] * 2)


if __name__ == "__main__":
    unittest.main()
