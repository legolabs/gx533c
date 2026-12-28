/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/*
 * Goodix 27c6:533c - sensor session. See gx_core.h.
 *
 * Wire format
 *   pack     flags(1) length(2 LE) sum-of-first-three(1) payload, written in
 *            64-byte chunks padded with zeros. flags 0xa0 carries one message,
 *            0xb0 TLS handshake records, 0xb2 a 9-byte prefix and a TLS
 *            application-data record (an image).
 *   message  command(1) length+1(2 LE) payload checksum(1), where the
 *            checksum is 0xaa minus the sum of everything before it (0x88
 *            when unused).
 * The secure channel is TLS 1.2 PSK-AES128-CBC-SHA256 with the sensor as the
 * client; OpenSSL does it over memory BIOs.
 */
#include "gx_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>

#define FLAG_MSG 0xa0
#define FLAG_TLS 0xb0
#define FLAG_TLS_DATA 0xb2

#define CMD_NOP 0x00
#define CMD_GET_IMAGE 0x20
#define CMD_FDT_DOWN 0x32
#define CMD_FDT_UP 0x34
#define CMD_FDT_MODE 0x36
#define CMD_SLEEP 0x60
#define CMD_READ_REG 0x82
#define CMD_UPLOAD_CONFIG 0x90
#define CMD_RESET 0xa2
#define CMD_READ_OTP 0xa6
#define CMD_FW_VERSION 0xa8
#define CMD_ACK 0xb0
#define CMD_REQUEST_TLS 0xd0
#define CMD_PSK_READ 0xe4

#define ACK_VALID 0x01
#define ACK_CONFIG_LOST 0x02

#define PSK_HASH_SLOT 0xbb020001u
#define TLS_PREFIX 9
#define RAW12_BYTES (GX_PIXELS * 3 / 2)
#define IRQ_FDT_DOWN 0x0002

#define RX_MAX (64 * 1024)
#define PACK_MAX (TLS_PREFIX + 5 + 16384 + 2048)

struct _GxSensor
{
  GxIo     io;
  char     err[256];
  char     firmware[64];
  GxCalib  calib;
  uint8_t  psk[32];

  uint8_t *rx;          /* bytes read and not yet parsed */
  size_t   rx_len;

  SSL_CTX *ctx;
  SSL     *ssl;
  BIO     *bin, *bout;

  uint16_t idle[GX_AREAS];
  int      have_idle;
  int      config_lost; /* an ACK said the MCU dropped its configuration */
  int      down_pending; /* a finger-down notice arrived while doing something else */
};

/* ------------------------------------------------------------------ util */

static int fail (GxSensor   *s,
                 int         code,
                 const char *fmt,
                 ...) __attribute__((format (printf, 3, 4)));

static int
fail (GxSensor *s, int code, const char *fmt, ...)
{
  va_list ap;

  va_start (ap, fmt);
  vsnprintf (s->err, sizeof s->err, fmt, ap);
  va_end (ap);
  return code;
}

static long
now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void
sleep_ms (int ms)
{
  struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

  nanosleep (&ts, NULL);
}

static int
stopped (GxSensor *s)
{
  return s->io.stop && s->io.stop (s->io.ctx);
}

static uint16_t
le16 (const uint8_t *p)
{
  return (uint16_t) (p[0] | p[1] << 8);
}

static void
put32 (uint8_t *p, uint32_t v)
{
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
}

/* ------------------------------------------------------------- transport */

static int
write_pack (GxSensor *s, uint8_t flags, const uint8_t *payload, size_t len)
{
  size_t total = (4 + len + 63) / 64 * 64;
  uint8_t *buf = calloc (1, total);
  int r;

  if (!buf)
    return fail (s, GX_ERR_IO, "out of memory");
  buf[0] = flags;
  buf[1] = len & 0xff;
  buf[2] = len >> 8;
  buf[3] = (uint8_t) (buf[0] + buf[1] + buf[2]);
  memcpy (buf + 4, payload, len);
  r = GX_OK;
  for (size_t off = 0; off < total && r == GX_OK; off += 64)
    r = s->io.write (s->io.ctx, buf + off, 64, 2000);
  free (buf);
  if (r != GX_OK)
    return fail (s, r, "USB write failed");
  return GX_OK;
}

/* Take the next whole pack out of the receive buffer, if there is one.
 * Returns 1 with *payload pointing into a malloc'd copy, 0 when more bytes
 * are needed, or an error. */
