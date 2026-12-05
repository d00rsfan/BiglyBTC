#!/usr/bin/env python3
"""Check that the release driver rejects the independently supplied distro SDK."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def main():
    driver, distro = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="biglybtc-distro-sdk-") as directory:
        override = Path(directory) / "libtorrent-rasterbar.so.2.0"
        override.symlink_to(Path(distro).resolve(strict=True))
        environment = dict(os.environ, LC_ALL="C", LD_LIBRARY_PATH=directory)
        result = subprocess.run([driver, "unbound"], env=environment, capture_output=True, text=True, timeout=10)
    print(result.stdout, end="")
    print(result.stderr, end="", file=sys.stderr)
    if result.returncode == 0:
        return
    # The loader can encounter different release-only symbols first.
    release_symbols = {
        "_ZNK10libtorrent13tracker_alert20biglybtc_observationEv",
        "_ZN10libtorrent15peer_class_pool2atENS_3aux14strong_typedefIjNS_14peer_class_tagEvEE",
        "_ZNK10libtorrent19tracker_error_alert28biglybtc_failure_reason_sizeEv",
        "_ZNK10libtorrent14torrent_handle30get_biglybtc_bounded_peer_infoEii",
        "_ZNK10libtorrent14torrent_handle35get_biglybtc_peer_transfer_activityEi",
        "biglybtc_status_with_payload_clock_v3",
    }
    match = re.search(r"^.*: symbol lookup error: .*: undefined symbol: (\w+)$", result.stderr, re.MULTILINE)
    if result.returncode != 127 or not match or match.group(1) not in release_symbols:
        raise SystemExit(result.returncode if result.returncode > 0 else 1)
    print(f"The dynamic loader rejected the distro SDK: missing {match.group(1)}")


if __name__ == "__main__":
    main()
