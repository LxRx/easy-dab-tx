// EDI output (ETSI TS 102 693, STI-D): the format ODR-AudioEnc sends and ODR-DabMux accepts.
// One AF packet per 24 ms frame; five of them carry one DAB+ superframe.
#pragma once
#include <Arduino.h>
#include "dabplus.h"

class EdiWriter {
 public:
  static const int OVERHEAD = 120;                          // headers, levels, version, padding and CRC

  // Writes one AF packet to out (len + OVERHEAD bytes of room). Returns its size.
  int packet(uint8_t *out, const uint8_t *data, int len, int16_t left, int16_t right, const char *version, uint32_t uptime) {
    uint8_t *p = out + 10;
    p = tag(p, "*ptr", 8);
    memcpy(p, "DSTI\0\0\0\0", 8); p += 8;
    p = tag(p, "dsti", 2);
    *p++ = dlfc_ / 250;                                     // no error status, no timestamp, no user data
    *p++ = dlfc_ % 250;
    dlfc_ = (dlfc_ + 1) % 5000;
    p = tag(p, "ss\0\1", 3 + len);
    *p++ = 0; *p++ = 0; *p++ = 0;                           // MSC audio stream, stream id 0
    memcpy(p, data, len); p += len;
    p = tag(p, "ODRa", 4);                                  // peak levels, shown in the mux statistics
    p = put16(p, left); p = put16(p, right);
    if (version) {
      int n = strlen(version);
      p = tag(p, "ODRv", n + 4);
      memcpy(p, version, n); p += n;
      p = put16(put16(p, uptime >> 16), uptime);
    }
    while ((p - out - 10) % 8) *p++ = 0;
    int payload = p - out - 10;
    out[0] = 'A'; out[1] = 'F';
    put16(put16(out + 2, payload >> 16), payload);
    put16(out + 6, seq_++);
    out[8] = 0x90;                                          // CRC present, version 1.0
    out[9] = 'T';
    p = put16(p, ~crc16(out, p - out, 0x1021, 0xFFFF));
    return p - out;
  }

 private:
  static uint8_t *put16(uint8_t *p, uint32_t v) { p[0] = v >> 8; p[1] = v; return p + 2; }
  static uint8_t *tag(uint8_t *p, const char *name, uint32_t bytes) {
    memcpy(p, name, 4);
    return put16(put16(p + 4, bytes * 8 >> 16), bytes * 8); // length in bits
  }
  uint16_t seq_ = 0, dlfc_ = 0;
};
