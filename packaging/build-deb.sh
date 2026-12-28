#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Builds the .deb for one Ubuntu release in a clean container.
#   packaging/build-deb.sh 26.04      ->  dist/libfprint-2-tod1-gx533c_<version>~ubuntu26.04_amd64.deb
# REF=<commit or tree> builds something other than HEAD.
# Without docker, on the target system itself:  dpkg-buildpackage -b -us -uc
set -euo pipefail
REL=${1:?usage: build-deb.sh <ubuntu release, e.g. 26.04>}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$ROOT/dist"
SRC=$(mktemp -d)
trap 'rm -rf "$SRC"' EXIT
git -C "$ROOT" archive --format=tar "${REF:-HEAD}" | tar -x -C "$SRC"
docker run --rm -v "$SRC":/src:ro -v "$ROOT/dist":/out -e REL="$REL" -e OWNER="$(id -u):$(id -g)" "ubuntu:$REL" bash -euc '
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq --no-install-recommends build-essential debhelper pkgconf lintian \
    libfprint-2-tod-dev libfprint-2-dev libgusb-dev libglib2.0-dev libusb-1.0-0-dev libssl-dev >/dev/null
  mkdir -p /build/gx533c && cp -a /src/. /build/gx533c/ && cd /build/gx533c
  VERSION=$(dpkg-parsechangelog -S Version)
  sed -i "1s/($VERSION)/($VERSION~ubuntu$REL)/" debian/changelog
  dpkg-buildpackage -b -us -uc >/tmp/build.log 2>&1 || { tail -40 /tmp/build.log; exit 1; }
  grep -E "warning:" /tmp/build.log | grep -v "dpkg-" | head -20 || true
  lintian --no-tag-display-limit ../*.deb || true
  cp ../*.deb /out/
  chown "$OWNER" /out/*.deb
'
ls -la "$ROOT/dist"
