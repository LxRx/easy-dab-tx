/*
  bench.S3.zero.v4 - DAB+ encoder with EDI output through a WireGuard tunnel, for the Waveshare ESP32-S3-Zero

  HTTPS AAC stream -> decode -> resample to 48 kHz -> DAB+ AAC-LC -> superframes + RS -> EDI over TCP -> ODR-DabMux
    Core 0: Wi-Fi, TLS, AAC decoder, resampler, EDI      Core 1: DAB+ encoder, one frame per 20 ms
  New in v4:
    WireGuard tunnel to the Pi (vpn.h), so that the encoder can be anywhere on the internet.
    Set it up once: type k and give the key shown to the Pi, then type the v line below. Settings stay in flash.
    Inside the tunnel the Pi is 10.88.0.1, so the mux address becomes: e 10.88.0.1:9001
  S3-Zero only: codec in internal RAM (its PSRAM is too slow) and Wi-Fi starting at 11 dBm.
  The N16R8 has its own sketch, bench.S3.N16R8.v4.

  Arduino IDE settings
    Board: Waveshare ESP32-S3-Zero   PSRAM: Enabled   USB CDC On Boot: Enabled
    Partition Scheme: Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS)
  Library: arduino-libhelix. Wi-Fi credentials are in secrets.h.

  Serial Monitor 115200. Type a line:
    e 192.168.1.50:9001 = send to this mux     e off = stop sending
    b = 96/128 kbit/s (the mux must use the same), a = afterburner, m = codec memory int/PSRAM,
    d = test a 14 s stall, r = test a fresh connection
    k = show this board's public key     v off = no tunnel (restarts the board)
    v <Pi public key> <Pi internet name or address>:51820 <own tunnel address, 10.88.0.11> (restarts)
*/

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <atomic>
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mbedtls/platform.h"
#include "ping/ping_sock.h"
#include "freertos/stream_buffer.h"
#include "helix_log.h"                // top-level header: lets Arduino find the libhelix library
#include "libhelix-aac/aacdec.h"
#include "src/fdk/aacenc_lib.h"
#include "src/fdk/fdk_port.h"
#include "dabplus.h"
#include "edi.h"
#include "resampler.h"
#include "secrets.h"
#include "vpn.h"

static const char *STREAM_URL = "https://<your-station>/<stream>.mp3";   // put your own here; it must serve AAC (ADTS), whatever its name

static const int    OUT_RATE = 48000, FRAME = 960;
static const size_t FRAME_BYTES = FRAME * 4;
static const size_t AAC_RING = 320 * 1024;                  // compressed audio, about 20 s
static const size_t PCM_RING = OUT_RATE * 4;                // decoded audio, 1 s
static const int    START_MS = 500;                         // PCM needed before encoding starts
static const float  PREBUFFER_MS = 12000;                   // total audio buffered before the first frame
static const float  REFILL_MS = 6000;                       // after a dropout: stay silent until this is buffered
static const float  MAX_TARGET_MS = 16000;                  // longest delay to keep
static const float  SKIP_ABOVE_MS = 18000;                  // nearly full: skip audio down to MAX_TARGET_MS
static const uint32_t STALL_MS = 1000;                      // log network gaps longer than this
static const uint32_t FRESH_MS = 3000;                      // open a fresh connection after this gap ...
static const float    FRESH_BELOW_MS = 8000;                // ... but only when this little is buffered (connecting takes 3-5 s)
static const uint32_t GIVE_UP_MS = 20000;                   // or after this gap in any case
static const uint32_t EDI_STUCK_MS = 5000;                  // reconnect to the mux when it takes no data for this long

static StreamBufferHandle_t g_aac, g_pcm;
static Vpn g_vpn;

// ---------------------------------------------------------------- shared state
struct EncConfig { int kbps; int afterburner; bool psram; };
static volatile EncConfig g_cfg = {128, 1, false};     // codec in internal RAM: the 2 MB PSRAM is too slow for it
static volatile bool      g_reconfigure = true;

struct Stats {                                              // reset by the reporter
  uint32_t frames, encSum, encMax, late, lateMax, underruns, sf, badSf;
  uint32_t decFrames, decSum, decMax, rsOutFrames, rsSum, decErrors;
};
static Stats            g_st;
static portMUX_TYPE     g_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool    g_running;
static volatile int     g_inRate, g_inCh, g_connects;
static volatile float   g_ppm, g_bytesPerSec = 16000, g_targetMs;
static volatile size_t  g_codecInt, g_codecPsram;
static uint32_t         g_totalBad, g_totalUnder, g_totalSf;
static volatile bool     g_testStall;
static volatile bool     g_resettle;                        // choose a new buffer target
static volatile float    g_minMs = 1e9f;                    // lowest buffer level since the last report
static volatile uint32_t g_stalls, g_stallMax, g_dropouts, g_dropMs, g_skipped;
static volatile uint32_t g_pingOk, g_pingLost;              // router replies: is a stall the Wi-Fi or beyond it?

