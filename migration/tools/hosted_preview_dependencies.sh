#!/usr/bin/env bash
# Manual CI bootstrap, not a qualification or a frozen APT/Python snapshot.
# https://github.com/actions/runner-images/issues/14747
# https://packages.ubuntu.com/resolute/libtorrent-rasterbar-dev
# https://packages.ubuntu.com/en/resolute/libboost1.90-dev
# https://download.qt.io/online/qtsdkrepository/linux_x64/desktop/qt6_6120/qt6_6120/
set -euo pipefail
if [[ $# == 0 ]]; then
  echo "Usage: $0 --install {compiler-only|linux-sdk|qt-core|bundled-qt|system-qt} FRESH_DIRECTORY"
  echo "Hosted Ubuntu 26.04 amd64 and arm64 installation only."
  exit 0
fi
[[ $# == 3 && $1 == --install ]] || exit 2
variant=$2
destination=$3
case "$variant" in compiler-only|linux-sdk|qt-core|bundled-qt|system-qt) ;; *) exit 2 ;; esac
[[ ${GITHUB_ACTIONS:-} == true && ${RUNNER_OS:-} == Linux ]] || exit 2
case "${RUNNER_ARCH:-}" in
  X64)
    architecture=amd64
    qt_host=linux_x64
    aqt_host=linux
    qt_arch=linux_gcc_64
    qt_directory=gcc_64
    metadata_sha=615f617ad82e9c9b50e339ce19eb340901919ea29386a93843be236cb77ca5a7
    ;;
  ARM64)
    architecture=arm64
    qt_host=linux_arm64
    aqt_host=linux_arm64
    qt_arch=linux_gcc_arm64
    qt_directory=gcc_arm64
    metadata_sha=9ad3f6beb1ac93db544946ddd544bd14fbe90ffae27953f70edcde1f59a8111c
    ;;
  *) exit 2 ;;
