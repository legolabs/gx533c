# gx533c

An open libfprint driver for the Goodix `27c6:533c` fingerprint sensor (GF5288 behind a GM168SEC controller), the one found in the Dell XPS 15 9500 and its siblings.

It replaces Goodix's closed `libfprint-2-tod1-goodix` driver for this sensor. It loads through the same mechanism that driver uses on Ubuntu (libfprint "TOD" modules), so fprintd, GNOME, the lock screen and `sudo` use it without changes.

> **Experimental.** This driver has been tested on one laptop. Fingerprint matching is done by this code, on the host, and its false-accept rate has only been measured on a few dozen touches (see [Measurements](#measurements)). A fingerprint that unlocks your session is a security boundary: read the limits below before you rely on it.

## What it does

- Talks to the sensor over USB: secure channel, calibration from the sensor's own OTP data, finger detection, 108 × 88 pixel 12-bit frames.
- Enrols a finger as a stitched **map** of the skin, larger than one frame, because the sensor only sees 5.4 × 4.4 mm (about ten ridges) at a time.
- Verifies a touch by placing it on the map: a coarse search over rotation and shift, an exact refinement, then a small elastic correction for skin stretch.
- Reads the frame the moment the finger lands and keeps reading while it stays, so short taps work.
- After a confident match, adds the parts of the touch the map did not have yet, so the map grows towards where the finger lands in daily use.
- Never writes to the sensor's flash: there are no firmware or key-writing commands in the code. The configuration it uploads lives in the controller's RAM.

## Requirements

- The sensor must still have the factory all-zero pre-shared key. That is the state Goodix's Linux driver leaves it in. If another driver has set a different key (Windows' driver is reported to do so), `gx533c` refuses to start instead of rewriting it.
- Ubuntu or another distribution whose libfprint has the TOD loader (`libfprint-2-tod1`). Developed on Ubuntu 26.04 with libfprint 1.95.1+tod1 and sensor firmware `GF5288_GM168SEC_APP_13016`.
- An x86-64 CPU with AVX2 for the default build flags (`CFLAGS` can be overridden).

## Build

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
sudo ./install.sh
```

This copies the module into libfprint's TOD directory and moves Goodix's `libfprint-tod-goodix-53xc-*.so` to `/usr/lib/gx533c-disabled` with `dpkg-divert`, because both drivers would claim the same sensor. Then enrol your fingers again (Settings → Users, or `fprintd-enroll`): prints enrolled with the Goodix driver do not apply to this one, and stay on disk untouched.

`sudo ./uninstall.sh` puts everything back.

## Measurements

All on one unit and one person, in single sittings, minutes after enrolment. They show that the driver works, not how it behaves across days, skin conditions or many people.

- Through libfprint, fresh enrolment: 39 of 39 normal touches of the enrolled finger matched, and 9 of 10 deliberately awkward ones (tip, side, tilted, quick).
- Other fingers of the same person: 24 touches rejected, the highest score being 0.48 against a threshold of 0.58. In two early sessions 7 further touches meant to be "other fingers" were accepted; the one whose score was recorded had the score of the enrolled finger (0.78), and the tester could not rule out having used that finger. Frames were not being saved at that point, so this stays unresolved. Once frames were saved, 10 of 10 were rejected and their 39 frames scored at most 0.38 against an independent enrolment.
- Mirrored copies of the owner's prints, used as stand-in impostors: 0 of 76 accepted.
- Enrolment takes about 20 seconds; a match takes about 30 ms of computation once the frame is read.

No measurement exists yet on other people's fingers, on suspend and resume, or on any other machine.

## Limits you should know

- **Security.** The accept threshold was set on the small sample above. A homemade matcher with an unmeasured false-accept rate should not protect anything you would not also protect with a short PIN. Help with a proper impostor data set is the most useful contribution.
- **Learning.** The enrolled map is extended after confident matches, and the grown copy is kept in `/var/lib/fprint/.gx533c`. It is not removed when a print is deleted from fprintd (libfprint does not tell a driver without on-device storage).
- **Suspend and resume.** The code restarts the sensor session when the sensor has lost it; this path has not been exercised.
- **One sensor model, one firmware.** Other 53xx sensors use related protocols but are not handled.

## Layout

```
driver/   C sources: gx_core (sensor session), gx_alg (clean-up, map, matcher),
          gx_tod (libfprint module), test tools, install scripts
proto/    Python prototype of the protocol and of the matcher, evaluation
          scripts, and the guided collection and test windows used during
          development (zenity, prompts in Italian). Exploratory code.
docs/     notes on the sensor protocol
```

Fingerprint recordings and enrolled prints are kept in `data/`, `data_u16/` and `state/`, which are ignored by git. Do not publish yours.

## Credits

The protocol was worked out with the help of earlier public reverse-engineering work on this sensor family: [goodix-fp-dump](https://github.com/goodix-fp-linux-dev/goodix-fp-dump) and its 53xc pull request, [goodix-533c-re](https://github.com/daemonhorn/goodix-533c-re), [goodix-533c-driver](https://github.com/hellqvio86/goodix-533c-driver) and [goodix53x5-libfprint](https://github.com/Kostanos/goodix53x5-libfprint). No code from Goodix's driver is included.

The code in this repository was written by Claude, Anthropic's AI model, working with Legolabs srl on the laptop it was tested on.

## Licence

LGPL-2.1-or-later, the licence of libfprint, so that the driver can be linked with it and, if it proves itself, proposed upstream. See [LICENSE](LICENSE).