static volatile uint32_t g_overloads;                       // encoder fell too far behind real time
static volatile bool     g_testFresh;
static volatile uint32_t g_fresh, g_spliced;                // fresh connections, and how many continued exactly

static uint32_t us() { return (uint32_t)esp_timer_get_time(); }

static float bufferedMs() {
  return xStreamBufferBytesAvailable(g_aac) * 1000.0f / g_bytesPerSec +
         xStreamBufferBytesAvailable(g_pcm) * 1000.0f / (OUT_RATE * 4);
}

// ---------------------------------------------------------------- codec heap
void *fdk_port_calloc(size_t n, size_t size) {
  void *p = nullptr;
  if (!g_cfg.psram) p = heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (p) { g_codecInt += n * size; return p; }
  p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p) g_codecPsram += n * size;
  return p;
}
void fdk_port_free(void *p) { heap_caps_free(p); }

// ---------------------------------------------------------------- TLS heap
// The Arduino core keeps all TLS memory in internal RAM, which does not fit next to the
// audio codec. Large TLS buffers go to PSRAM; small, busy objects stay internal.
static void *tlsCalloc(size_t n, size_t size) {
  uint32_t first = n * size >= 1024 ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL;
  return heap_caps_calloc_prefer(n, size, 2, first | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
}

// ---------------------------------------------------------------- network (core 0)
static void startPing() {                                   // one ping per second to the router
  esp_ping_config_t c = ESP_PING_DEFAULT_CONFIG();
  IPAddress gw = WiFi.gatewayIP();
  IP_ADDR4(&c.target_addr, gw[0], gw[1], gw[2], gw[3]);
  c.count = ESP_PING_COUNT_INFINITE;
  esp_ping_callbacks_t cb = {};
  cb.on_ping_success = [](esp_ping_handle_t, void *) { g_pingOk = g_pingOk + 1; };
  cb.on_ping_timeout = [](esp_ping_handle_t, void *) { g_pingLost = g_pingLost + 1; };
  esp_ping_handle_t h;
  if (esp_ping_new_session(&c, &cb, &h) != ESP_OK || esp_ping_start(h) != ESP_OK) Serial.println("[net] router ping not available");
}

// A new connection starts with a few seconds of older audio. Finding the last bytes already received in it
// gives the exact place to continue, without a gap or a repeat.
static const size_t TAIL = 64, HOLD = 160 * 1024;
static const uint32_t SPLICE_MS = 1500;                     // how long to look for that place
static uint8_t g_tail[TAIL], *g_hold;
static size_t  g_tailLen;

static void pushAac(const uint8_t *p, size_t n) {
  xStreamBufferSend(g_aac, p, n, portMAX_DELAY);
  if (n >= TAIL) { memcpy(g_tail, p + n - TAIL, TAIL); g_tailLen = TAIL; return; }
  size_t keep = min(g_tailLen, TAIL - n);
  memmove(g_tail, g_tail + g_tailLen - keep, keep);
  memcpy(g_tail + keep, p, n);
  g_tailLen = keep + n;
}

// Reads one connection until it ends or a fresh one is needed.
static const char *readStream(esp_http_client_handle_t h, uint8_t *buf, size_t size, bool *gotData) {
  bool splicing = g_tailLen == TAIL;
  size_t held = 0;
  uint32_t start = 0, last = millis(), ok = g_pingOk, lost = g_pingLost;
  for (;;) {
    if (g_testStall) { g_testStall = false; delay(14000); }
    if (g_testFresh) { g_testFresh = false; return "test"; }
    int n = esp_http_client_read(h, (char *)buf, size);     // waits up to 1 s
    uint32_t gap = millis() - last;
    const bool timeout = n == -ESP_ERR_HTTP_EAGAIN;
    const bool fresh = timeout && (gap >= GIVE_UP_MS || (gap >= FRESH_MS && bufferedMs() < FRESH_BELOW_MS));
    if (gap >= STALL_MS && (!timeout || fresh)) {
      g_stalls = g_stalls + 1; g_stallMax = max((uint32_t)g_stallMax, gap);
      Serial.printf("[net] %lu s: stall %.1f s%s, buffer left %.0f ms, RSSI %d, router pings %u ok / %u lost\n",
                    millis() / 1000, gap / 1000.0f, fresh ? " and counting" : "", bufferedMs(), WiFi.RSSI(),
                    (unsigned)(g_pingOk - ok), (unsigned)(g_pingLost - lost));
    }
    if (fresh) return "stalled";
    if (!timeout && n <= 0) {
      if (held) pushAac(g_hold, held);
      return "ended";
    }
    if (n > 0) {
      *gotData = true;
      if (!splicing) pushAac(buf, n);
      else {
        if (!start) start = millis();
        size_t from = held > TAIL ? held - TAIL : 0;
        memcpy(g_hold + held, buf, n);
        held += n;
        uint8_t *at = (uint8_t *)memmem(g_hold + from, held - from, g_tail, TAIL);
        if (at) {
          size_t skip = at + TAIL - g_hold;
          g_spliced = g_spliced + 1;
          Serial.printf("[net] %lu s: continued exactly, %u repeated bytes skipped, buffer %.0f ms\n", millis() / 1000, (unsigned)skip, bufferedMs());
          if (held > skip) pushAac(g_hold + skip, held - skip);
          splicing = false; held = 0;
        }
      }
    }
    // Not found: the new connection starts later than the old one stopped.
    if (splicing && start && (millis() - start >= SPLICE_MS || held + size > HOLD)) {
      Serial.printf("[net] %lu s: some audio was missed, continuing with %u KB of new data\n", millis() / 1000, (unsigned)(held / 1024));
      pushAac(g_hold, held);
      splicing = false; held = 0;
    }
    if (n > 0) { last = millis(); ok = g_pingOk; lost = g_pingLost; }
  }
}

static void netTask(void *) {
  static uint8_t buf[2048];
  bool pinging = false;
  uint32_t wait = 0;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) { delay(200); continue; }
    if (!pinging) { pinging = true; startPing(); }
    esp_http_client_config_t c = {};
    c.url = STREAM_URL;
    c.crt_bundle_attach = esp_crt_bundle_attach;            // verifies the server certificate
    c.timeout_ms = 5000;
    c.buffer_size = 2048;
    bool gotData = false, fresh = false;
    uint32_t t = millis();
    esp_http_client_handle_t h = esp_http_client_init(&c);
    esp_err_t e = h ? esp_http_client_open(h, 0) : ESP_ERR_NO_MEM;
    if (e == ESP_OK) {
      esp_http_client_fetch_headers(h);
      int status = esp_http_client_get_status_code(h);
      Serial.printf("[net] %lu s: HTTP %d after %lu ms, internal RAM free %u KB\n", millis() / 1000, status, millis() - t,
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
      if (status == 200) {
        g_connects++;
        esp_http_client_set_timeout_ms(h, 1000);            // short, so that stalls are noticed early
        const char *why = readStream(h, buf, sizeof(buf), &gotData);
        Serial.printf("[net] %lu s: connection %s, opening a new one, buffer %.0f ms\n", millis() / 1000, why, bufferedMs());
        fresh = true;
        g_fresh = g_fresh + 1;
      }
    } else {
      Serial.printf("[net] %lu s: connect failed after %lu ms: %s\n", millis() / 1000, millis() - t, esp_err_to_name(e));
    }
    if (h) esp_http_client_cleanup(h);
    wait = fresh && gotData ? 0 : constrain(wait * 2, 500u, 8000u);   // at once after a good connection, then slower
    delay(wait);
  }
}

