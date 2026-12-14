"""Use aqt 3.3.0's live checksum for every archive, including cached copies."""
import sys

import aqt
import aqt.installer

from verified_download import verified_download

download_binary = aqt.installer.downloadBinaryFile


def cached_binary(url, output, algorithm, expected, timeout):
    def download():
        download_binary(url, output, algorithm, expected, timeout)

    if not expected:
        return download()
    verified_download(output, expected.hex(), download, algorithm)


# aqt uses multiprocessing. Install the adapter in spawned workers too.
aqt.installer.downloadBinaryFile = cached_binary
if __name__ == "__main__":
    sys.exit(aqt.main())
