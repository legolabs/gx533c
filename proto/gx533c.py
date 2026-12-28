# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Goodix 27c6:533c (GF5288 + GM168SEC) host-side protocol, prototype.

Layers, bottom up:
  UsbLink     bulk OUT 0x01 / IN 0x83, 64-byte padded writes, stream reassembly
  packs       outer envelope: flags, u16 length, header checksum, payload
  messages    inner envelope (flags 0xa0): command, u16 length+1, payload, checksum
  Sensor      the commands this driver uses

Only commands that leave the sensor's flash alone are implemented: there is no
firmware erase/write and no PSK write in this file, on purpose.
"""
import struct
import time

import usb.core
import usb.util

VID, PID = 0x27C6, 0x533C
EP_OUT, EP_IN = 0x01, 0x83

FLAG_MSG = 0xA0        # MCU message protocol
FLAG_TLS = 0xB0        # TLS handshake records
FLAG_TLS_DATA = 0xB2   # TLS application data (images)

CMD_NOP = 0x00
CMD_GET_IMAGE = 0x20
CMD_FDT_DOWN = 0x32
CMD_FDT_UP = 0x34
CMD_FDT_MODE = 0x36
CMD_SLEEP = 0x60
CMD_WRITE_REG = 0x80
CMD_READ_REG = 0x82
CMD_UPLOAD_CONFIG = 0x90
CMD_RESET = 0xA2
CMD_READ_OTP = 0xA6
CMD_FW_VERSION = 0xA8
CMD_QUERY_MCU_STATE = 0xAE
CMD_ACK = 0xB0
CMD_REQUEST_TLS = 0xD0
CMD_TLS_ESTABLISHED = 0xD4
CMD_PSK_READ = 0xE4

CMD_NAMES = {v: k[4:] for k, v in dict(globals()).items() if k.startswith("CMD_")}


class ProtocolError(Exception):
    pass


class Timeout(Exception):
    pass


def pack_encode(payload: bytes, flags: int = FLAG_MSG) -> bytes:
    head = struct.pack("<BH", flags, len(payload))
    return head + bytes([sum(head) & 0xFF]) + payload


def msg_encode(cmd: int, payload: bytes, checksum: bool = True) -> bytes:
    body = struct.pack("<BH", cmd, len(payload) + 1) + payload
    return body + bytes([(0xAA - sum(body)) & 0xFF if checksum else 0x88])


def msg_decode(data: bytes):
    """Return (command, payload) of an inner message, checking its checksum."""
    if len(data) < 4:
        raise ProtocolError(f"short message: {data.hex()}")
    cmd, length = struct.unpack_from("<BH", data)
    if length < 1 or 3 + length > len(data):
        raise ProtocolError(f"bad message length {length} in {len(data)} bytes")
    end = 2 + length                       # index of the checksum byte
    want = data[end]
    if want != 0x88 and want != (0xAA - sum(data[:end])) & 0xFF:
        raise ProtocolError(f"bad message checksum for command {cmd:#04x}")
    return cmd, data[3:end]


class UsbLink:
    """Bulk transport with reassembly of packs out of the 64-byte stream."""

    def __init__(self, verbose: bool = False):
        self.verbose = verbose
        dev = usb.core.find(idVendor=VID, idProduct=PID)
        if dev is None:
            raise RuntimeError("sensor 27c6:533c not found")
        self.dev = dev
        if dev.is_kernel_driver_active(0):
            dev.detach_kernel_driver(0)
        usb.util.claim_interface(dev, 0)
        self.buf = bytearray()
        self.drain()

    def close(self):
        usb.util.release_interface(self.dev, 0)
        usb.util.dispose_resources(self.dev)

    def drain(self):
        """Drop replies left over from a previous user of the sensor."""
        self.buf.clear()
        for _ in range(32):
            try:
                self.dev.read(EP_IN, 0x4000, 100)
            except usb.core.USBTimeoutError:
                return

    def write_pack(self, pack: bytes):
        if self.verbose:
            print(f"  > {pack[:48].hex()}{'...' if len(pack) > 48 else ''} ({len(pack)})")
        if len(pack) % 64:
            pack += bytes(64 - len(pack) % 64)
        for i in range(0, len(pack), 64):
            self.dev.write(EP_OUT, pack[i:i + 64], 2000)

    def read_pack(self, timeout: float = 5.0):
        """Return (flags, payload) of the next pack."""
        deadline = time.monotonic() + timeout
        while True:
            pack = self._take()
            if pack is not None:
                if self.verbose:
                    f, p = pack
                    print(f"  < {f:02x} {p[:44].hex()}{'...' if len(p) > 44 else ''} ({len(p)})")
                return pack
            left = deadline - time.monotonic()
            if left <= 0:
                raise Timeout()
            try:
                chunk = self.dev.read(EP_IN, 0x4000, max(1, int(left * 1000)))
            except usb.core.USBTimeoutError:
                raise Timeout() from None
            self.buf += chunk.tobytes()

    def _take(self):
        buf = self.buf
        # padding after a pack is zeros up to the 64-byte boundary
        while buf and buf[0] == 0:
            del buf[0]
        if len(buf) < 4:
            return None
        flags, length, check = struct.unpack_from("<BHB", buf)
        if flags not in (FLAG_MSG, FLAG_TLS, FLAG_TLS_DATA) or check != (sum(buf[:3]) & 0xFF):
            bad = bytes(buf[:16]).hex()
            buf.clear()
            raise ProtocolError(f"bad pack header: {bad}")
        if len(buf) < 4 + length:
            return None
        payload = bytes(buf[4:4 + length])
        used = 4 + length
        if used % 64:
            used = min(len(buf), used + 64 - used % 64)
        del buf[:used]
        return flags, payload


class Sensor:
    def __init__(self, verbose: bool = False):
        self.link = UsbLink(verbose)
        self.verbose = verbose
        self.notices = []

    def close(self):
        self.link.close()

    # -- plumbing ---------------------------------------------------------

    def send(self, cmd: int, payload: bytes, checksum: bool = True):
        self.link.write_pack(pack_encode(msg_encode(cmd, payload, checksum)))

    def recv_msg(self, timeout: float = 5.0):
        flags, payload = self.link.read_pack(timeout)
        if flags != FLAG_MSG:
            raise ProtocolError(f"expected a message, got pack {flags:#04x}")
        return msg_decode(payload)

    def command(self, cmd: int, payload: bytes, reply: bool = True, timeout: float = 5.0):
        """Send a command; skip its ACK if the sensor sends one; return the reply.

        This sensor ACKs some commands and answers others directly, so the ACK
        is optional here. With reply=False the ACK (if any) is all we wait for.
        """
        self.send(cmd, payload)
        while True:
            try:
                got, data = self.recv_msg(timeout if reply else 1.0)
            except Timeout:
                if reply:
                    raise
                return None
            if got == CMD_ACK:
                if len(data) < 2 or data[0] != cmd:
                    raise ProtocolError(f"ACK for {data[:1].hex()} while waiting for {cmd:#04x}")
                if not data[1] & 1:
                    raise ProtocolError(f"command {cmd:#04x} refused: ack {data.hex()}")
                if not reply:
                    return None
                continue
            if got != cmd:
                if got in (CMD_FDT_DOWN, CMD_FDT_UP):
                    self.notices.append((got, data))
                    continue
                raise ProtocolError(f"reply to {got:#04x} while waiting for {cmd:#04x}")
            return data

    # -- read-only queries ------------------------------------------------

    def nop(self):
        self.send(CMD_NOP, bytes(4), checksum=False)
        try:
            self.recv_msg(0.2)
        except Timeout:
            pass

    def firmware_version(self) -> str:
        return self.command(CMD_FW_VERSION, b"\x00\x00").split(b"\x00")[0].decode()

    def psk_read(self, slot: int, length: int):
        """Read a PSK production record. Returns bytes, or None if absent."""
        data = self.command(CMD_PSK_READ, struct.pack("<IIII", length, 0, slot, 0))
        if not data or data[0] != 0:
            return None
        if len(data) < 9:
            raise ProtocolError("short PSK reply")
        (n,) = struct.unpack_from("<I", data, 5)
        return data[9:9 + n]

    def read_otp(self) -> bytes:
        return self.command(CMD_READ_OTP, b"\x00\x00")

    def read_register(self, address: int, length: int) -> bytes:
        return self.command(CMD_READ_REG, b"\x00" + struct.pack("<HB", address, length))

    def query_mcu_state(self) -> bytes:
        return self.command(CMD_QUERY_MCU_STATE, b"\x55")


# ---------------------------------------------------------------------------
# Secure channel: TLS 1.2 PSK, the sensor is the client and we are the server.
# ---------------------------------------------------------------------------
import ssl

TLS_CIPHER = "PSK-AES128-CBC-SHA256"
TLS_PREFIX = 9            # bytes in front of the TLS record in an image pack


class Channel:
    def __init__(self, psk: bytes = bytes(32)):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        ctx.set_ciphers(TLS_CIPHER + ":@SECLEVEL=0")
        ctx.set_psk_server_callback(lambda identity: psk)
        self.inb, self.outb = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.tls = ctx.wrap_bio(self.inb, self.outb, server_side=True)
        self.done = False

    def step(self, data: bytes) -> list:
        """Feed handshake bytes from the sensor; return records to send back."""
        if data:
            self.inb.write(data)
        try:
            self.tls.do_handshake()
            self.done = True
        except ssl.SSLWantReadError:
            pass
        out, records = self.outb.read(), []
        while out:
            n = 5 + int.from_bytes(out[3:5], "big")
            records.append(out[:n])
            out = out[n:]
        return records

    def decrypt(self, records: bytes) -> bytes:
        self.inb.write(records)
        plain = b""
        while True:
            try:
                plain += self.tls.read(0x4000)
            except ssl.SSLWantReadError:
                return plain


def _crc32_table():
    table = []
    for i in range(256):
        c = i << 24
        for _ in range(8):
            c = ((c << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if c & 0x80000000 else (c << 1) & 0xFFFFFFFF
        table.append(c)
    return table


_CRC32 = _crc32_table()


def crc32_mpeg2(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc = ((crc << 8) & 0xFFFFFFFF) ^ _CRC32[(crc >> 24) ^ b]
    return crc


# ---------------------------------------------------------------------------
# GF5288 sensor: calibration from OTP, configuration, finger detect, images.
# ---------------------------------------------------------------------------
WIDTH, HEIGHT = 108, 88
RAW12_BYTES = WIDTH * HEIGHT * 3 // 2     # 14256
FDT_BASE_LEN = 24

IRQ_FDT_DOWN, IRQ_FDT_UP, IRQ_FDT_MANUAL = 0x0002, 0x0200, 0x0100

# The 256-byte register table the sensor runs on. Byte 0 is a count; then
# (offset, size) byte pairs of sections; each section is (tag u16, value u16)
# entries; the last two bytes are a checksum.
DEFAULT_CONFIG = bytes.fromhex(
    "40116c7d28a528cd1ce910f900f900f9"
    "000402000008001111ba000180ca0007"
    "008400beb28600c5b98800b5ad8a009d"
    "958c0000be8e0000c5900000b5920000"
    "9d940000af960000bf980000b69a0000"
    "a730006c1c50000105d0000000700000"
    "00720078567400341226000012200010"
    "4012000304020216212c020a032a0102"
    "002200012024003200800005045c0000"
    "01560028205800010032002402820080"
    "0c2002880d2a01920722000120240014"
    "00800005045c00000156000820580003"
    "0032000804820080"  "0c2002880d2a0118"
    "045c0080005400000162000903640018"
    "008200800c2002880d2a0118045c0080"
    "00520008005400000100000000000000")

TAG_TCODE, TAG_DAC_L, TAG_DELTA_DOWN = 0x005C, 0x0220, 0x0082


def _crc8_table():
    table = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = ((c << 1) ^ 0x07) & 0xFF if c & 0x80 else (c << 1) & 0xFF
        table.append(c)
    return table


_CRC8 = _crc8_table()


class Calibration:
    """Per-unit values the factory stored in the sensor's OTP."""

    def __init__(self, otp: bytes):
        if len(otp) < 32:
            raise ProtocolError("short OTP")
        c = 0
        for i, b in enumerate(otp[:32]):
            if i != 25:
                c = _CRC8[c ^ b]
        if (~c & 0xFF) != otp[25]:
            raise ProtocolError("OTP checksum mismatch")
        diff = (otp[17] >> 1) & 0x1F
        self.tcode = otp[23] + 1 if otp[23] else 0
        if diff == 0:
            self.delta_fdt, self.delta_down, self.delta_up = 0, 0x0D, 0x0B
        else:
            t = ((diff + 5) * 0x32) >> 4
            self.delta_fdt, self.delta_down = t // 5, t // 3
            self.delta_up = max(0, self.delta_down - 2)
        if otp[17] == 0 or otp[22] == 0 or otp[31] == 0:
            self.dac_h, self.dac_l = 0x97, 0xD0
        else:
            self.dac_h = ((otp[17] << 8) ^ otp[22]) & 0x1FF
            self.dac_l = (((otp[17] & 0x40) << 2) ^ otp[31]) & 0x1FF

    def config(self) -> bytes:
        cfg = bytearray(DEFAULT_CONFIG)

        def patch(section, tag, value):
            base, size = cfg[1 + section * 2], cfg[2 + section * 2]
            for pos in range(base, min(base + size, 252), 4):
                if struct.unpack_from("<H", cfg, pos)[0] == tag:
                    struct.pack_into("<H", cfg, pos + 2, value & 0xFFFF)

        for section in (2, 3, 4):
            patch(section, TAG_TCODE, self.tcode)
        for section in (2, 3):
            patch(section, TAG_DAC_L, (self.dac_l << 4) | 8)
        patch(2, TAG_DELTA_DOWN, (self.delta_down << 8) | 0x80)
        total = 0xA5A5 + sum(struct.unpack_from("<127H", cfg))
        struct.pack_into("<H", cfg, 254, -total & 0xFFFF)
        return bytes(cfg)

    def __repr__(self):
        return (f"tcode={self.tcode:#x} delta_fdt={self.delta_fdt} delta_down={self.delta_down} "
                f"delta_up={self.delta_up} dac_h={self.dac_h:#x} dac_l={self.dac_l:#x}")


