#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# One command to build, try, install or remove the gx533c driver.
#
#   ./setup.sh            check the system, install what the build needs, build,
#                         and open the sensor once as a test
#   ./setup.sh install    the above, then install the driver for fprintd
#   ./setup.sh uninstall  remove it and put Goodix's driver back
#
# -y answers yes to the questions. Only "install" and "uninstall" change the
# fingerprint set-up of the system; the plain run only adds build packages.

set -euo pipefail
cd "$(dirname "$0")"

ACTION=build
YES=0
for arg in "$@"; do
  case "$arg" in
    install|uninstall|build) ACTION=$arg ;;
    -y|--yes) YES=1 ;;
    -h|--help) sed -n '4,13p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown argument: $arg (try --help)"; exit 2 ;;
  esac
done

say()  { printf '\n==> %s\n' "$*"; }
warn() { printf '!!  %s\n' "$*"; }
die()  { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
ask()  {
  [ "$YES" = 1 ] && return 0
  [ -t 0 ] || die "$1 needs a yes: run in a terminal, or pass -y"
  read -r -p "$1 [y/N] " answer
  case "$answer" in y|Y|yes|s|S|si|sì) return 0 ;; *) return 1 ;; esac
}
as_root() { if [ "$(id -u)" = 0 ]; then "$@"; else sudo "$@"; fi; }

if [ "$ACTION" = uninstall ]; then
  say "Removing gx533c and restoring Goodix's driver"
  as_root ./driver/uninstall.sh
  exit 0
fi

# ---- 1. is this the right machine?
say "Looking for the sensor"
if command -v lsusb >/dev/null && lsusb -d 27c6:533c >/dev/null 2>&1; then
  lsusb -d 27c6:533c
  HAVE_SENSOR=1
else
  HAVE_SENSOR=0
  warn "No Goodix 27c6:533c fingerprint reader found (lsusb -d 27c6:533c)."
  warn "This driver handles that sensor only. Building anyway, without the sensor test."
  [ "$ACTION" = install ] && die "not installing a driver for a sensor this machine does not have"
fi

command -v apt-get >/dev/null || die "this script knows apt-based systems (Ubuntu, Debian). Elsewhere: see README.md, section Build."

# ---- 2. what the build needs
say "Checking packages"
RUNTIME=libfprint-2-tod1
BUILD="build-essential pkg-config libfprint-2-tod-dev libfprint-2-dev libgusb-dev libglib2.0-dev libusb-1.0-0-dev libssl-dev"
MISSING=""
if [ -n "${SYSROOT:-}" ]; then
  # development packages unpacked under SYSROOT (see driver/Makefile)
  BUILD="build-essential libusb-1.0-0-dev libssl-dev"
fi
for p in $RUNTIME $BUILD; do
  dpkg -s "$p" >/dev/null 2>&1 || MISSING="$MISSING $p"
done
if [ -n "$MISSING" ]; then
  echo "Missing:$MISSING"
  ask "Install them with apt?" || die "cannot build without them"
  as_root apt-get update
  as_root apt-get install -y $MISSING ||
    die "apt could not install them. libfprint-2-tod1 and libfprint-2-tod-dev exist on Ubuntu; other distributions need a libfprint built with the TOD loader."
else
  echo "all there"
fi

# ---- 3. build
say "Building"
if grep -q -w avx2 /proc/cpuinfo 2>/dev/null; then
  make -C driver
else
  warn "CPU without AVX2: building with generic flags (matching will be slower)"
  make -C driver CFLAGS="-O2 -g"
fi
echo "built: driver/tod/libgx533c-tod.so"

# ---- 4. open the sensor once
if [ "$HAVE_SENSOR" = 1 ]; then
  say "Testing: opening the sensor through libfprint (nothing is installed yet)"
  mkdir -p state && chmod 700 state
  if FP_TOD_DRIVERS_DIR=$PWD/driver/tod GX533C_STATE_DIR=$PWD/state ./driver/fp_test info; then
    TEST_OK=1
  else
    TEST_OK=0
    warn "The sensor did not open. Common reasons:"
    warn " - no access to the USB device: add yourself to the plugdev group and log in again, or run this test with sudo"
    warn " - fprintd is using the sensor right now (a fingerprint prompt is open)"
    warn " - the sensor's key is not the factory one (see README, Requirements)"
  fi
else
  TEST_OK=0
fi

if [ "$ACTION" = build ]; then
  say "Done"
  if [ "$TEST_OK" = 1 ]; then
    cat <<EOF
The driver works with your sensor. To try it without touching the system:

  export FP_TOD_DRIVERS_DIR=$PWD/driver/tod GX533C_STATE_DIR=$PWD/state
  ./driver/fp_test enroll state/test.print      # 16 touches
  ./driver/fp_test verify state/test.print 10

To install it for login, lock screen and sudo:  ./setup.sh install
EOF
  elif [ "$HAVE_SENSOR" = 1 ]; then
    echo "Built, but the sensor did not open: see the messages above."
  else
    echo "Built. This machine has no 27c6:533c sensor, so there is nothing to try or install here."
  fi
  exit 0
fi

# ---- 5. install
[ "$TEST_OK" = 1 ] || die "the sensor test failed: not installing. Fix that first (messages above)."
say "Installing for fprintd"
cat <<'EOF'
This will:
 - copy the driver into libfprint's driver directory
 - set Goodix's binary driver for this sensor aside (reversible: ./setup.sh uninstall)
After it you must enrol your fingers again; the old prints stay on disk.

This driver is experimental: its matcher has been measured on few touches.
Read "Limits you should know" in README.md before relying on it.
EOF
ask "Install?" || die "not installed"
as_root ./driver/install.sh
say "Installed"
echo "Enrol a finger now:  fprintd-enroll     (or Settings -> Users)"
echo "Check it:            fprintd-verify"
echo "Undo everything:     ./setup.sh uninstall"
