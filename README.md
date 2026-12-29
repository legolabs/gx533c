# gx533c: open-source Linux driver for the Goodix 27c6:533c fingerprint reader

`gx533c` is an open-source libfprint driver for the **Goodix `27c6:533c` fingerprint sensor** (GF5288 behind a GM168SEC controller, firmware `GF5288_GM168SEC_APP_13016`), the reader built into the power button of the **Dell XPS 15 9500** and reported in the **Dell XPS 13 9300** and **XPS 13 9310**.

It is a replacement for Goodix's closed-source `libfprint-2-tod1-goodix` driver (`libfprint-tod-goodix-53xc`, shown by fprintd as "Goodix Fingerprint Sensor 53xc"). It loads through the same mechanism that driver uses on Ubuntu (libfprint "TOD" modules), so fprintd, GNOME, the login and lock screen and `sudo` use it without changes.

> **Experimental.** This driver has been tested on one laptop, a Dell XPS 15 9500. Fingerprint matching is done by this code, on the host, and its false-accept rate has only been measured on a few dozen touches (see [Measurements](#measurements)). A fingerprint that unlocks your session is a security boundary: read the [limits](#limits-you-should-know) before you rely on it.

## Is this your fingerprint reader?

```console
$ lsusb | grep -i goodix
Bus 001 Device 003: ID 27c6:533c Shenzhen Goodix Technology Co.,Ltd. FingerPrint
```

If the ID is `27c6:533c`, this driver is meant for your sensor. Other Goodix IDs (`27c6:5335`, `5395`, `530c`, `538c`, `538d`, `550a`, `5840`, ...) are different sensors and are **not** handled here; see [Other drivers](#other-drivers-for-goodix-sensors).

| Laptop | Sensor | Status |
|---|---|---|
| Dell XPS 15 9500 | `27c6:533c` | tested (Ubuntu 26.04) |
| Dell XPS 13 9300 | `27c6:533c` | same sensor according to other projects, untested here |
| Dell XPS 13 9310 | `27c6:533c` | same sensor according to other projects, untested here |

Reports from other machines are welcome: open an issue with your laptop model and the output of `driver/gx533c info`.

## Why another driver

The only driver Dell and Goodix ship for this sensor on Linux is a binary from January 2021 (`libfprint-2-tod1-goodix` 0.0.6), and upstream libfprint did not support the `533c` when this was written (December 2026). On the laptop this was written for, that driver often failed to recognise the enrolled finger, and it was seen taking fprintd down with `double free or corruption (out)`.

In a side-by-side test on that laptop (same finger, same sitting), the stock driver matched 17 of 25 normal touches across its existing enrolment and a fresh one, and this driver 20 of 20. That is one machine and a small sample, not a benchmark; the details and the caveats are under [Measurements](#measurements).

## What it does

- Talks to the sensor over USB: secure channel, calibration from the sensor's own OTP data, finger detection, 108 × 88 pixel 12-bit frames.
- Enrols a finger as a stitched **map** of the skin, larger than one frame, because the sensor only sees 5.4 × 4.4 mm (about ten ridges) at a time.
- Verifies a touch by placing it on the map: a coarse search over rotation and shift, an exact refinement, then a small elastic correction for skin stretch.
- Reads the frame the moment the finger lands and keeps reading while it stays, so short taps work.
- After a confident match, adds the parts of the touch the map did not have yet, so the map grows towards where the finger lands in daily use.
- Never writes to the sensor's flash: there are no firmware or key-writing commands in the code. The configuration it uploads lives in the controller's RAM.

## Requirements

- The sensor must still have the factory all-zero pre-shared key. That is the state Goodix's Linux driver leaves it in. If another driver has set a different key (Windows' driver is reported to do so), `gx533c` refuses to start instead of rewriting it.
- Ubuntu, or another distribution whose libfprint has the TOD loader (`libfprint-2-tod1`; Debian-based systems with that package should work the same way). Developed on Ubuntu 26.04 with libfprint 1.95.1+tod1 and sensor firmware `GF5288_GM168SEC_APP_13016`. Fedora, Arch and others ship libfprint without the TOD loader: there you need a TOD-enabled libfprint build, which has not been tried.
- An x86-64 CPU with AVX2 for the default build flags (`CFLAGS` can be overridden).

## Quick start

```sh
git clone https://github.com/legolabs/gx533c.git
cd gx533c
./setup.sh
```

`setup.sh` checks that the machine has the `27c6:533c` sensor, installs the packages the build needs (it asks first), builds the driver and opens the sensor once through libfprint as a test. It changes nothing in the fingerprint set-up of the system.

When that works:

```sh
./setup.sh install     # install for fprintd: login, lock screen, sudo
./setup.sh uninstall   # remove it and put Goodix's driver back
```

A clean build with `setup.sh` is checked on Ubuntu 26.04 and Ubuntu 24.04. The driver itself has only been run on 26.04.

## Install from the PPA (Ubuntu)

First check that the machine has the sensor ([above](#is-this-your-fingerprint-reader)). Then:

```sh
sudo add-apt-repository ppa:agardoni/gx533c
sudo apt install libfprint-2-tod1-gx533c
fprintd-enroll          # enrol again: prints made with Goodix's driver do not apply
```

The [PPA](https://launchpad.net/~agardoni/+archive/ubuntu/gx533c) has packages for Ubuntu 22.04, 24.04, 26.04 and 26.10, built by Launchpad, and updates arrive with the system's. `sudo apt remove libfprint-2-tod1-gx533c` puts Goodix's driver back.

## Install a downloaded package

Packages are also attached to the [releases](https://github.com/legolabs/gx533c/releases). With the file for your Ubuntu release:

```sh
sudo apt install ./libfprint-2-tod1-gx533c_*ubuntu26.04_amd64.deb   # the file you downloaded
fprintd-enroll
```

The package sets Goodix's driver for this sensor aside and `sudo apt remove libfprint-2-tod1-gx533c` puts it back. The packages are built without AVX2 requirements. Installing, removing and taking over from a manual install are tested in clean Ubuntu 26.04 and 24.04 containers; with a real sensor only the 26.04 build has been run.

To build the package yourself: `packaging/build-deb.sh 26.04` (uses docker), or `dpkg-buildpackage -b -us -uc` on the target system. `packaging/ppa-source.sh` and `packaging/ppa-upload.sh` make and upload the source packages for a Launchpad PPA.

## Build by hand

```sh
sudo apt install build-essential pkg-config libfprint-2-tod-dev libfprint-2-dev \
                 libgusb-dev libglib2.0-dev libusb-1.0-0-dev libssl-dev
cd driver
make
```

This builds:

| File | What it is |
|---|---|
| `tod/libgx533c-tod.so` | the driver module |
| `gx533c` | talks to the sensor directly over libusb (`info`, `frame FILE`, `touch [N]`) |
| `fp_test` | drives the module through libfprint, as fprintd would |
| `gx_eval` | runs the matcher on recorded touches |

## Try it without installing

Your user needs access to the USB device (on Ubuntu, membership of `plugdev`). Nothing system-wide changes:

```sh
cd driver
export FP_TOD_DRIVERS_DIR=$PWD/tod GX533C_STATE_DIR=$PWD/../state
./fp_test info                       # opens and closes the sensor
./fp_test enroll ../state/test.print # 16 touches
./fp_test verify ../state/test.print 10
```

fprintd must not be holding the sensor at that moment (it only does while something is asking for a fingerprint).

## Install

```sh
./setup.sh install        # or, after building by hand: sudo driver/install.sh
```

This copies the module into libfprint's TOD directory and moves Goodix's `libfprint-tod-goodix-53xc-*.so` to `/usr/lib/gx533c-disabled` with `dpkg-divert`, because both drivers would claim the same sensor. Then enrol your fingers again (Settings → Users, or `fprintd-enroll`): prints enrolled with the Goodix driver do not apply to this one, and stay on disk untouched.

`./setup.sh uninstall` (or `sudo driver/uninstall.sh`) puts everything back.

## Measurements

All on one unit and one person, in single sittings, minutes after enrolment. They show that the driver works, not how it behaves across days, skin conditions or many people.

- Through libfprint, fresh enrolment: 39 of 39 normal touches of the enrolled finger matched, and 9 of 10 deliberately awkward ones (tip, side, tilted, quick).
- Other fingers of the same person: 24 touches rejected, the highest score being 0.48 against a threshold of 0.58. In two early sessions 7 further touches meant to be "other fingers" were accepted; the one whose score was recorded had the score of the enrolled finger (0.78), and the tester could not rule out having used that finger. Frames were not being saved at that point, so this stays unresolved. Once frames were saved, 10 of 10 were rejected and their 39 frames scored at most 0.38 against an independent enrolment.
- Mirrored copies of the owner's prints, used as stand-in impostors: 0 of 76 accepted.
- Enrolment takes about 20 seconds; a match takes about 30 ms of computation once the frame is read.

- Side by side with `libfprint-2-tod1-goodix` 0.0.6 on the same sensor, alternating blocks of five touches: the stock driver matched 11 of 15 touches with its existing enrolment and 6 of 10 with a fresh one; this driver matched 20 of 20. In four of five blocks the stock driver took 18 to 47 seconds to react to the first touch after being opened, and its process ended on its own twice (once confirmed as an abort). The stock driver ran outside fprintd for this test, alternating with this driver on the same sensor, so the slow first touch may be an effect of the test and not of that driver in normal use.

No measurement exists yet on other people's fingers, on suspend and resume, or on any other machine.

## Limits you should know

- **Security.** The accept threshold was set on the small sample above. A homemade matcher with an unmeasured false-accept rate should not protect anything you would not also protect with a short PIN. Help with a proper impostor data set is the most useful contribution.
- **Learning.** The enrolled map is extended after confident matches, and the grown copy is kept in `/var/lib/fprint/.gx533c`. It is not removed when a print is deleted from fprintd (libfprint does not tell a driver without on-device storage).
- **Suspend and resume.** The code restarts the sensor session when the sensor has lost it; this path has not been exercised.
- **One sensor model, one firmware.** Other 53xx sensors use related protocols but are not handled.

## Layout

```
debian/   packaging for the .deb; packaging/build-deb.sh builds it in a container;
          packaging/upstream-port.sh copies the driver into a libfprint source tree
driver/   C sources: gx_core (sensor session), gx_alg (clean-up, map, matcher),
          gx_tod (libfprint module), test tools, install scripts
proto/    Python prototype of the protocol and of the matcher, evaluation
          scripts, and the guided collection and test windows used during
          development (zenity, prompts in Italian). Exploratory code.
docs/     notes on the sensor protocol
```

Fingerprint recordings and enrolled prints are kept in `data/`, `data_u16/` and `state/`, which are ignored by git. Do not publish yours.

## Upstream status

The driver is proposed for inclusion in libfprint as a draft: [libfprint merge request 730](https://gitlab.freedesktop.org/libfprint/libfprint/-/merge_requests/730). Until that is decided, the PPA and the packages above are the way to use it.

## Other drivers for Goodix sensors

If this one does not fit your sensor or distribution, these projects may:

- [goodix-533c-driver](https://github.com/hellqvio86/goodix-533c-driver): a Rust driver and libfprint plugin for the same `27c6:533c`, verified by its author on Fedora.
- [goodix53x5-libfprint](https://github.com/Kostanos/goodix53x5-libfprint): a libfprint fork for `27c6:5335` and related sensors (XPS 13 9305, XPS 15 7590), with `533c` support.
- [goodix-fp-dump](https://github.com/goodix-fp-linux-dev/goodix-fp-dump): the community reverse-engineering effort for many Goodix sensors.

## Credits

The protocol was worked out with the help of earlier public reverse-engineering work on this sensor family: [goodix-fp-dump](https://github.com/goodix-fp-linux-dev/goodix-fp-dump) and its 53xc pull request, [goodix-533c-re](https://github.com/daemonhorn/goodix-533c-re), [goodix-533c-driver](https://github.com/hellqvio86/goodix-533c-driver) and [goodix53x5-libfprint](https://github.com/Kostanos/goodix53x5-libfprint). No code from Goodix's driver is included.

The code in this repository was written by Claude, Anthropic's AI model, working with Legolabs srl on the laptop it was tested on.

## Licence

LGPL-2.1-or-later, the licence of libfprint, so that the driver can be linked with it and, if it proves itself, proposed upstream. See [LICENSE](LICENSE).
