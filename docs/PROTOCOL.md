# Notes on the 27c6:533c protocol

What `driver/gx_core.c` implements, written down for whoever wants to work on this sensor family. It covers only what the driver uses. Values marked "this unit" were observed on a single sensor.

## Hardware

- GF5288 capacitive sensor behind a GM168SEC controller; USB `27c6:533c`, interface 0, bulk OUT `0x01`, bulk IN `0x83`, 64-byte packets.
- 108 × 88 pixels of 12 bits, about 5.4 × 4.4 mm of skin (508 dpi).
- Matching is done on the host. The sensor only delivers images.

## Framing

**Pack** (outer envelope): `flags(1) length(u16 LE) checksum(1) payload`, where the checksum is the sum of the first three bytes. Written in 64-byte chunks padded with zeros.

| flags | payload |
|---|---|
| `0xa0` | one message to or from the controller |
| `0xb0` | TLS handshake records, one record per pack |
| `0xb2` | a 9-byte prefix, then one TLS application-data record (an image) |

**Message** (inside `0xa0`): `command(1) length+1(u16 LE) payload checksum(1)`. The checksum is `0xaa` minus the sum of all bytes before it, or `0x88` where it is not used (NOP).

**ACK**: a message with command `0xb0`; `data[0]` echoes the command, `data[1]` bit 0 says it was valid, bit 1 says the controller has lost its configuration and wants it uploaded again.

## Commands used

| cmd | meaning | request | reply |
|---|---|---|---|
| `0x00` | NOP | four zero bytes | none |
| `0xa8` | firmware version | `00 00` | string, e.g. `GF5288_GM168SEC_APP_13016` |
| `0xe4` | read pre-shared key record | `len(u32) 0 slot 0xbb020001 0` | `status(1) flags(4) len(4) sha256(psk)` |
| `0xa2` | reset sensor | `05 14` | |
| `0x82` | read register (chip id) | `00 00 00 04 00` | |
| `0xa6` | read OTP | `00 00` | 32 bytes |
| `0xd0` | request a TLS session | `00 00` | the sensor then starts the handshake |
| `0x90` | upload configuration | 256 bytes | `01` on success |
| `0x36` | read touch areas now | `0d 01` + 24 base bytes | `irq(2) touch(2) 12 × u16` |
| `0x32` | arm finger-down detection | `0c 01` + 24 base bytes | later an unsolicited `0x32` with irq `0x0002` |
| `0x34` | arm finger-up detection | | unsolicited, irq `0x0200` |
| `0x20` | get image | `op 06 dac_lo dac_hi` | image over the secure channel |
| `0x60` | sleep | `01 00` | |

An unsolicited `0xd0` from the sensor asks the host for a new TLS session.

The driver sends no command that writes the sensor's flash (firmware or key).

## Secure channel

TLS 1.2 with `PSK-AES128-CBC-SHA256`. The **sensor is the client** and the host the server; the identity is `Client_identity`. On a sensor last used by Goodix's Linux driver the key is 32 zero bytes: the `0xe4` reply then carries `sha256` of 32 zero bytes, which is how the driver recognises a sensor it can talk to.

Handshake records travel in `0xb0` packs, one record per pack, with a few milliseconds between records. The driver runs OpenSSL over memory BIOs.

## Images

`0x20` with op `0x01` returns a no-finger reference frame at the low gain (`dac_l`), op `0x41` a finger frame at the high gain (`dac_h`). The decrypted record is 14256 bytes of packed pixels followed by a CRC-32/MPEG-2 of them, stored in the byte order `d0<<8 | d1 | d2<<24 | d3<<16`.

Pixels are packed four to six bytes. A frame arrives in 60–70 ms.

With no finger, a frame at `dac_h` is almost entirely saturated; skin in contact brings pixels down into range. That gives a simple contact mask.

## Calibration from the OTP

The 32 OTP bytes carry a CRC-8 (polynomial 7) over all bytes but `[25]`, whose complement is stored in `[25]`.

```
diff       = (otp[17] >> 1) & 0x1f
tcode      = otp[23] + 1
t          = ((diff + 5) * 0x32) >> 4
delta_fdt  = t / 5
delta_down = t / 3
delta_up   = delta_down - 2
dac_h      = ((otp[17] << 8) ^ otp[22]) & 0x1ff
dac_l      = (((otp[17] & 0x40) << 2) ^ otp[31]) & 0x1ff
```

The configuration is a fixed 256-byte table with these patched in: tag `0x005c` = `tcode` in sections 2, 3 and 4; tag `0x0220` = `(dac_l << 4) | 8` in sections 2 and 3; tag `0x0082` = `(delta_down << 8) | 0x80` in section 2. The last two bytes are a checksum: minus (`0xa5a5` plus the sum of the 16-bit words).

## Finger detection

The sensor reports 12 touch areas. With no finger they sit near 300 on this unit and drop by 50–90 under a finger. The base sent with `0x32`/`0x36` is each idle value halved, twice per area.

Two things the driver learned the hard way:

- Touches are short (150–300 ms). Read the first frame immediately and keep reading while the finger stays; later frames are often already empty, and the first sometimes catches the finger half landed.
- Never derive the idle levels from a reading taken while a finger may be down. A finger only lowers a level, so of a saved idle value and a fresh reading, the higher is the better guess.

## Image clean-up

`gx_clean` in `driver/gx_alg.c`: subtract the no-finger frame after fitting it to the finger frame by least squares over the contact pixels, erode the contact mask by three pixels, band-pass between Gaussians of σ 1.0 and 4.5, divide by the local RMS (σ 6), clip to ±3.
