// SPDX-License-Identifier: GPL-2.0-only
/* The Wi-Fi station's radio side on the RTL8822CE (StaDevice, iwxradio's
 * sta_device.h), for WifiStation to run the join, WPA2/WPA3 and the TAP
 * bridge as it does on Intel and MediaTek cards.
 *
 * The card runs devourer's monitor + inject for AWDL, so the station is done
 * on the host, as on the MT7902 (mtradio/src/mt_station.*): port 1 of the
 * MAC carries the station's own address so the AP's unicast is acknowledged
 * (port 0 is AWDL's), and CCMP is sealed and opened here (mtradio's ccmp.h).
 * Data goes at fixed rates: the 88xx PCIe path reports no per-frame TX
 * status. The AP's Block Ack sessions are taken: the MAC answers its
 * A-MPDUs, WifiStation's RxBaReorder puts the MPDUs back in order, and the
 * replay check here accepts a TID's packet numbers out of order, each once,
 * within a 128-number window (PnWindow) while that TID has a session.
 *
 * One channel at a time (rtw88: num_different_channels 1): the scheduler in
 * rtl_concurrent.cpp moves the card between the AP and AWDL; frames for the
 * AP wait here while it is away (on_channel).
 *
 * Not thread-safe: the station's worker thread makes every call. */
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "ccmp.h"
#include "rtl_card.h"
#include "rtl_rx_ba.h"
#include "sta_device.h"

namespace rtlsta {

/* A CCMP replay check that takes packet numbers out of order. The highest
 * number seen and which of the 127 below it came: a number above goes
 * through and moves the window, one inside goes through once, one below
 * or repeated is a replay. In order (`reorder` false) only a number above
 * the highest goes through, as 802.11 asks without Block Ack. */
class PnWindow {
public:
  static constexpr uint64_t kSpan = 128;
  bool accept(uint64_t pn, bool reorder) {
    if (pn > _top) {
      shift(pn - _top);
      _lo |= 1;
      _top = pn;
      return true;
    }
    const uint64_t back = _top - pn;
    if (!reorder || back >= kSpan) return false;
    uint64_t &word = back < 64 ? _lo : _hi;
    const uint64_t bit = uint64_t{1} << (back & 63);
    if (word & bit) return false;
    word |= bit;
    return true;
  }
  /* Packet number 0 is never sent: it counts as seen. */
  void reset() {
    _top = 0;
    _lo = 1;
    _hi = 0;
  }
  uint64_t top() const { return _top; }

private:
  void shift(uint64_t by) {
    if (by >= kSpan) {
      _lo = _hi = 0;
    } else if (by >= 64) {
      _hi = _lo << (by - 64);
      _lo = 0;
    } else {
      _hi = (_hi << by) | (_lo >> (64 - by));
      _lo <<= by;
    }
  }
  uint64_t _top = 0, _lo = 1, _hi = 0;
};

class RtlStation final : public StaDevice {
public:
  using Logger = std::function<void(const std::string &)>;
  RtlStation(Card &card, Logger log) : _card(card), _log(std::move(log)) {
    for (auto &s : _last_rx_seq) s = -1;
  }

  /* ---- StaDevice ---- */
  bool sta_join(const StaParams &p) override;
  bool sta_associated(uint16_t aid, uint8_t dtim_period) override;
  void sta_join_update(const StaParams &p) override { _params = p; }
  bool sta_set_key(bool group, unsigned key_index, const uint8_t key[16]) override;
  bool sta_set_mfp(bool on) override {
    _mfp = on;
    return true;
  }
  /* Broadcast management frames' integrity (BIP) is not checked on the host. */
  bool sta_set_igtk(unsigned, const uint8_t *, uint64_t) override { return true; }
  bool sta_rate_control() override { return false; }
  bool sta_tlc() const override { return false; }
  int sta_transmit(const uint8_t *frame, size_t len, const TxRate &rate, bool encrypt) override;
  /* The AP's receive Block Ack session on `tid`: nothing to set on the card
   * (the MAC answers A-MPDUs to port 1 as rtw88's does), only the replay
   * check learns that the TID's frames may come out of order. */
  bool sta_add_rx_ba(unsigned tid, uint16_t ssn, uint16_t window) override;
  bool sta_remove_rx_ba(unsigned tid) override;
  bool rx_ba(unsigned tid) const { return tid < 16 && ((_rx_ba >> tid) & 1); }
  void sta_leave() override;
  const StaParams &sta_params() const override { return _params; }