// ---------------------------------------------------------------- EDI output (core 0)
struct Slot { uint16_t len; int16_t left, right; uint8_t data[120 * 16]; };   // one superframe
static const uint32_t SLOTS = 40;                           // 4.8 s
static Slot *g_slots;
static std::atomic<uint32_t> g_head{0}, g_tailSlot{0};      // written by the encoder / by the EDI task
static TaskHandle_t g_ediTask;
static char g_muxHost[64];                                  // empty = no output; guarded by g_mux
static uint16_t g_muxPort;
static std::atomic<uint32_t> g_muxChange{0};
static volatile bool g_ediUp;
static volatile uint32_t g_ediSent, g_ediDropped, g_ediConnects, g_ediBytes, g_ediSendMax;

static void queueSuperframe(const uint8_t *sf, int len, int left, int right) {   // never waits
  if (!g_ediUp) return;
  uint32_t head = g_head.load();
  if (head - g_tailSlot.load() >= SLOTS || len > (int)sizeof(Slot::data)) { g_ediDropped = g_ediDropped + 1; return; }
  Slot &s = g_slots[head % SLOTS];
  s.len = len; s.left = min(left, 32767); s.right = min(right, 32767);
  memcpy(s.data, sf, len);
  g_head.store(head + 1);
  xTaskNotifyGive(g_ediTask);
}

static int connectMux(const char *host, uint16_t port) {    // returns a socket or -1
  char service[8];
  snprintf(service, sizeof(service), "%u", port);
  addrinfo hints = {}, *a = nullptr;
  hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, service, &hints, &a) || !a) return -1;
  int s = socket(AF_INET, SOCK_STREAM, 0);
  bool ok = false;
  if (s >= 0) {
    fcntl(s, F_SETFL, O_NONBLOCK);
    ok = connect(s, a->ai_addr, a->ai_addrlen) == 0;
    if (!ok && errno == EINPROGRESS) {
      fd_set w; FD_ZERO(&w); FD_SET(s, &w);
      timeval tv = {3, 0};
      int err = 1; socklen_t l = sizeof(err);
      ok = select(s + 1, nullptr, &w, nullptr, &tv) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &l) == 0 && !err;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  }
  freeaddrinfo(a);
  if (!ok && s >= 0) { close(s); s = -1; }
  return s;
}