static int
take_pack (GxSensor *s, uint8_t *flags, uint8_t **payload, size_t *len)
{
  size_t pad = 0, n, used;

  /* A pack never starts with zero: zeros here are the previous pack's padding. */
  while (pad < s->rx_len && s->rx[pad] == 0)
    pad++;
  if (pad)
    {
      memmove (s->rx, s->rx + pad, s->rx_len - pad);
      s->rx_len -= pad;
    }
  if (s->rx_len < 4)
    return 0;
  if (((s->rx[0] >> 4) != 0xa && (s->rx[0] >> 4) != 0xb) ||
      (uint8_t) (s->rx[0] + s->rx[1] + s->rx[2]) != s->rx[3])
    {
      s->rx_len = 0;
      return fail (s, GX_ERR_PROTO, "bad pack header");
    }
  n = le16 (s->rx + 1);
  if (n > PACK_MAX)
    {
      s->rx_len = 0;
      return fail (s, GX_ERR_PROTO, "pack of %zu bytes", n);
    }
  if (s->rx_len < 4 + n)
    return 0;
  *flags = s->rx[0];
  *len = n;
  *payload = malloc (n ? n : 1);
  if (!*payload)
    return fail (s, GX_ERR_IO, "out of memory");
  memcpy (*payload, s->rx + 4, n);
  used = 4 + n;
  memmove (s->rx, s->rx + used, s->rx_len - used);
  s->rx_len -= used;
  return 1;
}

static int
read_pack (GxSensor *s, int timeout_ms, uint8_t *flags, uint8_t **payload, size_t *len)
{
  long deadline = now_ms () + timeout_ms;

  for (;;)
    {
      int r = take_pack (s, flags, payload, len);
      long left;

      if (r)
        return r < 0 ? r : GX_OK;
      if (stopped (s))
        return fail (s, GX_ERR_CANCELLED, "cancelled");
      left = deadline - now_ms ();
      if (left <= 0)
        return GX_ERR_TIMEOUT;
      if (s->rx_len + 16384 > RX_MAX)
        {
          s->rx_len = 0;
          return fail (s, GX_ERR_PROTO, "receive buffer overrun");
        }
      /* Short slices, so a stop request is noticed quickly. */
      r = s->io.read (s->io.ctx, s->rx + s->rx_len, 16384, left > 200 ? 200 : (unsigned) left);
      if (r == GX_ERR_TIMEOUT)
        continue;
      if (r < 0)
        return fail (s, r, r == GX_ERR_CANCELLED ? "cancelled" : "USB read failed");
      s->rx_len += (size_t) r;
    }
}

static void
drain (GxSensor *s)
{
  s->rx_len = 0;
  for (int i = 0; i < 32; i++)
    if (s->io.read (s->io.ctx, s->rx, 16384, 50) <= 0)
      break;
  s->rx_len = 0;
  s->down_pending = 0;
}

/* -------------------------------------------------------------- messages */

static int
send_msg (GxSensor *s, uint8_t cmd, const uint8_t *payload, size_t len, int checksum)
{
  uint8_t buf[300];
  uint8_t sum = 0;

  if (len + 4 > sizeof buf)
    return fail (s, GX_ERR_PROTO, "message too long");
  buf[0] = cmd;
  buf[1] = (len + 1) & 0xff;
  buf[2] = (len + 1) >> 8;
  memcpy (buf + 3, payload, len);
  for (size_t i = 0; i < 3 + len; i++)
    sum += buf[i];
  buf[3 + len] = checksum ? (uint8_t) (0xaa - sum) : 0x88;
  return write_pack (s, FLAG_MSG, buf, len + 4);
}

/* Split a message pack. *data points into msg. */
static int
parse_msg (GxSensor *s, const uint8_t *msg, size_t len, uint8_t *cmd, const uint8_t **data, size_t *dlen)
{
  size_t n;
  uint8_t sum = 0;

  if (len < 4)
    return fail (s, GX_ERR_PROTO, "short message");
  n = le16 (msg + 1);
  if (n < 1 || 3 + n > len)
    return fail (s, GX_ERR_PROTO, "bad message length");
  for (size_t i = 0; i < 2 + n; i++)
    sum += msg[i];
  if (msg[2 + n] != 0x88 && msg[2 + n] != (uint8_t) (0xaa - sum))
    return fail (s, GX_ERR_PROTO, "bad checksum on message 0x%02x", msg[0]);
  *cmd = msg[0];
  *data = msg + 3;
  *dlen = n - 1;
  return GX_OK;
}