  /* ---- The radio's side ---- */
  bool joined() const { return _active; }
  bool associated() const { return _associated; }
  uint8_t channel() const { return _params.channel; }
  /* The width to receive the AP at: 20 MHz until association agreed more. */
  uint8_t width() const { return static_cast<uint8_t>(_associated ? _params.width : 20); }
  const uint8_t *ap() const { return _params.bssid; }
  const uint8_t *addr() const { return _params.addr; }

  /* The card is on the AP's channel (true) or away. Frames held meanwhile go
   * out when it comes back. */
  void on_channel(bool here);
  bool here() const { return _here; }
  /* A null data frame to the AP with the power-management bit: true before
   * leaving its channel (it holds our frames), false on coming back. */
  bool send_null(bool sleep);

  /* A frame from the AP (WifiStation::owns said so). Frames for WifiStation
   * come out of take(), in order: protected ones opened, the CCMP header in
   * place and no MIC, with status kStaRxDecDone | kStaRxMicOk. Repeats,
   * replays, frames to the AP's other clients and frames that do not decrypt
   * are dropped. */
  void receive(const uint8_t *f, size_t len, int8_t dbm, uint8_t channel);
  bool take(RxFrame &out);
  /* The clock, every station step: a Block Ack gap that waited 40 ms is
   * given up and the frames behind it come out of take(). */
  void tick(uint64_t now_us);
  /* The receive reorder under Block Ack: frames dropped as duplicates, gaps
   * given up, and sessions started again after a jump in the AP's numbers. */
  uint64_t reorder_duplicates() const { return _reorder.duplicates(); }
  uint64_t reorder_timeouts() const { return _reorder.timeouts(); }
  uint64_t reorder_resyncs() const { return _reorder.resyncs(); }

  struct Stats {
    uint64_t tx = 0, tx_failed = 0, tx_held = 0, tx_dropped = 0;
    uint64_t rx = 0, rx_opened = 0, rx_bad_mic = 0, rx_no_key = 0, rx_replay = 0, rx_repeat = 0;
    uint64_t rx_late = 0;   /* opened below the highest packet number: an A-MPDU retry */
    uint64_t ba_sessions = 0;
    uint64_t rx_others = 0; /* the AP's frames to its other clients */
    uint64_t rx_retry = 0;  /* the AP sent it again: it did not hear our acknowledgement */
    uint64_t sleep_sent = 0, wake_sent = 0;
  };
  const Stats &stats() const { return _stats; }
  /* The data rate: HT MCS4 once the AP is HT, 24 Mb/s before. */
  const char *data_rate() const { return _params.ht ? "MCS4" : "24M"; }

private:
  struct Held {
    std::vector<uint8_t> frame;
    const char *rate;
  };
  struct Rx {
    std::vector<uint8_t> frame;
    int8_t dbm = 0;
    uint8_t channel = 0;
    bool opened = false;
  };
  bool send_now(const std::vector<uint8_t> &f, const char *rate);
  /* A frame for WifiStation: unicast QoS data of a TID under Block Ack goes
   * through the reorder first, everything else straight to take(). */
  void deliver(Rx &&r);
  void ready(const RxFrame &f);
  void flush();
  void number(std::vector<uint8_t> &f, bool qos);
  /* Logs a 4-way handshake message going `out` or coming in (the first
   * few per join): which of the four, its replay counter, and whether it
   * went out at once or waited for the card. */
  void note_eapol(const uint8_t *f, size_t len, bool out, const char *how);

  Card &_card;
  Logger _log;
  StaParams _params{};
  bool _active = false, _associated = false, _here = false, _mfp = false, _armed = false;
  ccmp::Key _ptk, _gtk[4];
  uint64_t _tx_pn = 0;
  /* Replay counters: per TID for unicast (16 = management), per key ID for group. */
  PnWindow _rx_pn[17];
  uint64_t _rx_group_pn[4] = {};
  uint16_t _rx_ba = 0; /* TIDs with a receive Block Ack session */
  uint16_t _tx_seq = 0, _qos_seq = 0;
  /* The last sequence control (number and fragment) heard, for repeats: per
   * TID for QoS data, then management (kRepeatMgmt) and other data
   * (kRepeatData), as 802.11 keeps them. */
  static constexpr unsigned kRepeatMgmt = 16, kRepeatData = 17;
  int32_t _last_rx_seq[18];
  std::deque<Held> _held;
  std::deque<Rx> _ready;
  RxBaReorder _reorder;
  uint64_t _now = 0;
  std::vector<uint8_t> _out; /* the frame take() last handed out */
  Stats _stats;
  unsigned _eapol_logged = 0;
};

} // namespace rtlsta