static bool sendAll(int s, const uint8_t *p, int n) {
  uint32_t t = millis();
  while (n > 0) {
    int k = send(s, p, n, 0);
    if (k > 0) { p += k; n -= k; t = millis(); continue; }
    if (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOMEM) return false;
    if (millis() - t >= EDI_STUCK_MS) return false;
    delay(5);
  }
  return true;
}

static void ediTask(void *) {
  static EdiWriter edi;
  const size_t room = 120 * 16 + 5 * EdiWriter::OVERHEAD;
  uint8_t *out = (uint8_t *)heap_caps_malloc(room, MALLOC_CAP_SPIRAM);
  uint32_t nextVersion = 0;
  bool quiet = false;                                       // print only the first of several failures
  for (;;) {
    char host[sizeof(g_muxHost)];
    uint32_t change = g_muxChange.load();
    portENTER_CRITICAL(&g_mux); memcpy(host, g_muxHost, sizeof(host)); uint16_t port = g_muxPort; portEXIT_CRITICAL(&g_mux);
    const bool tunnel = g_vpn.covers(host);
    g_vpn.expectTraffic = tunnel;
    if (!host[0] || WiFi.status() != WL_CONNECTED || (tunnel && !g_vpn.up)) { delay(300); continue; }
    int s = connectMux(host, port);
    if (s < 0) {
      if (!quiet) Serial.printf("[edi] %lu s: no answer from %s:%u, trying again every 2 s\n", millis() / 1000, host, port);
      quiet = true;
      delay(2000);
      continue;
    }
    quiet = false;
    g_ediConnects = g_ediConnects + 1;
    g_tailSlot.store(g_head.load());                        // old audio would only overfill the mux buffer
    g_ediUp = true;
    Serial.printf("[edi] %lu s: connected to %s:%u\n", millis() / 1000, host, port);
    const char *why = nullptr;
    while (!why) {
      if (change != g_muxChange.load()) { why = "address changed"; break; }
      uint8_t dummy[16];
      int r = recv(s, dummy, sizeof(dummy), MSG_DONTWAIT);  // the mux sends nothing: 0 means it closed
      if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { why = "closed by the mux"; break; }
      uint32_t tail = g_tailSlot.load();
      if (tail == g_head.load()) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500)); continue; }
      const Slot &sf = g_slots[tail % SLOTS];
      const int part = sf.len / 5;
      int n = 0;
      for (int i = 0; i < 5; i++) {
        bool v = !i && millis() >= nextVersion;             // version tag every 10 s, as ODR-AudioEnc does
        if (v) nextVersion = millis() + 10000;
        n += edi.packet(out + n, sf.data + i * part, part, sf.left, sf.right, v ? "S3-Zero DAB+ v4" : nullptr, millis() / 1000);
      }
      uint32_t t = millis();
      if (!sendAll(s, out, n)) { why = "sending failed"; break; }
      t = millis() - t;
      if (t > g_ediSendMax) g_ediSendMax = t;
      g_ediBytes = g_ediBytes + n; g_ediSent = g_ediSent + 1;
      g_tailSlot.store(tail + 1);
    }
    g_ediUp = false;
    close(s);
    Serial.printf("[edi] %lu s: disconnected: %s\n", millis() / 1000, why);
    delay(200);
  }
}

static void setMux(const char *text, bool save) {           // "host:port" or "off"
  char host[sizeof(g_muxHost)] = "";
  unsigned port = 0;
  if (strcmp(text, "off") && (sscanf(text, "%63[^: ]:%u", host, &port) != 2 || !port || port > 65535)) {
    Serial.println("Type for example: e 192.168.1.50:9001   or: e off");
    return;
  }
  portENTER_CRITICAL(&g_mux); memcpy(g_muxHost, host, sizeof(host)); g_muxPort = port; portEXIT_CRITICAL(&g_mux);
  g_muxChange++;
  if (save) {
    Preferences p;
    p.begin("dab", false);
    if (p.getString("mux", "") != text) p.putString("mux", text);
    p.end();
  }
  if (host[0]) Serial.printf("[edi] output to %s:%u\n", host, port);
  else Serial.println("[edi] output off. To send, type: e <address>:<port>");
}