def unpack_raw12(data: bytes):
    """6 packed bytes -> 4 pixels of 12 bits. Returns a flat list."""
    px = []
    for i in range(0, len(data) - 5, 6):
        c = data[i:i + 6]
        px.append(((c[0] & 0x0F) << 8) | c[1])
        px.append((c[3] << 4) | (c[0] >> 4))
        px.append(((c[5] & 0x0F) << 8) | c[2])
        px.append((c[4] << 4) | (c[5] >> 4))
    return px


def fdt_base_from_reading(fdt: bytes) -> bytes:
    """Turn the 12 touch-area readings into the threshold table to arm with."""
    out = bytearray()
    for (v,) in struct.iter_unpack("<H", fdt[:FDT_BASE_LEN]):
        out += struct.pack("<H", (((v & 0xFFFE) * 0x80) | (v >> 1)) & 0xFFFF)
    return bytes(out)


class Session(Sensor):
    """An opened sensor with an established channel and a loaded config."""

    def open(self, psk: bytes = bytes(32)):
        import hashlib
        self.nop()
        self.firmware = self.firmware_version()
        if "_GM168SEC_APP_" not in self.firmware and "_GM168_APP_" not in self.firmware:
            raise ProtocolError(f"unsupported firmware {self.firmware}")
        have = self.psk_read(0xBB020001, 32)
        if have != hashlib.sha256(psk).digest():
            raise ProtocolError("the sensor holds a different PSK; refusing to touch it")
        self.reset_sensor()
        self.chip_id = self.read_register(0, 4)
        self.calib = Calibration(self.read_otp())
        self.handshake(psk)
        self.upload_config()

    def reset_sensor(self):
        data = self.command(CMD_RESET, bytes([0x05, 0x14]))
        time.sleep(0.01)
        return data

    def handshake(self, psk: bytes = bytes(32)):
        self.chan = Channel(psk)
        self.command(CMD_REQUEST_TLS, b"\x00\x00", reply=False)
        idle = 0
        while not self.chan.done:
            try:
                flags, payload = self.link.read_pack(0.05 if idle else 1.0)
                if flags != FLAG_TLS:
                    continue
                idle = 0
            except Timeout:
                payload = b""
                idle += 1
                if idle > 10:
                    raise ProtocolError("TLS handshake stalled")
            for record in self.chan.step(payload):
                self.link.write_pack(pack_encode(record, FLAG_TLS))
                time.sleep(0.003)

    def upload_config(self):
        reply = self.command(CMD_UPLOAD_CONFIG, self.calib.config())
        if not reply or reply[0] != 1:
            raise ProtocolError(f"config rejected: {reply.hex() if reply else reply}")

    def fdt_manual(self, base: bytes = bytes(FDT_BASE_LEN)) -> bytes:
        """Read the finger-detect areas now. Returns irq(2) touch(2) data(24)."""
        return self.command(CMD_FDT_MODE, bytes([0x0D, 0x01]) + base)

    def get_image(self, finger: bool, dac: int, tx: bool = True):
        op = (0x01 if tx else 0x81) | (0x40 if finger else 0)
        self.send(CMD_GET_IMAGE, bytes([op, 0x06]) + struct.pack("<H", dac))
        while True:
            flags, payload = self.link.read_pack(2.0)
            if flags == FLAG_MSG:
                cmd, data = msg_decode(payload)
                if cmd == CMD_ACK and data[0] == CMD_GET_IMAGE:
                    continue
                raise ProtocolError(f"unexpected message {cmd:#04x} {data.hex()} while reading an image")
            if flags == FLAG_TLS_DATA:
                break
        plain = self.chan.decrypt(payload[TLS_PREFIX:])
        if len(plain) != RAW12_BYTES + 4:
            raise ProtocolError(f"image of {len(plain)} bytes")
        t = plain[RAW12_BYTES:]               # CRC in the sensor's own byte order
        if crc32_mpeg2(plain[:RAW12_BYTES]) != (t[0] << 8 | t[1] | t[2] << 24 | t[3] << 16):
            raise ProtocolError("image CRC mismatch")
        return unpack_raw12(plain[:RAW12_BYTES])


