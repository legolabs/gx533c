#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Makes the source package that a Launchpad PPA builds, one per Ubuntu series.
#   packaging/ppa-source.sh noble resolute            unsigned, to look at or test
#   KEY=<gpg key id> packaging/ppa-source.sh noble    signed, ready to upload
# Output: dist/ppa/gx533c_<version>+ubuntu<NN.NN>_source.changes and its files.
# REF=<commit or tree> packages something other than HEAD.
set -euo pipefail
[ $# -ge 1 ] || { sed -n '3,7p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/dist/ppa
mkdir -p "$OUT"
for SERIES in "$@"; do
  REL=$(ubuntu-distro-info --series "$SERIES" -r | cut -d' ' -f1) ||
    { echo "unknown Ubuntu series: $SERIES"; exit 1; }
  WORK=$(mktemp -d)
  mkdir "$WORK/gx533c"
  git -C "$ROOT" archive --format=tar "${REF:-HEAD}" | tar -x -C "$WORK/gx533c"
  cd "$WORK/gx533c"
  VERSION=$(dpkg-parsechangelog -S Version)
  # one version per series, higher than the 0.1.0~ubuntuNN.NN release files
  sed -i "1s/($VERSION) [a-z]*;/($VERSION+ubuntu$REL) $SERIES;/" debian/changelog
  # Built by hand instead of with dpkg-buildpackage -S: no .buildinfo, which
  # would publish the package list of the machine that made the upload.
  cd "$WORK"
  LC_ALL=C dpkg-source -b gx533c >"$WORK/log" 2>&1 || { tail -20 "$WORK/log"; exit 1; }
  BASE=gx533c_$VERSION+ubuntu$REL
  sign() {  # clearsign in place
    gpg --batch --yes --local-user "$KEY" --clearsign --output "$1.asc" "$1" && mv "$1.asc" "$1"
  }
  [ -z "${KEY:-}" ] || sign "$BASE.dsc"
  (cd gx533c && LC_ALL=C dpkg-genchanges -S -sa -q >"../${BASE}_source.changes") 2>"$WORK/log" ||
    { tail -20 "$WORK/log"; exit 1; }
  [ -z "${KEY:-}" ] || sign "${BASE}_source.changes"
  cd "$WORK"
  rm -f "$OUT/$BASE"*
  cp "$BASE"* "$OUT/"
  rm -rf "$WORK"
  echo "$SERIES: $OUT/gx533c_$VERSION+ubuntu${REL}_source.changes ${KEY:+(signed)}"
done