// ---------------------------------------------------------------- decode + resample (core 0)
static void decodeTask(void *) {
  static Resampler rs;
  static uint8_t in[4096];
  static int16_t pcm[2048 * 2], piece[Resampler::MAX_IN * 2], out[Resampler::MAX_IN * 3 * 2 + 16];
  HAACDecoder dec = AACInitDecoder();
  if (!dec) { Serial.println("[dec] out of memory"); vTaskDelete(NULL); }
  int have = 0, rate = 0;
  float smooth = 0;
  uint32_t lastCtl = 0;
  int settle = 0;                                           // seconds since start or the last dropout
  bool skipping = false;

  for (;;) {
    have += xStreamBufferReceive(g_aac, in + have, sizeof(in) - have, have < 2048 ? portMAX_DELAY : 0);
    int sync = AACFindSyncWord(in, have);
    if (sync < 0) { have = 0; continue; }
    if (sync) { memmove(in, in + sync, have - sync); have -= sync; }
    if (have < 7) continue;
    int len = ((in[3] & 3) << 11) | (in[4] << 3) | (in[5] >> 5);
    if (len < 8 || len > 2048) { memmove(in, in + 1, --have); continue; }
    if (have < len) continue;

    // Nearly full (for example after several reconnects): jump ahead instead of stalling the network.
    float level = bufferedMs();
    if (level > SKIP_ABOVE_MS) skipping = true;
    else if (level <= MAX_TARGET_MS) skipping = false;
    if (skipping) { memmove(in, in + len, have - len); have -= len; g_skipped = g_skipped + 1; g_resettle = true; continue; }

    uint8_t *p = in;
    int left = have;
    uint32_t t = us();
    int err = AACDecode(dec, &p, &left, pcm);
    uint32_t dt = us() - t;
    if (err) { p = in + len; left = have - len; }           // skip exactly the damaged frame
    memmove(in, p, left);
    have = left;
    if (err) {
      portENTER_CRITICAL(&g_mux); g_st.decErrors++; portEXIT_CRITICAL(&g_mux);
      continue;
    }

    AACFrameInfo fi;
    AACGetLastFrameInfo(dec, &fi);
    if (fi.nChans < 1 || fi.nChans > 2 || fi.sampRateOut < 16000) continue;
    const int frames = fi.outputSamps / fi.nChans;
    if (fi.sampRateOut != rate) {
      rate = fi.sampRateOut;
      rs.begin(rate, OUT_RATE);
      g_inRate = rate; g_inCh = fi.nChans;
    }
    g_bytesPerSec = g_bytesPerSec * 0.995f + 0.005f * len * (float)rate / frames;

    uint32_t rsUs = 0; int produced = 0;
    for (int i = 0; i < frames; i += Resampler::MAX_IN) {
      int n = min(frames - i, (int)Resampler::MAX_IN);
      const int16_t *src = pcm + i * fi.nChans;
      if (fi.nChans == 1) {
        for (int k = 0; k < n; k++) piece[2 * k] = piece[2 * k + 1] = src[k];
        src = piece;
      }
      t = us();
      int m = rs.process(src, n, out);
      rsUs += us() - t;
      produced += m;
      xStreamBufferSend(g_pcm, out, m * 4, portMAX_DELAY);
    }
    portENTER_CRITICAL(&g_mux);
    g_st.decFrames++; g_st.decSum += dt; g_st.decMax = max(g_st.decMax, dt);
    g_st.rsOutFrames += produced; g_st.rsSum += rsUs;
    portEXIT_CRITICAL(&g_mux);

    // Drift control: hold the total buffered time steady with tiny ratio changes.
    if (g_running && millis() - lastCtl >= 1000) {
      lastCtl = millis();
      float b = bufferedMs();
      if (g_resettle) { g_resettle = false; settle = 0; g_targetMs = 0; g_ppm = 0; rs.setPpm(0); }
      // Wait 5 s for bursts to arrive, average for 20 s, then hold whatever level that gave.
      if (settle < 25) {
        settle++;
        if (settle <= 5) smooth = b;
        else smooth += (b - smooth) / (settle - 4);
        if (settle == 25) g_targetMs = constrain(smooth, 1500.0f, MAX_TARGET_MS);
      } else {
        smooth += (b - smooth) * 0.05f;
        g_ppm = constrain((smooth - g_targetMs) * 0.5f, -500.0f, 500.0f);
        rs.setPpm(g_ppm);
      }
    }
  }
}

// ---------------------------------------------------------------- encoder (core 1)
static HANDLE_AACENCODER openEncoder() {
  HANDLE_AACENCODER h = nullptr;
  g_codecInt = g_codecPsram = 0;
  if (aacEncOpen(&h, 0x01, 2) != AACENC_OK) return nullptr;
  const struct { AACENC_PARAM id; UINT v; } p[] = {
    {AACENC_AOT, AOT_DABPLUS_AAC_LC}, {AACENC_SAMPLERATE, (UINT)OUT_RATE}, {AACENC_CHANNELMODE, MODE_2},
    {AACENC_CHANNELORDER, 1}, {AACENC_GRANULE_LENGTH, (UINT)FRAME}, {AACENC_TRANSMUX, TT_DABPLUS},
    {AACENC_BITRATE, (UINT)g_cfg.kbps * 1000}, {AACENC_AFTERBURNER, (UINT)g_cfg.afterburner}};
  for (auto &x : p)
    if (aacEncoder_SetParam(h, x.id, x.v) != AACENC_OK) { aacEncClose(&h); return nullptr; }
  if (aacEncEncode(h, NULL, NULL, NULL, NULL) != AACENC_OK) { aacEncClose(&h); return nullptr; }
  return h;
}