/* Things the sensor says on its own initiative. Returns 1 when msg was one. */
static int
note_unsolicited (GxSensor *s, uint8_t waiting_for, uint8_t cmd, const uint8_t *data, size_t dlen)
{
  if (cmd == waiting_for)
    return 0;
  if (cmd == CMD_FDT_DOWN || cmd == CMD_FDT_UP)
    {
      if (cmd == CMD_FDT_DOWN && dlen >= 2 && le16 (data) == IRQ_FDT_DOWN)
        s->down_pending = 1;
      return 1;
    }
  return 0;
}

/* Send a command and return its reply in out (up to max bytes, *got set).
 * The sensor ACKs some commands and answers others directly, so the ACK is
 * optional. want_reply 0: wait only for the ACK, briefly. */
static int
command (GxSensor *s, uint8_t cmd, const uint8_t *payload, size_t len,
         int want_reply, uint8_t *out, size_t max, size_t *got)
{
  int r = send_msg (s, cmd, payload, len, 1);

  if (got)
    *got = 0;
  if (r != GX_OK)
    return r;
  for (;;)
    {
      uint8_t flags = 0, mcmd, *pack;
      const uint8_t *data;
      size_t plen, dlen;

      r = read_pack (s, want_reply ? 2000 : 1000, &flags, &pack, &plen);
      if (r == GX_ERR_TIMEOUT)
        return want_reply ? fail (s, GX_ERR_TIMEOUT, "no reply to command 0x%02x", cmd) : GX_OK;
      if (r != GX_OK)
        return r;
      if (flags != FLAG_MSG)
        {
          free (pack);
          continue;
        }
      r = parse_msg (s, pack, plen, &mcmd, &data, &dlen);
      if (r != GX_OK)
        {
          free (pack);
          return r;
        }
      if (mcmd == CMD_ACK)
        {
          int mine = dlen >= 2 && data[0] == cmd;
          int ok = mine && (data[1] & ACK_VALID);

          if (mine && (data[1] & ACK_CONFIG_LOST))
            s->config_lost = 1;
          free (pack);
          if (!mine)
            continue;
          if (!ok)
            return fail (s, GX_ERR_PROTO, "command 0x%02x refused", cmd);
          if (!want_reply)
            return GX_OK;
          continue;
        }
      if (note_unsolicited (s, cmd, mcmd, data, dlen))
        {
          free (pack);
          continue;
        }
      if (mcmd != cmd)
        {
          free (pack);
          return fail (s, GX_ERR_PROTO, "reply 0x%02x while waiting for 0x%02x", mcmd, cmd);
        }
      if (dlen > max)
        dlen = max;
      if (out)
        memcpy (out, data, dlen);
      if (got)
        *got = dlen;
      free (pack);
      return GX_OK;
    }
}

/* ----------------------------------------------------------- calibration */

static uint8_t
crc8 (const uint8_t *otp)
{
  uint8_t c = 0;

  for (int i = 0; i < 32; i++)
    {
      if (i == 25)
        continue;
      c ^= otp[i];
      for (int b = 0; b < 8; b++)
        c = (c & 0x80) ? (uint8_t) ((c << 1) ^ 0x07) : (uint8_t) (c << 1);
    }
  return c;
}

/* Per-unit values the factory stored in the sensor's OTP. */
static int
calib_from_otp (GxSensor *s, const uint8_t *otp)
{
  GxCalib *c = &s->calib;
  unsigned diff = (otp[17] >> 1) & 0x1f;

  if ((uint8_t) ~crc8 (otp) != otp[25])
    return fail (s, GX_ERR_UNSUPPORTED, "OTP checksum mismatch (sensor not provisioned?)");
  c->tcode = otp[23] ? otp[23] + 1 : 0;
  if (diff == 0)
    {
      c->delta_fdt = 0;
      c->delta_down = 0x0d;
      c->delta_up = 0x0b;
    }
  else
    {
      unsigned t = ((diff + 5) * 0x32) >> 4;

      c->delta_fdt = t / 5;
      c->delta_down = t / 3;
      c->delta_up = c->delta_down > 2 ? c->delta_down - 2 : 0;
    }
  if (otp[17] == 0 || otp[22] == 0 || otp[31] == 0)
    {
      c->dac_h = 0x97;
      c->dac_l = 0xd0;
    }
  else
    {
      c->dac_h = ((otp[17] << 8) ^ otp[22]) & 0x1ff;
      c->dac_l = (((otp[17] & 0x40) << 2) ^ otp[31]) & 0x1ff;
    }
  return GX_OK;
}

