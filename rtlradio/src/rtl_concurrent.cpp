// SPDX-License-Identifier: GPL-2.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <timeapi.h>

#include "rtl_concurrent.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#include "coex_plan.h"
#include "rtl_station.h"
#include "wifi_sta.h"

namespace rtlsta {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t now_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

std::string format(const char *fmt, ...) {
  char b[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  return b;
}

std::string mac_str(const uint8_t *m) {
  return format("%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* An address in one atomic word, for the receive thread. */
class SharedMac {
public:
  void set(const uint8_t *m) {
    uint64_t v = 1ull << 63;
    for (int i = 0; i < 6; i++) v |= static_cast<uint64_t>(m[i]) << (8 * i);
    _v.store(v, std::memory_order_release);
  }
  void clear() { _v.store(0, std::memory_order_release); }
  bool is_set() const { return _v.load(std::memory_order_acquire) != 0; }
  bool equals(const uint8_t *m) const {
    const uint64_t v = _v.load(std::memory_order_acquire);
    if (!v) return false;
    for (int i = 0; i < 6; i++)
      if (static_cast<uint8_t>(v >> (8 * i)) != m[i]) return false;
    return true;
  }

private:
  std::atomic<uint64_t> _v{0};
};

/* The AWDL BSSID every AWDL frame carries in address 3. */
constexpr uint8_t kAwdlBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

/* Entries for the router while AirDrop moves no data: Wi-Fi keeps 12 of the
 * 16, as on the MT7902 (mtradio's kNoPeerAway). */
/* The longest a service scan waits for the station's join (start_scan). */
constexpr auto kScanHoldMax = std::chrono::seconds(20);
constexpr uint8_t kIdleAway[16] = {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};

/* Our AWDL schedule's clock, from the sync TLV (4) of the frames awdld sends:
 * the AW counter and period. Entry k of the 16-entry channel sequence spans
 * AWs 4k..4k+3. A frame leaves at or after the start of its AW, never before,
 * so the earliest estimate of when AW 0 began is kept; a counter jump (awdld
 * adopting a peer's) starts over. As mtradio's AwClock. */
struct AwClock {
  bool valid = false;
  double aw_us = 16 * 1024.0;
  double base_us = 0;
  uint64_t last_note_us = 0;

  void note(uint64_t t, unsigned counter, unsigned period_tu) {
    if (period_tu < 8 || period_tu > 64) return;
    aw_us = period_tu * 1024.0;
    const double candidate = static_cast<double>(t) - counter * aw_us;
    if (!valid || candidate < base_us || candidate - base_us > 1.5 * aw_us || t - last_note_us > 5000000)
      base_us = candidate;
    valid = true;
    last_note_us = t;
  }
  unsigned entry(uint64_t t) const {
    const double aws = (static_cast<double>(t) - (valid ? base_us : 0.0)) / aw_us;
    const int64_t aw = static_cast<int64_t>(aws >= 0 ? aws : aws - 1);
    return static_cast<unsigned>(((aw / 4) % 16 + 16) % 16);
  }
};

/* The AW counter and period in an AWDL action frame's sync TLV (4). */
bool frame_sync(const uint8_t *f, size_t len, unsigned &counter, unsigned &period_tu) {
  if (len < 40 || f[0] != 0xd0 || f[24] != 0x7f) return false;
  for (size_t i = 40; i + 3 <= len;) {
    const size_t n = size_t(f[i + 1]) | size_t(f[i + 2]) << 8;
    if (i + 3 + n > len) return false;
    const uint8_t *v = f + i + 3;
    if (f[i] == 4 && n >= 31) {
      period_tu = static_cast<unsigned>(v[5] | v[6] << 8);
      counter = static_cast<unsigned>(v[29] | v[30] << 8);
      return true;
    }
    i += 3 + n;
  }
  return false;
}

/* A network's security from its beacon (mtradio's bss_security). */
std::string bss_security(const uint8_t *ies, size_t len, uint16_t capability) {
  bool psk = false, sae = false, dot1x = false, rsn = false, owe = false;
  for (size_t i = 0; i + 2 <= len;) {
    const uint8_t id = ies[i], n = ies[i + 1];
    if (i + 2 + n > len) break;
    if (id == 48 && n >= 8) {
      rsn = true;
      const uint8_t *r = ies + i + 2;
      size_t o = 2 + 4;
      const unsigned pc = r[o] | r[o + 1] << 8;
      o += 2 + 4u * pc;
      if (o + 2 <= n) {
        const unsigned ac = r[o] | r[o + 1] << 8;
        o += 2;
        for (unsigned k = 0; k < ac && o + 4 <= n; k++, o += 4) {
          if (r[o] != 0x00 || r[o + 1] != 0x0f || r[o + 2] != 0xac) continue;
          if (r[o + 3] == 2 || r[o + 3] == 6) psk = true;
          else if (r[o + 3] == 8) sae = true;
          else if (r[o + 3] == 18) owe = true;
          else if (r[o + 3] == 1 || r[o + 3] == 5) dot1x = true;
        }
      }
    }
    i += 2 + n;
  }
  if (rsn) {
    if (psk && sae) return "wpa2/3-psk";
    if (sae) return "wpa3-sae";
    if (psk) return "wpa2-psk";
    if (owe) return "owe";
    if (dot1x) return "802.1x";
    return "rsn";
  }
  return (capability & 0x10) ? "wep" : "open";
}

struct BssSeen {
  std::string ssid, security;
  uint8_t channel = 0;
  int8_t dbm = -127;
  Clock::time_point seen{};
};

/* The 5 GHz channels a scan visits (the station joins 5 GHz only). */
std::vector<uint8_t> scan_channels() {
  std::vector<uint8_t> c;
  for (uint8_t ch = 36; ch <= 64; ch += 4) c.push_back(ch);
  for (uint8_t ch = 100; ch <= 144; ch += 4) c.push_back(ch);
  for (uint8_t ch = 149; ch <= 165; ch += 4) c.push_back(ch);
  return c;
}

bool is_radar(uint8_t ch) { return ch >= 52 && ch <= 144; }

} // namespace

struct Concurrent::Impl {
  Impl(Card &c, uint8_t ch, uint8_t w, Say s) : card(c), awdl_ch(ch), awdl_w(w), say(std::move(s)) {
    at_ch = ch;
    at_w = w;
  }

  Card &card;
  const uint8_t awdl_ch, awdl_w;
  Say say;

  /* ---- Threads and the worker's inbox ---- */
  enum class Kind { Rx, Ethernet, Scan, Rejoin };
  struct Event {
    Kind kind;
    std::vector<uint8_t> data;
    int8_t dbm = 0;
    uint8_t channel = 0;
  };
  std::thread worker, tap_reader;
  std::atomic<bool> stopping{false}, started{false};
  std::mutex ev_mu;
  std::condition_variable ev_cv;
  std::deque<Event> events;
  static constexpr size_t kMaxEvents = 4096;

  void push(Event &&e) {
    {
      std::lock_guard<std::mutex> lk(ev_mu);
      if (events.size() >= kMaxEvents) return;
      events.push_back(std::move(e));
    }
    ev_cv.notify_one();
  }

  /* ---- The station: the worker's alone, once started ---- */
  std::unique_ptr<RtlStation> dev;
  std::unique_ptr<WifiStation> sta;
  WifiStation::State published = WifiStation::State::Idle;
  Clock::time_point running_since{};
  /* A scan the service asked for while the station joins (or has just
   * joined): it would take the card off the AP's channel for seconds and lose
   * the join's frames, so it waits (at most kScanHoldMax). */
  bool scan_held = false;
  std::vector<uint8_t> scan_held_ssid;
  Clock::time_point scan_held_at{};
  /* What the receive thread checks a frame against. */
  SharedMac ap, own;
  uint8_t probe_addr[6] = {};

  /* ---- The air: where the card is, and awdld's frames in flight ---- */
  std::mutex air_mu;
  std::condition_variable air_cv;
  uint8_t at_ch, at_w;
  bool moving = false;
  unsigned awdl_sending = 0;
  std::atomic<uint8_t> rx_channel{0};
  std::atomic<uint8_t> router_ch{0}; /* the AP's channel once the station started */

  /* ---- AWDL's clock and our plan, shared with the pipe thread ---- */
  std::mutex plan_mu;
  AwClock aw;
  uint8_t away[16] = {};
  uint8_t plan_ch = 0; /* the router's channel while time-sharing, 0 otherwise */
  std::atomic<uint64_t> last_awdl_data_us{0};
  awdl_plan::InfraMeter meter;

  /* ---- Moves ---- */
  bool ps_asked = false;
  Clock::time_point ps_at{};
  uint64_t moves = 0, move_us = 0, move_us_max = 0, moves_failed = 0;
  uint64_t here_us = 0, here_total_us = 0, here_last_us = 0;
  uint64_t awdl_dropped = 0, awdl_waited = 0; /* under air_mu */

  /* ---- Scans ---- */
  struct Scan {
    bool active = false, ps_done = false, rested = false;
    std::vector<uint8_t> channels, ssid;
    size_t next = 0;
    Clock::time_point until{}, started{};
  } scan;
  std::mutex bss_mu;
  std::map<std::string, BssSeen> bss;
  uint16_t probe_seq = 0;

  /* ================================================================ */

  bool joining() const {
    if (!sta) return false;
    const auto st = sta->state();
    return st == WifiStation::State::Listening || st == WifiStation::State::Authenticating ||
           st == WifiStation::State::Associating || st == WifiStation::State::Handshake;
  }
  bool running() const { return sta && sta->state() == WifiStation::State::Running; }
  bool station_on_air() const { return sta && dev && dev->joined(); }

  void start_station(const std::string &path) {
    StaConfig cfg;
    std::string err;
    const bool loaded = cfg.load(path, err);
    DeleteFileA(path.c_str()); /* it holds the Wi-Fi password: gone once read */
    if (!loaded) {
      say("station config: " + err);
      say("event: wifi failed");
      return;
    }
    if (cfg.channel <= 14) {
      say(format("station: \"%s\" is on 2.4 GHz (channel %u); the RTL8822CE joins only 5 GHz networks beside AirDrop",
                 cfg.ssid.c_str(), cfg.channel));
      say("event: wifi failed");
      return;
    }
    /* The AP's receive Block Ack sessions are taken whatever sta.conf's ba
     * says (that line is the Intel data-plane option): the MAC answers the
     * A-MPDUs, RtlStation's replay window takes the retries and its reorder
     * (rtl_rx_ba.h) puts them back in order. Without them the AP sent one
     * frame per channel access. No TX aggregation: RtlStation is not
     * sta_tx_agg_capable. */
    cfg.block_ack = true;
    cfg.he = false;
    /* 20 MHz frames only: devourer tunes a wide block above the primary, not
     * 802.11's block around it (rtl_card.h), so the AP's 40/80 MHz frames
     * would not decode. WifiStation then advertises neither HT 40 nor VHT. */
    cfg.max_width = 20;
    const auto log = [this](const std::string &l) { say(l); };
    dev = std::make_unique<RtlStation>(card, log);
    sta = std::make_unique<WifiStation>(*dev, log);
    if (!sta->start(cfg, err)) {
      say("station: " + err);
      say("event: wifi failed");
      sta.reset();
      dev.reset();
      return;
    }
    ap.set(dev->ap());
    own.set(dev->addr());
    std::memcpy(probe_addr, dev->addr(), 6);
    router_ch = cfg.channel;
    say(format("station: joining \"%s\" on channel %u at up to %u MHz, AWDL on %u%s", cfg.ssid.c_str(), cfg.channel,
               cfg.max_width, awdl_ch,
               cfg.channel == awdl_ch ? " (one channel for both)" : " (the card moves between the two)"));
    WifiStation *s = sta.get();
    tap_reader = std::thread([this, s] {
      std::vector<uint8_t> eth;
      while (!stopping) {
        if (!s->tap().read(eth, 200)) {
          Sleep(20);
          continue;
        }
        if (!eth.empty()) push({Kind::Ethernet, eth});
      }
    });
  }

  /* ---- The receive thread ---- */

  bool on_rx(const uint8_t *f, size_t len, int8_t dbm) {
    if (!started || stopping || len < 24) return false;
    const uint8_t ch = rx_channel.load(std::memory_order_relaxed);
    const uint8_t fc = f[0];
    const bool beacon = len >= 36 && ((fc & 0xfc) == 0x80 || (fc & 0xfc) == 0x50);
    if (beacon) note_bss(f, len, dbm, ch);
    if ((fc & 0x0c) == 0x08 && std::memcmp(f + 16, kAwdlBssid, 6) == 0) last_awdl_data_us = now_us();
    if (!ap.is_set() || (fc & 0x0c) == 0x04) return false;
    const uint8_t *a1 = f + 4, *a2 = f + 10, *a3 = f + 16;
    const bool from_ap = ap.equals(a2);
    const bool bss_group = (a1[0] & 1) && ap.equals(a3);
    if (!from_ap && !bss_group) return false;
    /* The AP's unicast to its other clients: not ours, not awdld's. */
    if (!(a1[0] & 1) && !own.equals(a1)) return true;
    push({Kind::Rx, std::vector<uint8_t>(f, f + len), dbm, ch});
    return true;
  }

  void note_bss(const uint8_t *f, size_t len, int8_t dbm, uint8_t ch) {
    const uint8_t *ies = f + 36;
    const size_t n = len - 36;
    BssSeen b;
    b.channel = ch;
    b.dbm = dbm;
    b.seen = Clock::now();
    for (size_t i = 0; i + 2 <= n;) {
      const uint8_t id = ies[i], l = ies[i + 1];
      if (i + 2 + l > n) break;
      if (id == 0 && l <= 32) b.ssid.assign(reinterpret_cast<const char *>(ies + i + 2), l);
      else if ((id == 3 || id == 61) && l >= 1 && ies[i + 2]) b.channel = ies[i + 2];
      i += 2 + l;
    }
    b.security = bss_security(ies, n, static_cast<uint16_t>(f[34] | f[35] << 8));
    const std::string key = mac_str(f + 16);
    std::lock_guard<std::mutex> lk(bss_mu);
    if (bss.size() >= 256 && !bss.count(key)) return;
    BssSeen &old = bss[key];
    if (b.ssid.empty()) b.ssid = old.ssid; /* a hidden network's beacon after its probe response */
    old = std::move(b);
  }

  /* ---- The pipe thread ---- */

  bool before_awdl_tx(std::vector<uint8_t> &m) {
    if (!started || stopping || m.size() < 4) return true;
    const size_t rt = m[2] | static_cast<size_t>(m[3]) << 8;
    if (m.size() >= rt + 24) {
      uint8_t *f = m.data() + rt;
      const size_t len = m.size() - rt;
      if ((f[0] & 0x0c) == 0x08) last_awdl_data_us = now_us();
      unsigned counter = 0, period = 0;
      const bool sync = frame_sync(f, len, counter, period);
      std::lock_guard<std::mutex> lk(plan_mu);
      if (sync) aw.note(now_us(), counter, period);
      if (plan_ch) awdl_plan::rewrite_frame(f, len, away, plan_ch);
    }
    std::unique_lock<std::mutex> lk(air_mu);
    const auto here = [this] { return stopping || (!moving && at_ch == awdl_ch); };
    if (!here()) {
      awdl_waited++;
      if (!air_cv.wait_for(lk, std::chrono::milliseconds(80), here)) {
        awdl_dropped++;
        return false;
      }
    }
    awdl_sending++;
    return true;
  }

  void after_awdl_tx() {
    {
      std::lock_guard<std::mutex> lk(air_mu);
      if (awdl_sending) awdl_sending--;
    }
    air_cv.notify_all();
  }

  /* ---- The worker ---- */

  /* Moves the card, once awdld's frame in flight (if any) is out. */
  bool tune(uint8_t ch, uint8_t w) {
    {
      std::unique_lock<std::mutex> lk(air_mu);
      air_cv.wait_for(lk, std::chrono::milliseconds(20), [this] { return awdl_sending == 0; });
      moving = true;
    }
    const auto t0 = Clock::now();
    const bool ok = card.tune(ch, w);
    const uint64_t us =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
    moves++;
    move_us += us;
    move_us_max = std::max(move_us_max, us);
    if (!ok && moves_failed++ < 5) say(format("channel move to %u failed", ch));
    {
      std::lock_guard<std::mutex> lk(air_mu);
      if (ok) {
        at_ch = ch;
        at_w = w;
      }
      moving = false;
    }
    rx_channel = ok ? ch : rx_channel.load();
    air_cv.notify_all();
    return ok;
  }

  /* The card's width at the AP: AWDL's, so the move is a fast retune; the
   * station itself receives the AP's 20 MHz frames on the primary. */
  uint8_t station_width() const { return fit_width(dev->channel(), awdl_w); }

  void move_to(uint8_t want, uint8_t w) {
    const uint8_t at = at_ch;
    const bool at_router = station_on_air() && at == dev->channel();
    const uint64_t t = now_us();
    if (here_last_us && running()) {
      here_total_us += t - here_last_us;
      if (at_router) here_us += t - here_last_us;
    }
    here_last_us = t;
    if (want == at && w == at_w) {
      if (ps_asked) {
        ps_asked = false;
        if (at_router && dev->associated() && running()) dev->send_null(false);
      }
      if (dev) dev->on_channel(at_router);
      return;
    }
    /* Leaving the router: tell the AP we sleep so it holds our frames. */
    if (at_router && dev->associated() && running() && at != awdl_ch) {
      if (!ps_asked) {
        dev->on_channel(false);
        dev->send_null(true);
        ps_asked = true;
        ps_at = Clock::now();
        return;
      }
      if (Clock::now() - ps_at < std::chrono::milliseconds(2)) return;
    }
    ps_asked = false;
    if (dev) dev->on_channel(false);
    if (!tune(want, w)) return;
    const bool to_router = station_on_air() && want == dev->channel();
    if (to_router) {
      dev->on_channel(true);
      if (dev->associated() && running() && want != awdl_ch) dev->send_null(false);
    }
  }

  /* Which of the 16 entries go to the router (mtradio's plan): Apple's
   * tables while AirDrop moves data, 12 of 16 otherwise. */
  void plan(uint64_t t, uint8_t s) {
    const uint64_t last = last_awdl_data_us.load();
    const bool data = last && t - last < awdl_plan::kDataHoldUS;
    meter.note(t, sta->rx_packets() + sta->tx_packets(), sta->rx_bytes() + sta->tx_bytes());
    uint8_t a[16];
    if (!data || !awdl_plan::plan_entries(true, s, dev->width(), awdl_ch, true, meter.cls, a))
      std::memcpy(a, kIdleAway, 16);
    std::lock_guard<std::mutex> lk(plan_mu);
    if (plan_ch != s || std::memcmp(a, away, 16) != 0) {
      std::memcpy(away, a, 16);
      plan_ch = s;
      unsigned n = 0;
      for (uint8_t x : a) n += x;
      say(format("timeshare: %u of 16 entries on the router's channel %u (%s)", n, s,
                 data ? "AirDrop moving data" : "AirDrop idle"));
    }
  }

  void stop_plan() {
    std::lock_guard<std::mutex> lk(plan_mu);
    plan_ch = 0;
  }

  void schedule() {
    if (scan.active) {
      scan_step();
      return;
    }
    uint8_t want = awdl_ch, want_w = awdl_w;
    bool share = false;
    if (station_on_air()) {
      const uint8_t s = dev->channel();
      if (s == awdl_ch) {
        /* One channel for both: nothing moves. */
      } else if (joining()) {
        want = s;
        want_w = station_width();
      } else if (running() && Clock::now() - running_since < std::chrono::seconds(3)) {
        /* DHCP, ARP and the router's own checks first: leaving at once got
         * the MT7902 disconnected (reason 1). */
        want = s;
        want_w = station_width();
      } else if (running()) {
        share = true;
        const uint64_t t = now_us();
        plan(t, s);
        bool go;
        {
          std::lock_guard<std::mutex> lk(plan_mu);
          /* A little early, so the card is there when the entry begins. */
          go = away[aw.entry(t + 2000)] != 0;
        }
        if (go) {
          want = s;
          want_w = station_width();
        }
      }
    }
    if (!share) stop_plan();
    move_to(want, want_w);
  }

  bool scan_would_break_join() const {
    return joining() || (running() && Clock::now() - running_since < std::chrono::seconds(5));
  }

  void start_scan(const std::vector<uint8_t> &ssid) {
    if (scan.active) return;
    if (scan_would_break_join()) {
      if (!scan_held) {
        scan_held = true;
        scan_held_at = Clock::now();
        say("station: Wi-Fi scan held until the join ends");
      }
      scan_held_ssid = ssid;
      return;
    }
    scan_held = false;
    scan = Scan{};
    scan.active = true;
    scan.ssid = ssid;
    scan.started = Clock::now();
    scan.channels = scan_channels();
    say("event: scan-started");
  }

  void probe() {
    std::vector<uint8_t> f(24, 0);
    f[0] = 0x40;
    std::memset(&f[4], 0xff, 6);
    std::memcpy(&f[10], probe_addr, 6);
    std::memset(&f[16], 0xff, 6);
    probe_seq = static_cast<uint16_t>((probe_seq + 1) & 0xfff);
    f[22] = static_cast<uint8_t>(probe_seq << 4);
    f[23] = static_cast<uint8_t>(probe_seq >> 4);
    f.push_back(0);
    f.push_back(static_cast<uint8_t>(scan.ssid.size()));
    f.insert(f.end(), scan.ssid.begin(), scan.ssid.end());
    f.insert(f.end(), {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c});
    card.send(f.data(), f.size(), Rate{"6M"});
  }

  void scan_step() {
    const auto now = Clock::now();
    if (!scan.ps_done) {
      const bool at_router = station_on_air() && at_ch == dev->channel();
      if (at_router && running() && dev->associated() && !ps_asked) {
        dev->send_null(true);
        ps_asked = true;
        ps_at = now;
        return;
      }
      if (ps_asked && now - ps_at < std::chrono::milliseconds(2)) return;
      ps_asked = false;
      scan.ps_done = true;
      if (dev) dev->on_channel(false);
    }
    if (scan.until != Clock::time_point{} && now < scan.until) return;
    if (scan.next >= scan.channels.size()) {
      scan.active = false;
      unsigned n = 0;
      std::lock_guard<std::mutex> lk(bss_mu);
      for (const auto &[bssid, b] : bss) {
        if (b.seen < scan.started || b.ssid.empty()) continue;
        std::string hex;
        for (unsigned char c : b.ssid) hex += format("%02x", c);
        say(format("event: bss %s %u %d %s %s", bssid.c_str(), b.channel, b.dbm, b.security.c_str(), hex.c_str()));
        n++;
      }
      say(format("event: scan-done %u", n));
      return;
    }
    /* Back to AWDL for one entry every four channels, so peers keep us. */
    if (scan.next && scan.next % 4 == 0 && !scan.rested) {
      scan.rested = true;
      tune(awdl_ch, awdl_w);
      scan.until = now + std::chrono::milliseconds(70);
      return;
    }
    scan.rested = false;
    const uint8_t ch = scan.channels[scan.next++];
    tune(ch, fit_width(ch, awdl_w)); /* AWDL's width: a fast retune (rtl_card.h) */
    if (!is_radar(ch)) probe();
    /* A beacon every 102 ms: a radar channel (listening only) gets two. */
    scan.until = Clock::now() + std::chrono::milliseconds(is_radar(ch) ? 250 : 150);
  }

  void station_tick() {
    const uint64_t now = now_us();
    dev->tick(now);
    sta->tick(now);
    RxFrame f{};
    while (dev->take(f)) sta->on_frame(f);
    if (sta->state() != published) {
      published = sta->state();
      if (published == WifiStation::State::Running) running_since = Clock::now();
      if (published == WifiStation::State::Failed && !sta->unsupported().empty())
        say("event: wifi-unsupported " + sta->unsupported());
      say(std::string("event: wifi ") + sta->state_name());
    }
    std::vector<uint8_t> answer;
    while (sta->take_addba(answer)) {
      TxRate r; /* 6 Mb/s */
      dev->sta_transmit(answer.data(), answer.size(), r, (answer[1] & 0x40) != 0);
    }
  }

  void report() {
    const auto &s = dev ? dev->stats() : RtlStation::Stats{};
    uint64_t waited, dropped;
    {
      std::lock_guard<std::mutex> lk(air_mu);
      waited = awdl_waited;
      dropped = awdl_dropped;
    }
    say(format("station: %s; rx %llu (%llu opened, %llu bad MIC, %llu replays, %llu repeats, %llu retried by the AP), "
               "tx %llu (%llu failed, %llu held, %llu dropped); %llu%% of the time on the router's channel; "
               "%llu moves, %llu us average, %llu us longest; awdld's frames waited %llu times, %llu dropped",
               sta ? sta->state_name() : "none", static_cast<unsigned long long>(s.rx),
               static_cast<unsigned long long>(s.rx_opened), static_cast<unsigned long long>(s.rx_bad_mic),
               static_cast<unsigned long long>(s.rx_replay), static_cast<unsigned long long>(s.rx_repeat),
               static_cast<unsigned long long>(s.rx_retry), static_cast<unsigned long long>(s.tx),
               static_cast<unsigned long long>(s.tx_failed), static_cast<unsigned long long>(s.tx_held),
               static_cast<unsigned long long>(s.tx_dropped),
               static_cast<unsigned long long>(here_total_us ? here_us * 100 / here_total_us : 0),
               static_cast<unsigned long long>(moves), static_cast<unsigned long long>(moves ? move_us / moves : 0),
               static_cast<unsigned long long>(move_us_max), static_cast<unsigned long long>(waited),
               static_cast<unsigned long long>(dropped)));
    if (s.ba_sessions && dev)
      say(format("station: Block Ack: %llu sessions, %llu frames opened late (A-MPDU retries), reorder %llu "
                 "duplicates, %llu timeouts, %llu resyncs",
                 static_cast<unsigned long long>(s.ba_sessions), static_cast<unsigned long long>(s.rx_late),
                 static_cast<unsigned long long>(dev->reorder_duplicates()),
                 static_cast<unsigned long long>(dev->reorder_timeouts()),
                 static_cast<unsigned long long>(dev->reorder_resyncs())));
  }

  void run() {
    /* Millisecond steps (and the 1 ms timer they need) only while there is a
     * station or a scan to clock; otherwise the worker sleeps until the
     * service writes or the radio stops, and AWDL runs as without it. A
     * station that failed (or is idle) and is off the air has nothing to
     * clock: it used to keep the 1 ms timer for the rest of the session. */
    bool fine = false;
    auto last_report = Clock::now();
    std::deque<Event> batch;
    while (!stopping) {
      const bool busy =
          station_on_air() || joining() || running() || scan.active || at_ch != awdl_ch || at_w != awdl_w;
      if (busy != fine) {
        busy ? timeBeginPeriod(1) : timeEndPeriod(1);
        fine = busy;
      }
      {
        std::unique_lock<std::mutex> lk(ev_mu);
        ev_cv.wait_for(lk, std::chrono::milliseconds(busy ? 1 : 200),
                       [this] { return !events.empty() || stopping; });
        batch.swap(events);
      }
      for (Event &e : batch) {
        switch (e.kind) {
        case Kind::Rx:
          if (sta) {
            const RxFrame r{e.data.data(), e.data.size(), e.dbm, e.channel, 0, 0, false};
            if (sta->owns(r)) dev->receive(e.data.data(), e.data.size(), e.dbm, e.channel);
          }
          break;
        case Kind::Ethernet:
          if (sta) sta->on_ethernet(e.data.data(), e.data.size());
          break;
        case Kind::Scan:
          start_scan(e.data);
          break;
        case Kind::Rejoin:
          if (sta) sta->rejoin("the service asked");
          break;
        }
      }
      batch.clear();
      if (scan_held && (!scan_would_break_join() || Clock::now() - scan_held_at > kScanHoldMax)) {
        scan_held = false;
        const std::vector<uint8_t> ssid = std::move(scan_held_ssid);
        scan_held_ssid.clear();
        if (!scan.active) {
          scan = Scan{};
          scan.active = true;
          scan.ssid = ssid;
          scan.started = Clock::now();
          scan.channels = scan_channels();
          say("event: scan-started");
        }
      }
      if (sta) station_tick();
      schedule();
      if (sta && Clock::now() - last_report > std::chrono::seconds(30)) {
        last_report = Clock::now();
        report();
      }
    }
    /* Leaving: tell the AP, then give the card back to AWDL. */
    if (sta) {
      if (dev->associated() && running()) {
        if (at_ch != dev->channel()) tune(dev->channel(), station_width());
        dev->on_channel(true);
        std::vector<uint8_t> f(26, 0);
        f[0] = 0xc0; /* deauthentication, reason 3: leaving */
        std::memcpy(&f[4], dev->ap(), 6);
        std::memcpy(&f[10], dev->addr(), 6);
        std::memcpy(&f[16], dev->ap(), 6);
        f[24] = 3;
        card.send(f.data(), f.size(), Rate{"6M"});
      }
      report();
      sta->stop();
      ap.clear();
      own.clear();
    }
    stop_plan();
    if (at_ch != awdl_ch || at_w != awdl_w) tune(awdl_ch, awdl_w);
    if (fine) timeEndPeriod(1);
  }
};

Concurrent::Concurrent(Card &card, uint8_t awdl_channel, uint8_t awdl_width, Say say)
    : _impl(std::make_shared<Impl>(card, awdl_channel, awdl_width, std::move(say))) {}

Concurrent::~Concurrent() { stop(); }

void Concurrent::start(const std::string &sta_config) {
  Impl &m = *_impl;
  if (m.started.exchange(true)) return;
  m.rx_channel = m.awdl_ch;
  /* A locally administered address for probe requests until a station has one. */
  std::random_device rd;
  for (auto &b : m.probe_addr) b = static_cast<uint8_t>(rd());
  m.probe_addr[0] = static_cast<uint8_t>((m.probe_addr[0] & 0xfe) | 0x02);
  if (!sta_config.empty()) m.start_station(sta_config);
  m.worker = std::thread([&m] { m.run(); });
  /* The service's Wi-Fi scans and rejoins, as the Intel radio takes them. The
   * thread blocks in fgets, so it is left to end with the process; it holds
   * its own reference, so a line read after this object is gone (main
   * returning while the service still writes) does not touch freed memory. */
  std::thread([self = _impl] {
    Impl &m = *self;
    char line[160];
    while (!m.stopping && std::fgets(line, sizeof(line), stdin)) {
      line[std::strcspn(line, "\r\n")] = 0;
      if (m.stopping) break;
      if (std::strncmp(line, "rejoin", 6) == 0) {
        m.push({Impl::Kind::Rejoin, {}});
        continue;
      }
      if (std::strncmp(line, "scan", 4) != 0) continue;
      std::vector<uint8_t> ssid;
      for (const char *h = line + 4; *h;) {
        if (*h == ' ') {
          h++;
          continue;
        }
        if (!std::isxdigit(static_cast<unsigned char>(h[0])) || !std::isxdigit(static_cast<unsigned char>(h[1])))
          break;
        const char b[3] = {h[0], h[1], 0};
        if (ssid.size() < 32) ssid.push_back(static_cast<uint8_t>(std::strtoul(b, nullptr, 16)));
        h += 2;
      }
      m.push({Impl::Kind::Scan, ssid});
    }
  }).detach();
}

void Concurrent::stop() {
  Impl &m = *_impl;
  if (!m.started || m.stopping.exchange(true)) return;
  m.router_ch = 0;
  m.ev_cv.notify_all();
  m.air_cv.notify_all();
  if (m.worker.joinable()) m.worker.join();
  if (m.tap_reader.joinable()) m.tap_reader.join();
}

bool Concurrent::on_rx(const uint8_t *frame, size_t len, int8_t dbm) { return _impl->on_rx(frame, len, dbm); }

bool Concurrent::before_awdl_tx(std::vector<uint8_t> &message) { return _impl->before_awdl_tx(message); }

void Concurrent::after_awdl_tx() {
  if (_impl->started) _impl->after_awdl_tx();
}

uint8_t Concurrent::router_channel() const { return _impl->router_ch; }

int Concurrent::test_switch(Card &card, uint8_t a, uint8_t w, unsigned moves, const Say &say) {
  /* Two moves: to another non-radar 5 GHz channel at the same width
   * (devourer's fast retune, what the station uses), and to 165 at 20 MHz
   * (the full channel set: a width change). */
  struct Target {
    uint8_t ch, w;
  };
  Target same{0, w};
  for (uint8_t c : scan_channels())
    if (c != a && !is_radar(c) && fit_width(c, w) == w) {
      same.ch = c;
      break;
    }
  int rc = 0;
  for (const Target b : {same, Target{165, 20}}) {
    if (!b.ch || (b.ch == a && b.w == w)) continue;
    std::vector<uint64_t> took;
    unsigned failed = 0;
    for (unsigned i = 0; i < moves; i++) {
      const Target to = i % 2 ? Target{a, w} : b;
      const auto t0 = Clock::now();
      if (!card.tune(to.ch, to.w)) failed++;
      took.push_back(static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()));
      Sleep(60);
    }
    std::sort(took.begin(), took.end());
    const size_t n = took.size();
    say(format("test-switch: %u at %u MHz <-> %u at %u MHz (%s): %zu moves, median %llu us, 90%% %llu us, "
               "longest %llu us; %u failed",
               a, w, b.ch, b.w, fast_move(a, w, b.ch, b.w) ? "fast retune" : "full channel set", n,
               static_cast<unsigned long long>(n ? took[n / 2] : 0),
               static_cast<unsigned long long>(n ? took[n * 9 / 10] : 0),
               static_cast<unsigned long long>(n ? took[n - 1] : 0), failed));
    if (failed) rc = 1;
  }
  card.tune(a, w);
  return rc;
}

} // namespace rtlsta
