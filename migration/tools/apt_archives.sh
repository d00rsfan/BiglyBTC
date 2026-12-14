#!/usr/bin/env bash
# Sourced by the hosted runner and the clean DEB smoke-test container.
# Only copy regular files whose name AND bytes match current signed APT indexes.
restore_apt_archives() {
  local cache=$1 archives=$2 file name digest algorithm
  local -a packages=()
  for file in "$cache"/*.deb; do
    [[ -f $file && ! -L $file ]] || continue
    name=${file##*/}
    name=${name%%_*}
    [[ $name =~ ^[a-z0-9][a-z0-9+.-]+$ ]] && packages+=("$name")
  done
  if (( ! ${#packages[@]} )); then return; fi
  # APT may have upgraded the candidate or dropped a package since the save.
  # Ubuntu publishes SHA256 or SHA512 depending on the archive.
  while read -r name algorithm digest; do
    file="$cache/$name"
    [[ -f $file && ! -L $file && ! -e $archives/$name ]] || continue
    if [[ $("$algorithm" < "$file") == "$digest  -" ]]; then
      install -m 644 "$file" "$archives/$name"
      echo "Reused $name"
    fi
  done < <(apt-cache show --no-all-versions "${packages[@]}" | awk '
    /^Package: / {pkg=$2; version=arch=algo=digest=""}
    /^Version: / {version=$2; gsub(/:/,"%3a",version)}
    /^Architecture: / {arch=$2}
    /^SHA256: / {algo="sha256sum"; digest=$2}
    /^SHA512: / {algo="sha512sum"; digest=$2}
    /^$/ && algo && pkg && version && arch {print pkg "_" version "_" arch ".deb", algo, digest}')
}

save_apt_archives() {
  local archives=$1 cache=$2 file
  # Discard obsolete revisions from the next cache entry.
  for file in "$cache"/*.deb; do
    [[ -f $file && ! -L $file && ! -f $archives/${file##*/} ]] || continue
    unlink -- "$file"
  done
  mkdir -p "$cache"
  for file in "$archives"/*.deb; do
    [[ -f $file && ! -L $file ]] || continue
    cp --remove-destination -- "$file" "$cache/"
  done
}

# A slow mirror can keep a connection alive indefinitely. Switch priority
# during a download-only phase so a retry can never interrupt dpkg.
download_apt_archives() {
  local mirrors=$1 budget=$2
  shift 2
  if [[ -f $mirrors ]] && grep -q 'priority:2' "$mirrors"; then
    if timeout --verbose --kill-after=15s "$budget" apt-get --download-only "$@"; then
      return 0
    fi
    echo "Retrying downloads with the alternate Ubuntu mirror first"
    sed 's/priority:1$/priority:0/;s/priority:2$/priority:1/;s/priority:0$/priority:2/' "$mirrors" > "$mirrors.next"
    cat "$mirrors.next" > "$mirrors"
  fi
  apt-get --download-only "$@"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
  set -euo pipefail
  download_apt_archives "$@"
fi
