#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
set -euo pipefail

workspace_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
download_root="$workspace_root/downloads/host-deps"
tool_root="$workspace_root/tools/host-deps"
bin_root="$workspace_root/tools/host-bin"
manifest="$workspace_root/manifests/host-tools.sha256"
packages=(
  'cpio=2.15+dfsg-1ubuntu2'
  'gperf=3.1-1build1'
  'libxml2-utils=2.9.14+dfsg-1.3ubuntu3.8'
  'lz4=1.9.4-1build1.1'
  'lzop=1.04-2build3'
  'schedtool=1.3.0-4'
  'xsltproc=1.1.39-0exp1ubuntu0.24.04.3'
  'zip=3.0-13ubuntu0.2'
)
legacy_packages=(
  'libncurses5_6.3-2ubuntu0.2_amd64.deb|https://security.ubuntu.com/ubuntu/pool/universe/n/ncurses/libncurses5_6.3-2ubuntu0.2_amd64.deb'
  'libtinfo5_6.3-2ubuntu0.2_amd64.deb|https://security.ubuntu.com/ubuntu/pool/universe/n/ncurses/libtinfo5_6.3-2ubuntu0.2_amd64.deb'
)

for command in apt-get curl dpkg-deb sha256sum; do
  command -v "$command" >/dev/null 2>&1 || {
    echo "Missing host-tool bootstrap command: $command" >&2
    exit 1
  }
done
mkdir -p "$download_root" "$bin_root"
if ! (cd "$download_root" && sha256sum --quiet -c "$manifest") 2>/dev/null; then
  echo "Downloading pinned Ubuntu 24.04 build tools without installing system packages."
  (cd "$download_root" && apt-get download "${packages[@]}")
  for package in "${legacy_packages[@]}"; do
    filename="${package%%|*}"
    url="${package#*|}"
    curl -fL --retry 3 --output "$download_root/$filename" "$url"
  done
fi
(cd "$download_root" && sha256sum --strict -c "$manifest")

temporary="$(mktemp -d "$workspace_root/tools/.host-deps.XXXXXX")"
trap 'rm -rf "$temporary"' EXIT
while IFS= read -r archive; do
  dpkg-deb --extract "$download_root/$archive" "$temporary"
done < <(sed -n 's/^[0-9a-f]\{64\}  //p' "$manifest")
rm -rf "$tool_root"
mv "$temporary" "$tool_root"
trap - EXIT

while IFS= read -r executable; do
  name="${executable##*/}"
  ln -sfn "../host-deps/usr/bin/$name" "$bin_root/$name"
done < <(find "$tool_root/usr/bin" -maxdepth 1 -type f -perm -u+x | sort)
echo "Project-local Android build tools are available under $bin_root"