static void encodeTask(void *) {
  static int16_t pcm[FRAME * 2];
  static uint8_t outBuf[4096];
  HANDLE_AACENCODER h = nullptr;
  int s = 0;
  TickType_t wake = 0;
  int64_t due = 0;
  bool prebuffered = false, refill = false;
  uint32_t silent = 0;
  int peakL = 0, peakR = 0;

  for (;;) {
    if (g_reconfigure) {
      g_reconfigure = false;
      if (h) aacEncClose(&h);
      s = g_cfg.kbps / 8;
      h = openEncoder();
      if (!h) { Serial.println("[enc] could not open the encoder"); g_running = false; delay(2000); g_reconfigure = true; continue; }
      while (xStreamBufferBytesAvailable(g_pcm) < (size_t)START_MS * OUT_RATE / 1000 * 4) delay(20);
      while (!prebuffered) {                                // first start only; also stop if the ring is almost full
        prebuffered = bufferedMs() >= PREBUFFER_MS || xStreamBufferSpacesAvailable(g_aac) < AAC_RING / 10;
        delay(20);
      }
      portENTER_CRITICAL(&g_mux); g_st = {}; portEXIT_CRITICAL(&g_mux);
      g_running = true;
      wake = xTaskGetTickCount();
      due = esp_timer_get_time();
    }
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));              // real-time pace: one frame per 20 ms
    due += 20000;

    float level = bufferedMs();
    if (level < g_minMs) g_minMs = level;
    if (refill && level >= REFILL_MS && xStreamBufferBytesAvailable(g_pcm) >= (size_t)START_MS * OUT_RATE / 1000 * 4) {
      refill = false; g_resettle = true;
      g_dropMs = silent * 20; silent = 0;                   // loop() prints it: never wait for the UART here
    }
    size_t got = refill ? 0 : xStreamBufferReceive(g_pcm, pcm, FRAME_BYTES, 0);
    bool under = got < FRAME_BYTES;
    if (under) { if (!refill) g_dropouts = g_dropouts + 1; refill = true; silent++; }
    if (under) memset((uint8_t *)pcm + got, 0, FRAME_BYTES - got);

    for (int i = 0; i < FRAME; i++) { peakL = max(peakL, abs(pcm[2 * i])); peakR = max(peakR, abs(pcm[2 * i + 1])); }

    void *ip = pcm, *op = outBuf;
    INT iId = IN_AUDIO_DATA, iSz = FRAME_BYTES, iEl = 2, oId = OUT_BITSTREAM_DATA, oSz = sizeof(outBuf), oEl = 1;
    AACENC_BufDesc ib = {1, &ip, &iId, &iSz, &iEl}, ob = {1, &op, &oId, &oSz, &oEl};
    AACENC_InArgs ia = {};
    AACENC_OutArgs oa = {};
    ia.numInSamples = FRAME * 2;
    uint32_t t = us();
    AACENC_ERROR e = aacEncEncode(h, &ib, &ob, &ia, &oa);
    uint32_t dt = us() - t;

    bool sf = oa.numOutBytes > 0, ok = e == AACENC_OK;
    if (sf && ok) {
      ok = oa.numOutBytes == 110 * s && superframeOk(outBuf, 110 * s);
      rsEncode(outBuf, s);
      ok = ok && rsOk(outBuf, s);
      if (ok) queueSuperframe(outBuf, 120 * s, peakL, peakR);
      peakL = peakR = 0;
    }
    int64_t over = esp_timer_get_time() - (due + 20000);    // finished after the next frame was due?
    if (over > 200000) {                                    // cannot keep up: restart the pace, let loop() report
      g_overloads = g_overloads + 1;
      delay(20);
      wake = xTaskGetTickCount();
      due = esp_timer_get_time();
    }

    portENTER_CRITICAL(&g_mux);
    g_st.frames++; g_st.encSum += dt; g_st.encMax = max(g_st.encMax, dt);
    if (over > 0) { g_st.late++; g_st.lateMax = max(g_st.lateMax, (uint32_t)over); }
    g_st.underruns += under; g_st.sf += sf; g_st.badSf += !ok;
    g_totalUnder += under; g_totalSf += sf; g_totalBad += !ok;
    portEXIT_CRITICAL(&g_mux);
  }
}

// ---------------------------------------------------------------- report
static const int MAX_TASKS = 32;
static TaskStatus_t g_now[MAX_TASKS];
static struct { TaskHandle_t h; uint32_t t; } g_prev[MAX_TASKS];
static int g_prevN;
static uint32_t g_prevTotal;

