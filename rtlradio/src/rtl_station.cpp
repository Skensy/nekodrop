// SPDX-License-Identifier: GPL-2.0-only
#include "rtl_station.h"

#include <cstdio>
#include <cstring>

namespace rtlsta {

namespace {

constexpr size_t kHeldMax = 2048; /* about a quarter second away at full speed */
constexpr unsigned kReplayMgmt = 16;

uint16_t seq_of(const uint8_t *f) { return static_cast<uint16_t>((f[22] | f[23] << 8) >> 4); }

constexpr unsigned kEapolLogMax = 24; /* per join */

/* Legacy rates as devourer spells them, by TxRate::mbps_x2. */
const char *legacy_spec(unsigned x2, bool band24) {
  switch (x2) {
  case 2: return band24 ? "1M" : "6M";
  case 4: return band24 ? "2M" : "6M";
  case 11: return band24 ? "5.5M" : "6M";
  case 22: return band24 ? "11M" : "12M";
  case 18: return "9M";
  case 24: return "12M";
  case 36: return "18M";
  case 48: return "24M";
  case 72: return "36M";
  case 96: return "48M";
  case 108: return "54M";
  default: return "6M";
  }
}

} // namespace

bool RtlStation::sta_join(const StaParams &p) {
  _params = p;
  _active = true;
  _associated = false;
  _ptk.clear();
  for (auto &k : _gtk) k.clear();
  _tx_pn = 0;
  _tx_seq = 0;
  _qos_seq = 0;
  for (auto &w : _rx_pn) w.reset();
  std::memset(_rx_group_pn, 0, sizeof(_rx_group_pn));
  _rx_ba = 0;
  for (auto &s : _last_rx_seq) s = -1;
  _held.clear();
  _ready.clear();
  _eapol_logged = 0;
  if (!_card.arm_station(p.addr, p.bssid)) {
    /* The join still works without it, slowly: the AP repeats every frame
     * it does not hear acknowledged. */
    _log("station: the card did not take the station's address on port 1; "
         "the access point's frames go unacknowledged");
    _armed = false;
  } else {
    _armed = true;
  }
  return true;
}

bool RtlStation::sta_associated(uint16_t, uint8_t) {
  _associated = true;
  return true;
}

bool RtlStation::sta_set_key(bool group, unsigned key_index, const uint8_t key[16]) {
  if (group) {
    const unsigned id = key_index & 3;
    _rx_group_pn[id] = 0;
    return _gtk[id].set(key);
  }
  _tx_pn = 0;
  for (auto &w : _rx_pn) w.reset();
  return _ptk.set(key);
}

bool RtlStation::sta_add_rx_ba(unsigned tid, uint16_t ssn, uint16_t window) {
  if (!_active || tid >= 16) return false;
  if (!rx_ba(tid)) _stats.ba_sessions++;
  _rx_ba = static_cast<uint16_t>(_rx_ba | (1u << tid));
  /* WifiStation asks only for a new dialog: the scoreboard starts at the
   * AP's starting sequence; frames held for an earlier one come out first. */
  _reorder.on_addba(_params.bssid, static_cast<uint8_t>(tid), ssn, window, _now,
                    [this](const RxFrame &f) { ready(f); });
  return true;
}

bool RtlStation::sta_remove_rx_ba(unsigned tid) {
  if (tid < 16) {
    _rx_ba = static_cast<uint16_t>(_rx_ba & ~(1u << tid));
    _reorder.on_delba(_params.bssid, static_cast<uint8_t>(tid), [this](const RxFrame &f) { ready(f); });
  }
  return true;
}

void RtlStation::tick(uint64_t now_us) {
  _now = now_us;
  _reorder.flush_expired(now_us, [this](const RxFrame &f) { ready(f); });
}

void RtlStation::ready(const RxFrame &f) {
  Rx r;
  r.frame.assign(f.data, f.data + f.len);
  r.dbm = f.dbm;
  r.channel = f.channel;
  r.opened = f.status != 0;
  _ready.push_back(std::move(r));
}

void RtlStation::deliver(Rx &&r) {
  const RxFrame f{r.frame.data(), r.frame.size(), r.dbm, r.channel, 0,
                  static_cast<uint16_t>(r.opened ? kStaRxDecDone | kStaRxMicOk : 0), r.opened};
  if (_reorder.process(f, _now, [this](const RxFrame &x) { ready(x); })) return;
  _ready.push_back(std::move(r));
}

void RtlStation::sta_leave() {
  if (_armed) _card.clear_station();
  _armed = false;
  _active = _associated = false;
  _rx_ba = 0;
  _reorder.clear();
  _ptk.clear();
  for (auto &k : _gtk) k.clear();
  _held.clear();
  _ready.clear();
}

/* Sequence numbers: one space for management and plain data, one for QoS
 * data on TID 0 (WifiStation leaves them at 0: Intel's firmware numbers). */
void RtlStation::number(std::vector<uint8_t> &f, bool qos) {
  uint16_t &s = qos ? _qos_seq : _tx_seq;
  s = static_cast<uint16_t>((s + 1) & 0xfff);
  f[22] = static_cast<uint8_t>((f[22] & 0x0f) | (s << 4));
  f[23] = static_cast<uint8_t>(s >> 4);
}

int RtlStation::sta_transmit(const uint8_t *frame, size_t len, const TxRate &rate, bool encrypt) {
  if (!_active || len < 24) return -1;
  std::vector<uint8_t> f(frame, frame + len);
  const bool qos_data = f[0] == 0x88 && len >= 26;
  number(f, qos_data);
  const char *r = rate.kind == TxRate::Legacy ? legacy_spec(rate.mbps_x2, _params.channel <= 14) : data_rate();
  if (!encrypt) note_eapol(f.data(), f.size(), true, _here ? "sent" : "held for the card");
  if (encrypt) {
    if (!_ptk.valid()) return -1;
    std::vector<uint8_t> sealed;
    f[1] &= static_cast<uint8_t>(~0x40);
    if (!_ptk.seal(f.data(), f.size(), ++_tx_pn, 0, sealed)) return -1;
    f.swap(sealed);
  }
  /* Behind frames still held (a send failed while flushing them): it waits
   * its turn. Sent first, its higher packet number would make the AP drop
   * the held ones as replays. */
  if (!_here || !_held.empty()) {
    if (_held.size() >= kHeldMax) {
      _held.pop_front();
      _stats.tx_dropped++;
    }
    _held.push_back({std::move(f), r});
    _stats.tx_held++;
    flush();
    return 0;
  }
  return send_now(f, r) ? 0 : -1;
}

bool RtlStation::send_now(const std::vector<uint8_t> &f, const char *rate) {
  if (!_card.send(f.data(), f.size(), Rate{rate})) {
    _stats.tx_failed++;
    return false;
  }
  _stats.tx++;
  return true;
}

void RtlStation::flush() {
  while (_here && !_held.empty()) {
    const Held &h = _held.front();
    if (!send_now(h.frame, h.rate)) break;
    _held.pop_front();
  }
}

void RtlStation::on_channel(bool here) {
  _here = here && _active;
  flush();
}

bool RtlStation::send_null(bool sleep) {
  if (!_active || !_associated) return false;
  std::vector<uint8_t> f(24, 0);
  f[0] = 0x48; /* null data */
  f[1] = static_cast<uint8_t>(0x01 | (sleep ? 0x10 : 0)); /* to DS, power management */
  std::memcpy(&f[4], _params.bssid, 6);
  std::memcpy(&f[10], _params.addr, 6);
  std::memcpy(&f[16], _params.bssid, 6);
  number(f, false);
  sleep ? _stats.sleep_sent++ : _stats.wake_sent++;
  return send_now(f, _params.channel <= 14 ? "1M" : "6M");
}

void RtlStation::receive(const uint8_t *f, size_t len, int8_t dbm, uint8_t channel) {
  if (len < 24 || !_active) return;
  /* The card hears the whole BSS: the AP's unicast to its other clients is
   * not ours. */
  if (!(f[4] & 1) && std::memcmp(f + 4, _params.addr, 6) != 0) {
    _stats.rx_others++;
    return;
  }
  const uint8_t type = (f[0] >> 2) & 3;
  if (type == 1) return; /* control: the MAC answers what needs an answer */
  _stats.rx++;
  const bool data = type == 2;
  const bool group = (f[4] & 1) != 0;
  const size_t h = ccmp::header_len(f, len);
  if (!h) return;
  const bool qos = data && (f[0] & 0x80);
  const unsigned tid = qos ? f[h - 2] & 0x0f : 0;
  if (f[1] & 0x08) _stats.rx_retry++;
  /* Repeats: a lost acknowledgement brings the frame again with the retry bit. */
  if (!group) {
    /* Per TID: the AP numbers each TID apart, so another TID's frame with
     * the same number is no repeat. */
    const int32_t seq = f[22] | f[23] << 8;
    int32_t &last = _last_rx_seq[!data ? kRepeatMgmt : qos ? tid : kRepeatData];
    if ((f[1] & 0x08) && seq == last) {
      _stats.rx_repeat++;
      return;
    }
    last = seq;
  }
  Rx r;
  r.dbm = dbm;
  r.channel = channel;
  if (!(f[1] & 0x40)) {
    if (data) note_eapol(f, len, false, (f[1] & 0x08) ? "retry" : "first copy");
    r.frame.assign(f, f + len);
    deliver(std::move(r));
    return;
  }
  if (len < h + ccmp::kHeaderLen + ccmp::kMicLen) return;
  const unsigned key_id = f[h + 3] >> 6;
  const ccmp::Key &key = group ? _gtk[key_id] : _ptk;
  if (!key.valid()) {
    /* WifiStation counts and drops it as undecrypted. */
    _stats.rx_no_key++;
    r.frame.assign(f, f + len);
    deliver(std::move(r));
    return;
  }
  if (!key.open(f, len, r.frame)) {
    if (++_stats.rx_bad_mic <= 5) {
      char b[160];
      std::snprintf(b, sizeof(b), "station: bad MIC: %zu bytes, fc %02x %02x, seq %u%s, key %u, PN %llu", len, f[0],
                    f[1], seq_of(f), (f[1] & 0x08) ? " (retry)" : "", key_id,
                    static_cast<unsigned long long>(ccmp::packet_number(f + h)));
      _log(b);
    }
    return;
  }
  const uint64_t pn = ccmp::packet_number(f + h);
  if (group) {
    uint64_t &last = _rx_group_pn[key_id];
    if (pn <= last) {
      _stats.rx_replay++;
      return;
    }
    last = pn;
  } else {
    /* Under Block Ack the AP's retries come after later frames of the same
     * TID: their numbers go through once, below the highest. */
    PnWindow &w = _rx_pn[data ? (tid & 0x0f) : kReplayMgmt];
    const bool late = pn <= w.top();
    if (!w.accept(pn, data && rx_ba(tid))) {
      _stats.rx_replay++;
      return;
    }
    if (late) _stats.rx_late++;
  }
  _stats.rx_opened++;
  r.opened = true;
  deliver(std::move(r));
}

void RtlStation::note_eapol(const uint8_t *f, size_t len, bool out, const char *how) {
  if (_eapol_logged >= kEapolLogMax || len < 24 || ((f[0] >> 2) & 3) != 2) return;
  const size_t h = ccmp::header_len(f, len);
  static const uint8_t kLlcEapol[8] = {0xaa, 0xaa, 0x03, 0, 0, 0, 0x88, 0x8e};
  if (!h || len < h + 8 + 17 || std::memcmp(f + h, kLlcEapol, 8) != 0) return;
  const uint8_t *e = f + h + 8;
  if (e[1] != 3) return; /* EAPOL-Key only */
  const unsigned info = static_cast<unsigned>(e[5] << 8 | e[6]);
  const bool ack = info & 0x0080, mic = info & 0x0100, secure = info & 0x0200;
  const unsigned msg = ack ? (mic ? 3 : 1) : (secure ? 4 : 2);
  unsigned long long replay = 0;
  for (int i = 0; i < 8; i++) replay = replay << 8 | e[9 + i];
  _eapol_logged++;
  char b[160];
  std::snprintf(b, sizeof(b), "station: EAPOL %u/4 %s the access point (replay %llu, seq %u, %zu bytes, %s)", msg,
                out ? "to" : "from", replay, seq_of(f), len, how);
  _log(b);
}

bool RtlStation::take(RxFrame &out) {
  if (_ready.empty()) return false;
  Rx &r = _ready.front();
  _out.swap(r.frame);
  out = RxFrame{_out.data(), _out.size(), r.dbm, r.channel, 0, 0, false};
  if (r.opened) {
    out.status = kStaRxDecDone | kStaRxMicOk;
    out.mic_stripped = true;
  }
  _ready.pop_front();
  return true;
}

} // namespace rtlsta