esac
source /etc/os-release
[[ $ID == ubuntu && $VERSION_ID == 26.04 && $(dpkg --print-architecture) == "$architecture" ]] || exit 2
[[ $destination == /* && $destination != *$'\n'* && $destination != *$'\r'* && ! -e $destination ]] || exit 2
mkdir -m 700 "$destination"
exec > >(tee "$destination/bootstrap.log") 2>&1
# Keep GCC 16 while allowing APT to select a consistent Ubuntu package revision.
packages=(gcc-16 g++-16 libstdc++-16-dev
  ca-certificates curl cmake ninja-build pkgconf dpkg-dev binutils git python3-venv zlib1g-dev libssl-dev)
download_timeout=10m
if [[ $variant == bundled-qt || $variant == system-qt ]]; then
  # A cold desktop runner can spend nearly ten minutes downloading over 400 MB
  # before dpkg starts. Allow time for both phases.
  download_timeout=20m
  packages+=(libboost1.90-dev=1.90.0-6ubuntu1 libtorrent-rasterbar-dev=2.0.12-1 libtorrent-rasterbar2.0t64=2.0.12-1 libmaxminddb-dev libarchive-dev libmpv-dev)
fi
if [[ $variant == linux-sdk ]]; then
  packages+=(libboost1.90-dev=1.90.0-6ubuntu1)
fi
if [[ $variant != compiler-only && $variant != linux-sdk ]]; then
  packages+=(bubblewrap iproute2 util-linux libgl1-mesa-dev libegl1-mesa-dev libxkbcommon-x11-0 libxcb-cursor0
    libxcb-icccm4 libxcb-image0 libxcb-keysyms1 libxcb-render-util0 libxcb-xinerama0
    libxcb-xkb1 libxcb-shape0 libx11-xcb1 libfontconfig1 libfreetype6 libdbus-1-3
    libglib2.0-0t64 libgtk-3-0t64 libwayland-client0 libwayland-cursor0 libwayland-egl1)
fi
# Keep the runner's Ubuntu signing keys and record the mirror configuration.
# APT can try the amd64 fallback during both index and package downloads.
if [[ -e /etc/apt/apt-mirrors.txt ]]; then
  [[ -f /etc/apt/apt-mirrors.txt && ! -L /etc/apt/apt-mirrors.txt ]] || { echo "Unexpected APT mirror list type" >&2; exit 1; }
  cp /etc/apt/apt-mirrors.txt "$destination/apt-mirrors-before.txt"
  if [[ $architecture == amd64 ]]; then
    sudo tee /etc/apt/apt-mirrors.txt < "$(dirname -- "$0")/ubuntu-amd64-mirrors.txt" >/dev/null
  else
    printf '%s\n' https://ports.ubuntu.com/ubuntu-ports | sudo tee /etc/apt/apt-mirrors.txt >/dev/null
  fi
  cp /etc/apt/apt-mirrors.txt "$destination/apt-mirrors-selected.txt"
fi
apt_options=(-o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30 -o Acquire::Retries=2)
sudo timeout --signal=TERM --kill-after=15s 180s apt-get "${apt_options[@]}" -o APT::Update::Error-Mode=any update
if [[ $variant == system-qt ]]; then
  packages+=(qt6-base-dev qt6-base-dev-tools qt6-qpa-plugins qt6-wayland)
fi
printf '%s\n' "${packages[@]}" > "$destination/requested-packages.txt"
tools=$(cd -- "$(dirname -- "$0")" && pwd -P)
source "$tools/apt_archives.sh"
cache=${BIGLYBTC_DOWNLOAD_CACHE:-$destination/downloads}/apt
# _apt needs traversal permission through every parent of archives/partial.
apt_archives=$(mktemp -d /tmp/biglybtc-apt.XXXXXXXX)
trap 'sudo rm -rf -- "$apt_archives"' EXIT
chmod 755 "$apt_archives"
restore_apt_archives "$cache" "$apt_archives"
apt_options+=(-o "Dir::Cache::archives=$apt_archives" install --yes --no-install-recommends)
sudo timeout --verbose --kill-after=20s "$download_timeout" bash "$tools/apt_archives.sh" \
  /etc/apt/apt-mirrors.txt 180s "${apt_options[@]}" "${packages[@]}"
save_apt_archives "$apt_archives" "$cache"
sudo env DEBIAN_FRONTEND=noninteractive apt-get --no-download "${apt_options[@]}" "${packages[@]}"
dpkg-query -W -f='${binary:Package}\t${Version}\n' > "$destination/installed-packages.tsv"
/usr/bin/gcc-16 --version | tee "$destination/compiler-c.txt"
/usr/bin/g++-16 --version | tee "$destination/compiler.txt"
qt_prefix=/usr
if [[ $variant == bundled-qt || $variant == qt-core ]]; then
  # Installer wheel pinned by SHA256; aqt retains its normal archive hash checks.
  # OS/Python transitive versions and actual Qt archive SHA256s are recorded.
  wheel=https://files.pythonhosted.org/packages/7f/70/849fa1005fa197fc28a744fd69598ab9da883b737a1ab9461d88721ddd0b/aqtinstall-3.3.0-py3-none-any.whl
  wheel_sha=e88dbd87226f276fdd5d05347a44578d390d93a7f176e9476fbda0a7c9635f69
  metadata=https://download.qt.io/online/qtsdkrepository/$qt_host/desktop/qt6_6120/qt6_6120/Updates.xml
  python3 "$tools/verified_download.py" "$wheel" "$destination/aqtinstall-3.3.0-py3-none-any.whl" "$wheel_sha"
  curl --fail --location --retry 3 --proto '=https' --tlsv1.2 "$metadata" -o "$destination/qt-Updates.xml"
  printf '%s  %s\n' "$metadata_sha" "$destination/qt-Updates.xml" | sha256sum --check --strict
  python3 -m venv "$destination/installer"
  "$destination/installer/bin/python" -m pip install "$destination/aqtinstall-3.3.0-py3-none-any.whl"
  "$destination/installer/bin/python" -m pip freeze --all > "$destination/python-packages.txt"
  # Use two direct HTTPS mirrors for the archives. Keep checksums on the Qt
  # origin so a mirror cannot supply both an archive and its expected hash.
  cat > "$destination/aqt.ini" <<'AQT_CONFIG'
[requests]
connection_timeout = 8
max_retries_on_connection_error = 2

[mirrors]
trusted_mirrors =
    https://download.qt.io
fallbacks =
    https://ftp.fau.de/qtproject/
AQT_CONFIG
  mkdir "$destination/archives"
  archives=(qtbase icu)
  modules=()
  if [[ $variant == bundled-qt ]]; then
    archives+=(qtsvg qtwayland qttranslations)
    modules=(--modules qtimageformats)
  fi
  AQT_CONFIG="$destination/aqt.ini" "$destination/installer/bin/python" "$tools/cached_aqt.py" install-qt "$aqt_host" desktop 6.12.0 "$qt_arch" \
    --base https://qt.mirror.constant.com --outputdir "$destination/Qt" \
    --archives "${archives[@]}" "${modules[@]}" --keep --archive-dest "$destination/archives"
  find "$destination/archives" -type f -print0 | sort -z | xargs -0 -r sha256sum > "$destination/qt-archives-SHA256SUMS"
  qt_prefix="$destination/Qt/6.12.0/$qt_directory"
  [[ -f $qt_prefix/lib/cmake/Qt6Core/Qt6CoreConfig.cmake ]]
  curl --fail --location --retry 3 --proto '=https' --tlsv1.2 "$metadata" -o "$destination/qt-Updates-after.xml"
  cmp "$destination/qt-Updates.xml" "$destination/qt-Updates-after.xml"
fi
{
  printf 'BIGLYBTC_CXX=/usr/bin/g++-16\n'
  printf 'BIGLYBTC_QT_PREFIX=%s\n' "$qt_prefix"
  printf 'BIGLYBTC_DEPENDENCY_EVIDENCE=%s\n' "$destination"
} | tee "$destination/github.env" >> "$GITHUB_ENV"
