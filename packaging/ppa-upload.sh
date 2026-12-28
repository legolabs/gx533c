#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Signs the source packages and uploads them to a Launchpad PPA, which then
# builds the .deb for each Ubuntu series.
#   packaging/ppa-upload.sh ppa:<owner>/<name> <gpg key id> <series>...
#   packaging/ppa-upload.sh ppa:legolabs/gx533c 0123ABCD noble resolute
# The key must be registered in the Launchpad account that owns the PPA.
# A version can be uploaded to a PPA only once: raise debian/changelog first.
set -euo pipefail
[ $# -ge 3 ] || { sed -n '3,8p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
PPA=$1; export KEY=$2; shift 2
ROOT=$(cd "$(dirname "$0")/.." && pwd)
"$ROOT/packaging/ppa-source.sh" "$@"
cd "$ROOT/dist/ppa"
CHANGES=()
for SERIES in "$@"; do
  REL=$(ubuntu-distro-info --series "$SERIES" -r | cut -d' ' -f1)
  f=$(ls gx533c_*+ubuntu"$REL"_source.changes)
  gpg --verify "$f" 2>/dev/null || { echo "$f is not signed correctly"; exit 1; }
  CHANGES+=("$f")
done
if command -v dput >/dev/null; then
  dput "$PPA" "${CHANGES[@]}"
else
  # no dput here: borrow it from a container (the files are already signed)
  docker run --rm -v "$PWD":/up -w /up ubuntu:24.04 bash -euc '
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq && apt-get install -y -qq --no-install-recommends dput gnupg ca-certificates >/dev/null
    ppa=$1; shift
    dput --unchecked "$ppa" "$@"
    chown '"$(id -u):$(id -g)"' ./*.upload 2>/dev/null || true' _ "$PPA" "${CHANGES[@]}"
fi
echo "Uploaded. Launchpad sends an email (accepted or rejected) and then builds the packages."