class FingerSensor(Session):
    """Session plus finger-down / finger-up detection.

    The sensor has 12 touch areas. Their idle readings, taken once at open with
    no finger, are the reference: thresholds are only ever re-derived from a
    reading that looks idle against that reference, so a finger resting on the
    sensor at the wrong moment cannot become the new "no finger" level.
    The sensor's own finger-down notice is used when it comes, and the areas
    are also read directly every so often, so a missed notice costs a moment
    instead of hanging.
    """

    def open(self, psk: bytes = bytes(32)):
        super().open(psk)
        self.ref = self.read_areas()
        self.base_down = fdt_base_from_reading(struct.pack("<12H", *self.ref))
        self.idle_fdt = struct.pack("<12H", *self.ref)

    def read_areas(self):
        r = self.fdt_manual()
        return list(struct.unpack_from("<12H", r, 4))

    def touched(self, areas):
        """Bit mask of the areas a finger is on."""
        thr = 2 * self.calib.delta_down
        return sum(1 << i for i, (v, ref) in enumerate(zip(areas, self.ref)) if ref - v > thr)

    def track_idle(self, areas):
        """Follow slow drift, but only with a reading that is clearly idle."""
        if all(abs(v - ref) <= self.calib.delta_down for v, ref in zip(areas, self.ref)):
            self.ref = [(3 * ref + v + 2) // 4 for v, ref in zip(areas, self.ref)]
            self.base_down = fdt_base_from_reading(struct.pack("<12H", *self.ref))

    def arm_down(self):
        self.command(CMD_FDT_DOWN, bytes([0x0C, 0x01]) + self.base_down, reply=False)

    def wait_event(self, timeout: float):
        """Next finger-detect notice: (command, irq, touch, fdt) or None on timeout."""
        deadline = time.monotonic() + timeout
        while True:
            if self.notices:
                cmd, data = self.notices.pop(0)
            else:
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                try:
                    flags, payload = self.link.read_pack(min(left, 1.0))
                except Timeout:
                    continue
                if flags != FLAG_MSG:
                    continue
                cmd, data = msg_decode(payload)
            if cmd in (CMD_FDT_DOWN, CMD_FDT_UP) and len(data) >= 4 + FDT_BASE_LEN:
                irq, touch = struct.unpack_from("<HH", data)
                return cmd, irq, touch, list(struct.unpack_from("<12H", data, 4))
            if self.verbose:
                print(f"  (ignored message {cmd:#04x} {data.hex()})")

    def wait_down(self, timeout: float, should_stop=lambda: False, recheck: float = 1.0):
        """Block until a finger is on the sensor. Returns (touch mask, areas) or None."""
        deadline = time.monotonic() + timeout
        self.arm_down()
        while time.monotonic() < deadline and not should_stop():
            ev = self.wait_event(recheck)
            if ev and ev[0] == CMD_FDT_DOWN and ev[1] == IRQ_FDT_DOWN:
                return ev[2], ev[3]
            areas = self.read_areas()
            mask = self.touched(areas)
            if bin(mask).count("1") >= 2:
                return mask, areas
            if mask == 0:
                self.track_idle(areas)
            self.arm_down()
        return None

    def wait_up(self, timeout: float, should_stop=lambda: False):
        """Block until no area is touched any more. True if the finger left."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and not should_stop():
            areas = self.read_areas()
            if self.touched(areas) == 0:
                self.track_idle(areas)
                return True
            time.sleep(0.03)
        return False
