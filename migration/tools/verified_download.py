"""Reuse only archives matching the caller's pinned digest, even on a cache hit."""
import gzip
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def digest(path, algorithm):
    hasher = hashlib.new(algorithm)
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


def verified_download(output, expected, download, algorithm="sha256"):
    output = Path(output)
    expected = expected.lower()
    if len(bytes.fromhex(expected)) != hashlib.new(algorithm).digest_size:
        raise ValueError("Invalid expected digest")
    root = os.environ.get("BIGLYBTC_DOWNLOAD_CACHE")
    cached = Path(root, "files", expected) if root else None
    if cached and cached.is_file() and not cached.is_symlink():
        shutil.copyfile(cached, output)
        if digest(output, algorithm) == expected:
            print("Reused", output.name)
            return
        output.unlink()
    download()
    if digest(output, algorithm) != expected:
        raise ValueError(f"Unexpected {algorithm} for {output.name}")
    if cached:
        cached.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=cached.parent, delete=False) as temporary:
            with output.open("rb") as source:
                shutil.copyfileobj(source, temporary)
        os.replace(temporary.name, cached)


def fetch(url, path, expected, algorithm="sha256"):
    def transfer(target):
        subprocess.run(["curl", "--fail", "--location", "--retry", "3", "--proto", "=https",
                        "--tlsv1.2", "-o", target, url], check=True)

    def download():
        if algorithm != "gzip":
            transfer(path)
            return
        # The GeoIP output directory is archived in full by the platform jobs.
        with tempfile.TemporaryDirectory(dir=Path(path).parent) as work:
            archive = Path(work, "download.gz")
            database = Path(work, "database")
            transfer(str(archive))
            with gzip.open(archive) as source, database.open("wb") as output:
                shutil.copyfileobj(source, output)
            os.replace(database, path)

    verified_download(path, expected, download, "sha256" if algorithm == "gzip" else algorithm.lower())


if __name__ == "__main__":
    fetch(*sys.argv[1:])