/* The register table the sensor runs on: byte 0, then (offset, size) pairs of
 * sections, each a run of (tag, value) 16-bit pairs, then a checksum. */
static const uint8_t default_config[256] = {
  0x40, 0x11, 0x6c, 0x7d, 0x28, 0xa5, 0x28, 0xcd, 0x1c, 0xe9, 0x10, 0xf9, 0x00, 0xf9, 0x00, 0xf9,
  0x00, 0x04, 0x02, 0x00, 0x00, 0x08, 0x00, 0x11, 0x11, 0xba, 0x00, 0x01, 0x80, 0xca, 0x00, 0x07,
  0x00, 0x84, 0x00, 0xbe, 0xb2, 0x86, 0x00, 0xc5, 0xb9, 0x88, 0x00, 0xb5, 0xad, 0x8a, 0x00, 0x9d,
  0x95, 0x8c, 0x00, 0x00, 0xbe, 0x8e, 0x00, 0x00, 0xc5, 0x90, 0x00, 0x00, 0xb5, 0x92, 0x00, 0x00,
  0x9d, 0x94, 0x00, 0x00, 0xaf, 0x96, 0x00, 0x00, 0xbf, 0x98, 0x00, 0x00, 0xb6, 0x9a, 0x00, 0x00,
  0xa7, 0x30, 0x00, 0x6c, 0x1c, 0x50, 0x00, 0x01, 0x05, 0xd0, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00,
  0x00, 0x72, 0x00, 0x78, 0x56, 0x74, 0x00, 0x34, 0x12, 0x26, 0x00, 0x00, 0x12, 0x20, 0x00, 0x10,
  0x40, 0x12, 0x00, 0x03, 0x04, 0x02, 0x02, 0x16, 0x21, 0x2c, 0x02, 0x0a, 0x03, 0x2a, 0x01, 0x02,
  0x00, 0x22, 0x00, 0x01, 0x20, 0x24, 0x00, 0x32, 0x00, 0x80, 0x00, 0x05, 0x04, 0x5c, 0x00, 0x00,
  0x01, 0x56, 0x00, 0x28, 0x20, 0x58, 0x00, 0x01, 0x00, 0x32, 0x00, 0x24, 0x02, 0x82, 0x00, 0x80,
  0x0c, 0x20, 0x02, 0x88, 0x0d, 0x2a, 0x01, 0x92, 0x07, 0x22, 0x00, 0x01, 0x20, 0x24, 0x00, 0x14,
  0x00, 0x80, 0x00, 0x05, 0x04, 0x5c, 0x00, 0x00, 0x01, 0x56, 0x00, 0x08, 0x20, 0x58, 0x00, 0x03,
  0x00, 0x32, 0x00, 0x08, 0x04, 0x82, 0x00, 0x80, 0x0c, 0x20, 0x02, 0x88, 0x0d, 0x2a, 0x01, 0x18,
  0x04, 0x5c, 0x00, 0x80, 0x00, 0x54, 0x00, 0x00, 0x01, 0x62, 0x00, 0x09, 0x03, 0x64, 0x00, 0x18,
  0x00, 0x82, 0x00, 0x80, 0x0c, 0x20, 0x02, 0x88, 0x0d, 0x2a, 0x01, 0x18, 0x04, 0x5c, 0x00, 0x80,
  0x00, 0x52, 0x00, 0x08, 0x00, 0x54, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void
config_patch (uint8_t *cfg, int section, uint16_t tag, uint16_t value)
{
  unsigned base = cfg[1 + section * 2], size = cfg[2 + section * 2];

  for (unsigned pos = base; pos + 4 <= base + size && pos + 4 <= 254; pos += 4)
    if (le16 (cfg + pos) == tag)
      {
        cfg[pos + 2] = value & 0xff;
        cfg[pos + 3] = value >> 8;
      }
}

static void
build_config (const GxCalib *c, uint8_t *cfg)
{
  uint16_t sum = 0xa5a5;

  memcpy (cfg, default_config, 256);
  for (int section = 2; section <= 4; section++)
    config_patch (cfg, section, 0x005c, c->tcode);
  for (int section = 2; section <= 3; section++)
    config_patch (cfg, section, 0x0220, (uint16_t) ((c->dac_l << 4) | 8));
  config_patch (cfg, 2, 0x0082, (uint16_t) ((c->delta_down << 8) | 0x80));
  for (int i = 0; i < 254; i += 2)
    sum += le16 (cfg + i);
  sum = (uint16_t) (0 - sum);
  cfg[254] = sum & 0xff;
  cfg[255] = sum >> 8;
}

static int
upload_config (GxSensor *s)
{
  uint8_t cfg[256], reply[8];
  size_t got;
  int r;

  build_config (&s->calib, cfg);
  r = command (s, CMD_UPLOAD_CONFIG, cfg, sizeof cfg, 1, reply, sizeof reply, &got);
  if (r != GX_OK)
    return r;
  if (got < 1 || reply[0] != 1)
    return fail (s, GX_ERR_PROTO, "the sensor rejected its configuration");
  s->config_lost = 0;
  return GX_OK;
}

/* -------------------------------------------------------- secure channel */

static unsigned int
psk_cb (SSL *ssl, const char *identity, unsigned char *psk, unsigned int max)
{
  GxSensor *s = SSL_get_app_data (ssl);

  (void) identity;
  if (max < sizeof s->psk)
    return 0;
  memcpy (psk, s->psk, sizeof s->psk);
  return sizeof s->psk;
}

static void
tls_free (GxSensor *s)
{
  if (s->ssl)
    SSL_free (s->ssl); /* frees the BIOs too */
  if (s->ctx)
    SSL_CTX_free (s->ctx);
  s->ssl = NULL;
  s->ctx = NULL;
  s->bin = s->bout = NULL;
}

static int
tls_new (GxSensor *s)
{
  tls_free (s);
  s->ctx = SSL_CTX_new (TLS_server_method ());
  if (!s->ctx ||
      !SSL_CTX_set_min_proto_version (s->ctx, TLS1_2_VERSION) ||
      !SSL_CTX_set_max_proto_version (s->ctx, TLS1_2_VERSION) ||
      !SSL_CTX_set_cipher_list (s->ctx, "PSK-AES128-CBC-SHA256:@SECLEVEL=0"))
    return fail (s, GX_ERR_IO, "TLS setup failed");
  SSL_CTX_set_options (s->ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION);
  SSL_CTX_set_psk_server_callback (s->ctx, psk_cb);
  s->ssl = SSL_new (s->ctx);
  s->bin = BIO_new (BIO_s_mem ());
  s->bout = BIO_new (BIO_s_mem ());
  if (!s->ssl || !s->bin || !s->bout)
    {
      if (!s->ssl)
        {
          BIO_free (s->bin);
          BIO_free (s->bout);
        }
      return fail (s, GX_ERR_IO, "TLS setup failed");
    }
  BIO_set_mem_eof_return (s->bin, -1);
  SSL_set_bio (s->ssl, s->bin, s->bout);
  SSL_set_app_data (s->ssl, s);
  SSL_set_accept_state (s->ssl);
  return GX_OK;
}

/* Send what OpenSSL produced, one pack per TLS record. */
static int
tls_flush (GxSensor *s)
{
  char *data;
  long len = BIO_get_mem_data (s->bout, &data);
  long off = 0;
  int r = GX_OK;

  while (r == GX_OK && off + 5 <= len)
    {
      long n = 5 + ((unsigned char) data[off + 3] << 8 | (unsigned char) data[off + 4]);

      if (off + n > len)
        break;
      r = write_pack (s, FLAG_TLS, (const uint8_t *) data + off, (size_t) n);
      sleep_ms (3);
      off += n;
    }
  (void) BIO_reset (s->bout);
  return r;
}

static int
handshake (GxSensor *s)
{
  static const uint8_t zero2[2] = { 0, 0 };
  int r, idle = 0;

  if ((r = tls_new (s)) != GX_OK)
    return r;
  if ((r = command (s, CMD_REQUEST_TLS, zero2, 2, 0, NULL, 0, NULL)) != GX_OK)
    return r;
  while (!SSL_is_init_finished (s->ssl))
    {
      uint8_t flags = 0, *pack = NULL;
      size_t plen = 0;
      int h;

      r = read_pack (s, idle ? 50 : 1000, &flags, &pack, &plen);
      if (r == GX_ERR_TIMEOUT)
        {
          if (++idle > 10)
            return fail (s, GX_ERR_PROTO, "TLS handshake stalled");
        }
      else if (r != GX_OK)
        {
          return r;
        }
      else if (flags == FLAG_TLS)
        {
          BIO_write (s->bin, pack, (int) plen);
          idle = 0;
        }
      free (pack);
      h = SSL_do_handshake (s->ssl);
      if (h != 1 && SSL_get_error (s->ssl, h) != SSL_ERROR_WANT_READ)
        {
          ERR_clear_error ();
          return fail (s, GX_ERR_PROTO, "TLS handshake failed (wrong key?)");
        }
      if ((r = tls_flush (s)) != GX_OK)
        return r;
    }
  return GX_OK;
}

/* ------------------------------------------------------------------ open */

GxSensor *
gx_sensor_new (const GxIo *io)
{
  GxSensor *s = calloc (1, sizeof *s);

  if (!s)
    return NULL;
  s->io = *io;
  s->rx = malloc (RX_MAX);
  if (!s->rx)
    {
      free (s);
      return NULL;
    }
  return s;
}

void
gx_sensor_free (GxSensor *s)
{
  if (!s)
    return;
  tls_free (s);
  OPENSSL_cleanse (s->psk, sizeof s->psk);
  free (s->rx);
  free (s);
}

const char *
gx_sensor_error (const GxSensor *s)
{
  return s->err[0] ? s->err : "unknown error";
}

const char *
gx_sensor_firmware (const GxSensor *s)
{
  return s->firmware;
}

const GxCalib *
gx_sensor_calib (const GxSensor *s)
{
  return &s->calib;
}

int
gx_sensor_open (GxSensor *s)
{
  static const uint8_t zero4[4] = { 0 }, zero2[2] = { 0 };
  static const uint8_t reset[2] = { 0x05, 0x14 };
  static const uint8_t chip[5] = { 0, 0, 0, 4, 0 };
  uint8_t buf[128], want[32], req[16] = { 0 };
  unsigned int hlen = 0;
  size_t got;
  int r;

  s->err[0] = 0;
  drain (s);

  /* Wake. The answer to this one is optional. */
  if ((r = send_msg (s, CMD_NOP, zero4, 4, 0)) != GX_OK)
    return r;
  drain (s);

  if ((r = command (s, CMD_FW_VERSION, zero2, 2, 1, buf, sizeof buf - 1, &got)) != GX_OK)
    return r;
  buf[got] = 0;
  snprintf (s->firmware, sizeof s->firmware, "%.63s", (char *) buf);
  if (!strstr (s->firmware, "_GM168SEC_APP_") && !strstr (s->firmware, "_GM168_APP_"))
    return fail (s, GX_ERR_UNSUPPORTED, "unsupported sensor firmware '%s'", s->firmware);

  /* The key in the sensor must be the one we hold (all zeros from the
   * factory). If it is not, stop: this driver never writes one. */
  put32 (req, 32);
  put32 (req + 8, PSK_HASH_SLOT);
  if ((r = command (s, CMD_PSK_READ, req, 16, 1, buf, sizeof buf, &got)) != GX_OK)
    return r;
  EVP_Digest (s->psk, sizeof s->psk, want, &hlen, EVP_sha256 (), NULL);
  if (got < 9 + 32 || buf[0] != 0 || memcmp (buf + 9, want, 32) != 0)
    return fail (s, GX_ERR_UNSUPPORTED,
                 "the sensor holds a key this driver does not know (set by Windows?)");

  if ((r = command (s, CMD_RESET, reset, 2, 1, buf, sizeof buf, &got)) != GX_OK)
    return r;
  sleep_ms (10);
  if ((r = command (s, CMD_READ_REG, chip, 5, 1, buf, sizeof buf, &got)) != GX_OK)
    return r;
  if ((r = command (s, CMD_READ_OTP, zero2, 2, 1, buf, sizeof buf, &got)) != GX_OK)
    return r;
  if (got < 32)
    return fail (s, GX_ERR_PROTO, "short OTP");
  if ((r = calib_from_otp (s, buf)) != GX_OK)
    return r;
  if ((r = handshake (s)) != GX_OK)
    return r;
  if ((r = upload_config (s)) != GX_OK)
    return r;
  return GX_OK;
}

void
gx_sensor_sleep (GxSensor *s)
{
  static const uint8_t payload[2] = { 0x01, 0x00 };

  command (s, CMD_SLEEP, payload, 2, 0, NULL, 0, NULL);
}

/* ---------------------------------------------------------- finger detect */

int
gx_sensor_read_areas (GxSensor *s, uint16_t areas[GX_AREAS])
{
  uint8_t req[2 + 24] = { 0x0d, 0x01 }, reply[64];
  size_t got;
  int r = command (s, CMD_FDT_MODE, req, sizeof req, 1, reply, sizeof reply, &got);

  if (r != GX_OK)
    return r;
  if (got < 4 + 2 * GX_AREAS)
    return fail (s, GX_ERR_PROTO, "short touch-area reading");
  for (int i = 0; i < GX_AREAS; i++)
    areas[i] = le16 (reply + 4 + 2 * i);
  return GX_OK;
}

void
gx_sensor_get_idle (const GxSensor *s, uint16_t areas[GX_AREAS])
{
  memcpy (areas, s->idle, sizeof s->idle);
}

void
gx_sensor_set_idle (GxSensor *s, const uint16_t areas[GX_AREAS])
{
  memcpy (s->idle, areas, sizeof s->idle);
  s->have_idle = 1;
}

unsigned
gx_sensor_touched (const GxSensor *s, const uint16_t areas[GX_AREAS])
{
  unsigned mask = 0;
  int thr = 2 * s->calib.delta_down;

  for (int i = 0; i < GX_AREAS; i++)
    if ((int) s->idle[i] - (int) areas[i] > thr)
      mask |= 1u << i;
  return mask;
}

static int
popcount12 (unsigned m)
{
  int n = 0;

  for (; m; m &= m - 1)
    n++;
  return n;
}

/* Follow slow drift of the idle level, but only with a reading that is
 * clearly idle already: a resting finger can never become "no finger". */
static void
track_idle (GxSensor *s, const uint16_t areas[GX_AREAS])
{
  for (int i = 0; i < GX_AREAS; i++)
    if (abs ((int) areas[i] - (int) s->idle[i]) > (int) s->calib.delta_down)
      return;
  for (int i = 0; i < GX_AREAS; i++)
    s->idle[i] = (uint16_t) ((3 * s->idle[i] + areas[i] + 2) / 4);
}

static int
arm_down (GxSensor *s)
{
  uint8_t req[2 + 24] = { 0x0c, 0x01 };

  for (int i = 0; i < GX_AREAS; i++)
    req[2 + 2 * i] = req[3 + 2 * i] = (uint8_t) (s->idle[i] >> 1);
  s->down_pending = 0;
  return command (s, CMD_FDT_DOWN, req, sizeof req, 0, NULL, 0, NULL);
}

int
gx_sensor_wait_down (GxSensor *s, int timeout_ms)
{
  long deadline = now_ms () + timeout_ms;
  uint16_t areas[GX_AREAS] = { 0 };
  int r;

  if (!s->have_idle)
    return fail (s, GX_ERR_PROTO, "no idle reference");
  for (;;)
    {
      long slice_end = now_ms () + 700;

      /* The sensor's own notice is the fast path... */
      if ((r = arm_down (s)) != GX_OK)
        return r;
      while (!s->down_pending && now_ms () < slice_end)
        {
          uint8_t flags = 0, cmd, *pack;
          const uint8_t *data;
          size_t plen, dlen;

          r = read_pack (s, 100, &flags, &pack, &plen);
          if (r == GX_ERR_TIMEOUT)
            {
              if (timeout_ms >= 0 && now_ms () >= deadline)
                return GX_ERR_TIMEOUT;
              continue;
            }
          if (r != GX_OK)
            return r;
          if (flags == FLAG_MSG && parse_msg (s, pack, plen, &cmd, &data, &dlen) == GX_OK)
            note_unsolicited (s, 0xff, cmd, data, dlen);
          free (pack);
        }
      if (s->down_pending)
        {
          s->down_pending = 0;
          return GX_OK;
        }
      /* ...and a direct look at the areas catches whatever it missed. */
      if ((r = gx_sensor_read_areas (s, areas)) != GX_OK)
        return r;
      if (popcount12 (gx_sensor_touched (s, areas)) >= 2)
        return GX_OK;
      if (gx_sensor_touched (s, areas) == 0)
        track_idle (s, areas);
      if (s->config_lost && (r = upload_config (s)) != GX_OK)
        return r;
      if (timeout_ms >= 0 && now_ms () >= deadline)
        return GX_ERR_TIMEOUT;
    }
}

int
gx_sensor_wait_up (GxSensor *s, int timeout_ms)
{
  long deadline = now_ms () + timeout_ms;
  uint16_t areas[GX_AREAS] = { 0 };
  int r;

  for (;;)
    {
      if ((r = gx_sensor_read_areas (s, areas)) != GX_OK)
        return r;
      if (gx_sensor_touched (s, areas) == 0)
        {
          track_idle (s, areas);
          return GX_OK;
        }
      if (stopped (s))
        return fail (s, GX_ERR_CANCELLED, "cancelled");
      if (timeout_ms >= 0 && now_ms () >= deadline)
        return GX_ERR_TIMEOUT;
      sleep_ms (30);
    }
}

/* ----------------------------------------------------------------- frames */

static uint32_t
crc32_mpeg2 (const uint8_t *data, size_t len)
{
  uint32_t crc = 0xffffffffu;

  for (size_t i = 0; i < len; i++)
    {
      crc ^= (uint32_t) data[i] << 24;
      for (int b = 0; b < 8; b++)
        crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04c11db7u : crc << 1;
    }
  return crc;
}

int
gx_sensor_frame (GxSensor *s, int finger, uint16_t *px)
{
  uint16_t dac = finger ? s->calib.dac_h : s->calib.dac_l;
  uint8_t req[4] = { finger ? 0x41 : 0x01, 0x06, dac & 0xff, dac >> 8 };
  uint8_t *pack = NULL, flags = 0;
  uint8_t plain[RAW12_BYTES + 64];
  size_t plen = 0;
  int r, n, total = 0;

  if (!s->ssl || !SSL_is_init_finished (s->ssl))
    return fail (s, GX_ERR_PROTO, "no secure channel");
  if (s->config_lost && (r = upload_config (s)) != GX_OK)
    return r;
  if ((r = send_msg (s, CMD_GET_IMAGE, req, sizeof req, 1)) != GX_OK)
    return r;
  for (;;)
    {
      uint8_t cmd = 0;
      const uint8_t *data = NULL;
      size_t dlen = 0;

      r = read_pack (s, 2000, &flags, &pack, &plen);
      if (r == GX_ERR_TIMEOUT)
        return fail (s, GX_ERR_TIMEOUT, "no image from the sensor");
      if (r != GX_OK)
        return r;
      if (flags == FLAG_TLS_DATA)
        break;
      if (flags == FLAG_MSG && parse_msg (s, pack, plen, &cmd, &data, &dlen) == GX_OK)
        {
          if (cmd == CMD_ACK && dlen >= 2 && data[0] == CMD_GET_IMAGE)
            {
              if (data[1] & ACK_CONFIG_LOST)
                s->config_lost = 1;
              if (!(data[1] & ACK_VALID))
                {
                  free (pack);
                  return fail (s, GX_ERR_PROTO, "image request refused");
                }
            }
          else if (cmd == CMD_REQUEST_TLS)
            {
              /* The MCU lost its session (power dip): the caller reopens. */
              free (pack);
              return fail (s, GX_ERR_PROTO, "the sensor asked for a new session");
            }
          else
            {
              note_unsolicited (s, 0xff, cmd, data, dlen);
            }
        }
      free (pack);
      pack = NULL;
    }
  if (plen <= TLS_PREFIX + 5)
    {
      free (pack);
      return fail (s, GX_ERR_PROTO, "short image pack");
    }
  BIO_write (s->bin, pack + TLS_PREFIX, (int) (plen - TLS_PREFIX));
  free (pack);
  while (total < (int) sizeof plain &&
         (n = SSL_read (s->ssl, plain + total, (int) sizeof plain - total)) > 0)
    total += n;
  ERR_clear_error ();
  if (total != RAW12_BYTES + 4)
    return fail (s, GX_ERR_PROTO, "image did not authenticate (%d bytes)", total);
  {
    const uint8_t *t = plain + RAW12_BYTES; /* CRC in the sensor's byte order */
    uint32_t want = (uint32_t) t[0] << 8 | t[1] | (uint32_t) t[2] << 24 | (uint32_t) t[3] << 16;

    if (crc32_mpeg2 (plain, RAW12_BYTES) != want)
      return fail (s, GX_ERR_PROTO, "image CRC mismatch");
  }
  /* 6 packed bytes hold 4 pixels of 12 bits. */
  for (int i = 0, o = 0; i < RAW12_BYTES; i += 6, o += 4)
    {
      const uint8_t *c = plain + i;

      px[o] = (uint16_t) ((c[0] & 0x0f) << 8 | c[1]);
      px[o + 1] = (uint16_t) (c[3] << 4 | c[0] >> 4);
      px[o + 2] = (uint16_t) ((c[5] & 0x0f) << 8 | c[2]);
      px[o + 3] = (uint16_t) (c[4] << 4 | c[5] >> 4);
    }
  OPENSSL_cleanse (plain, sizeof plain);
  return GX_OK;
}