static void report() {
  uint32_t total;
  int n = uxTaskGetSystemState(g_now, MAX_TASKS, &total);
  float span = total - g_prevTotal;
  float idle[2] = {0, 0};
  char list[400]; int len = 0; list[0] = 0;
  for (int i = 0; i < n; i++) {
    uint32_t before = 0;
    for (int k = 0; k < g_prevN; k++) if (g_prev[k].h == g_now[i].xHandle) before = g_prev[k].t;
    float pct = 100.0f * (g_now[i].ulRunTimeCounter - before) / span;
    if (!strncmp(g_now[i].pcTaskName, "IDLE", 4)) idle[g_now[i].xHandle == xTaskGetIdleTaskHandleForCore(1)] = pct;
    else if (pct >= 0.5f && len < (int)sizeof(list) - 40)
      len += snprintf(list + len, sizeof(list) - len, " %s %.1f", g_now[i].pcTaskName, pct);
  }
  for (int i = 0; i < n; i++) g_prev[i] = {g_now[i].xHandle, g_now[i].ulRunTimeCounter};
  g_prevN = n; g_prevTotal = total;

  portENTER_CRITICAL(&g_mux); Stats s = g_st; g_st = {}; portEXIT_CRITICAL(&g_mux);
  if (!g_running || !s.frames || !s.decFrames) {
    Serial.printf("[%lu s] waiting for audio, Wi-Fi %d, buffered %.0f ms\n", millis() / 1000, WiFi.status(), bufferedMs());
    return;
  }
  Serial.printf("\n[%lu s] %d kbit/s, afterburner %s, codec RAM int %u / PSRAM %u KB | input AAC %d Hz %d ch, RSSI %d, connects %d\n",
                millis() / 1000, g_cfg.kbps, g_cfg.afterburner ? "on" : "off", (unsigned)(g_codecInt / 1024),
                (unsigned)(g_codecPsram / 1024), g_inRate, g_inCh, WiFi.RSSI(), g_connects);
  Serial.printf("  CPU     core0 %.1f%%  core1 %.1f%%  |%s\n", 100 - idle[0], 100 - idle[1], list);
  Serial.printf("  encode  avg %.2f  max %.2f ms of 20 | late %u of %u, worst %.1f ms\n", s.encSum / 1000.0f / s.frames,
                s.encMax / 1000.0f, (unsigned)s.late, (unsigned)s.frames, s.lateMax / 1000.0f);
  Serial.printf("  decode  avg %.2f  max %.2f ms per frame, errors %u | resample %.2f ms per 20 ms\n",
                s.decSum / 1000.0f / s.decFrames, s.decMax / 1000.0f, (unsigned)s.decErrors,
                s.rsSum / 1000.0f * FRAME / max(1u, (unsigned)s.rsOutFrames));
  float low = g_minMs; g_minMs = 1e9f;
  Serial.printf("  buffer  %.0f ms, lowest %.0f (target %.0f, correction %.1f ppm), underruns %u\n", bufferedMs(), low, g_targetMs, g_ppm, (unsigned)s.underruns);
  Serial.printf("  network stalls %u, longest %.1f s | router pings %u ok / %u lost | new connections %u, continued exactly %u\n", (unsigned)g_stalls, g_stallMax / 1000.0f,
                (unsigned)g_pingOk, (unsigned)g_pingLost, (unsigned)g_fresh, (unsigned)g_spliced);
  static uint32_t ediBytes, ediAt;
  uint32_t b = g_ediBytes, now = millis(), sendMax = g_ediSendMax;
  g_ediSendMax = 0;
  Serial.printf("  EDI     %s, %.0f kbit/s, superframes sent %u, dropped %u, waiting %u | connects %u, longest send %u ms\n",
                g_ediUp ? "connected" : g_muxHost[0] ? "NOT connected" : "off", (b - ediBytes) * 8.0f / max(1u, (unsigned)(now - ediAt)),
                (unsigned)g_ediSent, (unsigned)g_ediDropped, (unsigned)(g_head.load() - g_tailSlot.load()), (unsigned)g_ediConnects, (unsigned)sendMax);
  ediBytes = b; ediAt = now;
  if (g_vpn.on) Serial.printf("  VPN     %s, last received %.1f s ago, key exchanges %u, address lookups after silence %u | network task stack free %u\n", g_vpn.up ? "up" : "DOWN",
                              g_vpn.sinceReceivedMs() / 1000.0f, (unsigned)g_vpn.sessions, (unsigned)g_vpn.renewals, (unsigned)uxTaskGetStackHighWaterMark(xTaskGetHandle("tiT")));
  Serial.printf("  RAM     internal free %u KB, lowest %u KB, largest block %u KB\n",
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
                (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
  Serial.printf("  total   superframes %u, bad %u, underruns %u, dropouts %u, skipped frames %u, encoder overloads %u\n", (unsigned)g_totalSf, (unsigned)g_totalBad,
                (unsigned)g_totalUnder, (unsigned)g_dropouts, (unsigned)g_skipped, (unsigned)g_overloads);
}

void setup() {
  Serial.setTxBufferSize(2048);                             // a whole report, so printing does not wait for USB
  Serial.begin(115200);
  for (int i = 0; i < 30 && !Serial; i++) delay(100);       // wait up to 3 s for the monitor
  delay(300);
  Serial.printf("\nDAB+ encoder v4.0 (S3-Zero) | %s rev %d | %u MHz | PSRAM %u KB\n", ESP.getChipModel(),
                ESP.getChipRevision(), (unsigned)ESP.getCpuFreqMHz(), (unsigned)(ESP.getPsramSize() / 1024));
  if (!ESP.getPsramSize()) { Serial.println("PSRAM not found: check Tools > PSRAM."); for (;;) delay(1000); }
  rsInit();
  if (mbedtls_platform_set_calloc_free(tlsCalloc, heap_caps_free)) Serial.println("Could not move TLS memory.");
  g_aac = xStreamBufferCreateWithCaps(AAC_RING, 1, MALLOC_CAP_SPIRAM);
  g_pcm = xStreamBufferCreateWithCaps(PCM_RING, 1, MALLOC_CAP_SPIRAM);
  g_hold = (uint8_t *)heap_caps_malloc(HOLD, MALLOC_CAP_SPIRAM);
  g_slots = (Slot *)heap_caps_malloc(SLOTS * sizeof(Slot), MALLOC_CAP_SPIRAM);
  {
    Preferences p;
    p.begin("dab", false);
    setMux(p.getString("mux", "off").c_str(), false);
    p.end();
  }

  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t i) {
    Serial.printf("[net] %lu s: Wi-Fi disconnected, reason %d\n", millis() / 1000, i.wifi_sta_disconnected.reason);
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  // This board can fail to log in at full power: start at 11 dBm.
  static const struct { wifi_power_t p; float dBm; } steps[] = {
    {WIFI_POWER_11dBm, 11}, {WIFI_POWER_8_5dBm, 8.5f}, {WIFI_POWER_5dBm, 5}, {WIFI_POWER_15dBm, 15}, {WIFI_POWER_19_5dBm, 19.5f}};
  for (int k = 0; k < 5; k++) {
    auto &x = steps[k];
    WiFi.setTxPower(x.p);
    Serial.printf("Wi-Fi transmit power %.1f dBm\n", x.dBm);
    for (int i = 0; i < 24 && WiFi.status() != WL_CONNECTED; i++) delay(250);
    if (WiFi.status() == WL_CONNECTED) break;
  }
  Serial.printf("Wi-Fi %s, RSSI %d dBm\n", WiFi.status() == WL_CONNECTED ? "connected" : "NOT connected (still trying)", WiFi.RSSI());

  g_vpn.begin();
  bool ok = g_aac && g_pcm && g_hold && g_slots;
  ok = ok && xTaskCreatePinnedToCoreWithCaps(ediTask, "edi", 5 * 1024, NULL, 6, &g_ediTask, 0, MALLOC_CAP_SPIRAM) == pdPASS;
  ok = ok && xTaskCreatePinnedToCore(encodeTask, "encode", 18 * 1024, NULL, 10, NULL, 1) == pdPASS;
  ok = ok && xTaskCreatePinnedToCore(decodeTask, "decode", 6 * 1024, NULL, 5, NULL, 0) == pdPASS;
  // Below the decoder: a TLS handshake computes for seconds and must not starve it.
  ok = ok && xTaskCreatePinnedToCore(netTask, "net", 8 * 1024, NULL, 4, NULL, 0) == pdPASS;
  if (!ok) Serial.println("Out of memory while starting.");
  Serial.println("Keys: e <address>:<port> = mux, e off, b = bitrate, a = afterburner, m = codec memory, d = 14 s stall, r = fresh connection, k = VPN key, v = VPN");
}

void loop() {
  static uint32_t last = millis();
  static char line[200];
  static int len = 0;
  static uint32_t typed = 0;
  while (Serial.available()) {
    int c = Serial.read();
    typed = millis();
    if (len || c == 'e' || c == 'v') {                      // the address and VPN commands: collect the whole line
      if (c == '\n' || c == '\r') typed = millis() - 1000;
      else if (len < (int)sizeof(line) - 1) line[len++] = c;
      if (c == '\n' || c == '\r') break;
      continue;
    }
    if (c == 'k') { Serial.printf("[vpn] this board's public key: %s\n", g_vpn.publicKey); continue; }
    else if (c == 'b') g_cfg.kbps = g_cfg.kbps == 128 ? 96 : 128;
    else if (c == 'a') g_cfg.afterburner = !g_cfg.afterburner;
    else if (c == 'm') g_cfg.psram = !g_cfg.psram;
    else if (c == 'd') { g_testStall = true; Serial.println("[test] stopping the network reader for 14 s"); continue; }
    else if (c == 'r') { g_testFresh = true; Serial.println("[test] opening a fresh connection"); continue; }
    else continue;
    g_reconfigure = true;
  }
  if (len && millis() - typed >= 500) {                     // also works with "No line ending"
    line[len] = 0; len = 0;
    char *p = line + 1;
    while (*p == ' ') p++;
    for (char *q = p + strlen(p); q > p && q[-1] == ' ';) *--q = 0;
    if (line[0] == 'e') setMux(p, true);
    else if (g_vpn.configure(p)) { Serial.println("[vpn] saved, restarting"); delay(300); ESP.restart(); }
  }
  if (g_dropMs) {
    Serial.printf("[audio] %lu s: dropout over, %.2f s of silence\n", millis() / 1000, g_dropMs / 1000.0f);
    g_dropMs = 0;
  }
  if (millis() - last >= 10000) { last = millis(); report(); }
  delay(20);
}
