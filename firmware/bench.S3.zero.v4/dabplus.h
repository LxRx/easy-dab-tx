// DAB+ superframe checks and Reed-Solomon coding (unchanged from bench.S3.v1)
#pragma once
#include <Arduino.h>

static const int AUS = 6;                        // access units per superframe at 48 kHz AAC-LC

static uint16_t crc16(const uint8_t *p, int len, uint16_t poly, uint16_t crc) {
  while (len--) {
    crc ^= (uint16_t)(*p++) << 8;
    for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (crc << 1) ^ poly : crc << 1;
  }
  return crc;
}

// Verifies header, Fire code, AU table and every AU CRC of one superframe.
static bool superframeOk(const uint8_t *sf, int len) {
  if (((sf[0] << 8) | sf[1]) != crc16(sf + 2, 9, 0x782F, 0)) return false;
  if ((sf[2] & 0x78) != 0x50) return false;      // 48 kHz DAC, no SBR, stereo, no PS
  int start[AUS + 1];
  start[0] = 11;
  for (int i = 1; i < AUS; i++) {
    int bit = 24 + (i - 1) * 12, by = bit >> 3;
    start[i] = (bit & 7) ? ((sf[by] & 0x0F) << 8) | sf[by + 1]
                         : (sf[by] << 4) | (sf[by + 1] >> 4);
  }
  start[AUS] = len;
  for (int i = 0; i < AUS; i++) {
    int n = start[i + 1] - start[i];
    if (n < 3 || start[i + 1] > len) return false;
    const uint8_t *au = sf + start[i];
    uint16_t want = (au[n - 2] << 8) | au[n - 1];
    if ((uint16_t)~crc16(au, n - 2, 0x1021, 0xFFFF) != want) return false;
  }
  return true;
}

// Reed-Solomon RS(120,110), GF(256) polynomial 0x11D, interleaved per subchannel column.
static uint8_t g_exp[512], g_log[256], g_gen[11];

static uint8_t gmul(uint8_t a, uint8_t b) { return a && b ? g_exp[g_log[a] + g_log[b]] : 0; }

static void rsInit() {
  int x = 1;
  for (int i = 0; i < 255; i++) {
    g_exp[i] = g_exp[i + 255] = x; g_log[x] = i;
    x <<= 1; if (x & 0x100) x ^= 0x11D;
  }
  memset(g_gen, 0, sizeof(g_gen));
  g_gen[0] = 1;                                  // highest power first
  for (int i = 0; i < 10; i++)
    for (int j = i + 1; j > 0; j--) g_gen[j] ^= gmul(g_gen[j - 1], g_exp[i]);
}

static void rsEncode(uint8_t *sf, int s) {       // sf holds 110*s data bytes, room for 120*s
  for (int c = 0; c < s; c++) {
    uint8_t par[10] = {0};
    for (int i = 0; i < 110; i++) {
      uint8_t fb = sf[i * s + c] ^ par[0];
      for (int j = 0; j < 9; j++) par[j] = par[j + 1] ^ gmul(fb, g_gen[j + 1]);
      par[9] = gmul(fb, g_gen[10]);
    }
    for (int j = 0; j < 10; j++) sf[(110 + j) * s + c] = par[j];
  }
}

static bool rsOk(const uint8_t *sf, int s) {     // all ten syndromes must be zero
  for (int c = 0; c < s; c++)
    for (int r = 0; r < 10; r++) {
      uint8_t acc = 0;
      for (int i = 0; i < 120; i++) acc = gmul(acc, g_exp[r]) ^ sf[i * s + c];
      if (acc) return false;
    }
  return true;
}
