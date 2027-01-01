/*
  vpn.h - WireGuard client: an encrypted tunnel from this board to the Pi
  Protocol code: src/wireguard, from github.com/droscy/esp_wireguard 0.4.9 (BSD licence). Local changes there:
  the tunnel uses the board's default network (Wi-Fi now, Ethernet later).
  The private key is made on the board, stays in its flash and is never printed.
*/
#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <time.h>
#include "lwip/tcpip.h"
#include "lwip/netdb.h"
#include "lwip/netif.h"
extern "C" {
#include "src/wireguard/wireguardif.h"
#include "src/wireguard/wireguard.h"
#include "src/wireguard/wireguard-platform.h"
#include "src/wireguard/crypto.h"
}

class Vpn {
 public:
  bool on = false;                                          // configured
  volatile bool up = false;                                 // a session key has been agreed
  volatile uint32_t sessions = 0, renewals = 0;
  volatile bool expectTraffic = false;                      // the mux is reached through the tunnel

  // Call after the network has started: the random generator is only good with the radio running.
  void begin() {
    wireguard_platform_init();
    Preferences p;
    p.begin("dab", false);
    uint8_t key[32], pub[32];
    if (p.getBytesLength("wgkey") != 32 || p.getBytes("wgkey", key, 32) != 32) {
      wireguard_random_bytes(key, 32);
      key[0] &= 248; key[31] = (key[31] & 127) | 64;
      p.putBytes("wgkey", key, 32);
    }
    static const uint8_t base[32] = {9};
    wireguard_x25519(pub, key, base);
    size_t n = sizeof(priv_);     wireguard_base64_encode(key, 32, priv_, &n);
    n = sizeof(publicKey);        wireguard_base64_encode(pub, 32, publicKey, &n);
    memset(key, 0, sizeof(key));
    String s = p.getString("wgconf", "");
    p.end();
    on = parse(s.c_str());
    Serial.printf("[vpn] this board's public key: %s\n", publicKey);
    if (!on) { Serial.println("[vpn] off"); return; }
    Serial.printf("[vpn] own address %s, Pi at %s:%u\n", own_, host_, port_);
    configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
    xTaskCreatePinnedToCoreWithCaps([](void *v) { ((Vpn *)v)->task(); }, "vpn", 4 * 1024, this, 3, NULL, 0, MALLOC_CAP_SPIRAM);
  }

  // "<Pi public key> <host>:<port> <own address>" or "off"; saved, used after a restart
  bool configure(const char *text) {
    const bool off = !strcmp(text, "off");
    if (!off && !parse(text)) {
      Serial.println("Type for example: v <Pi public key> dab.example.net:51820 10.88.0.11   or: v off");
      return false;
    }
    Preferences p;
    p.begin("dab", false);
    p.putString("wgconf", off ? "" : text);
    p.end();
    return true;
  }

  // Is this address inside the tunnel's network (same first three numbers)?
  bool covers(const char *host) const {
    const char *dot = on ? strrchr(own_, '.') : nullptr;
    return dot && !strncmp(host, own_, dot - own_ + 1);
  }

  uint32_t sinceReceivedMs() {
    LOCK_TCPIP_CORE();
    uint32_t t = added_ ? wireguard_sys_now() - peer()->last_rx : 0;
    UNLOCK_TCPIP_CORE();
    return t;
  }

  char publicKey[48];

 private:
  char priv_[48], pi_[48], host_[64], own_[16];
  uint16_t port_;
  struct netif nif_ = {};
  bool added_ = false;
  uint8_t index_ = WIREGUARDIF_INVALID_INDEX;

  wireguard_peer *peer() { return &((wireguard_device *)nif_.state)->peers[0]; }

  bool parse(const char *s) {
    unsigned port = 0;
    uint8_t k[33]; size_t n = sizeof(k);
    ip4_addr_t a;
    return sscanf(s, "%47s %63[^: ]:%u %15s", pi_, host_, &port, own_) == 4 && port && port < 65536 && (port_ = port) &&
           wireguard_base64_decode(pi_, k, &n) && n == 32 && ip4addr_aton(own_, &a);
  }

  bool resolve(ip_addr_t *ip) {
    addrinfo hints = {}, *a = nullptr;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host_, nullptr, &hints, &a) || !a) return false;
    *ip = {};
    ip_addr_set_ip4_u32(ip, ((sockaddr_in *)a->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(a);
    return true;
  }

  const char *start(const ip_addr_t &pi) {                  // with the lwIP lock held
    ip4_addr_t own, mask, none = {};
    ip4addr_aton(own_, &own);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    wireguardif_init_data d = {};
    d.private_key = priv_;
    if (!netif_add(&nif_, &own, &mask, &none, &d, wireguardif_init, ip_input)) return "could not add the interface";
    added_ = true;
    netif_set_up(&nif_);
    wireguardif_peer q;
    wireguardif_peer_init(&q);
    q.public_key = pi_;
    ip4_addr_t gw = own;                                    // the Pi is .1 and the only address accepted
    ((uint8_t *)&gw.addr)[3] = 1;
    ip_addr_set_ip4_u32(&q.allowed_ip, gw.addr);
    IP_ADDR4(&q.allowed_mask, 255, 255, 255, 255);
    q.endpoint_ip = pi; q.endport_port = port_;
    q.keep_alive = 25;                                      // keeps the router's NAT entry open
    if (wireguardif_add_peer(&nif_, &q, &index_) != ERR_OK) return "the Pi's key was not accepted";
    return wireguardif_connect(&nif_, index_) == ERR_OK ? nullptr : "connect failed";
  }

  void task() {
    // WireGuard accepts a handshake only when its time is later than the last one, so a real clock comes first.
    while (!netif_default || time(nullptr) < 1767225600) delay(200);
    Serial.printf("[vpn] %lu s: clock set\n", millis() / 1000);
    ip_addr_t pi = {};
    while (!resolve(&pi)) { Serial.printf("[vpn] %lu s: cannot find %s\n", millis() / 1000, host_); delay(5000); }
    LOCK_TCPIP_CORE();
    const char *e = start(pi);
    UNLOCK_TCPIP_CORE();
    if (e) { Serial.printf("[vpn] %s\n", e); vTaskDelete(NULL); }
    uint32_t last = 0, renewed = millis();
    for (;;) {
      delay(250);
      LOCK_TCPIP_CORE();
      bool ok = wireguardif_peer_is_up(&nif_, index_, nullptr, nullptr) == ERR_OK;
      uint32_t now = wireguard_sys_now(), session = peer()->latest_handshake_millis, rx = peer()->last_rx;
      UNLOCK_TCPIP_CORE();
      if (session != last) { last = session; sessions = sessions + 1; }
      if (ok != up) Serial.printf("[vpn] %lu s: tunnel %s\n", millis() / 1000, ok ? "up" : "down");
      up = ok;
      // Nothing heard: look up the Pi's address again, it may have changed.
      const uint32_t limit = expectTraffic ? 20000 : 200000;
      if (now - rx >= limit && millis() - renewed >= limit) {
        renewed = millis();
        if (!resolve(&pi)) continue;
        renewals = renewals + 1;
        Serial.printf("[vpn] %lu s: no answer, trying %s\n", millis() / 1000, ipaddr_ntoa(&pi));
        LOCK_TCPIP_CORE();
        wireguardif_disconnect(&nif_, index_);
        wireguardif_update_endpoint(&nif_, index_, &pi, port_);
        wireguardif_connect(&nif_, index_);
        UNLOCK_TCPIP_CORE();
      }
    }
  }
};
