// SPDX-License-Identifier: GPL-2.0-only
/* Offline checks of the RTL8822CE station's radio side (rtl_station.*,
 * rtl_card.h) over a fake card: what is sent, held and opened. No card
 * needed; built and run by scripts/build-radio-rtl.ps1. */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "ccmp.h"
#include "rtl_card.h"
#include "rtl_station.h"

namespace {

int g_failed = 0;
void check(bool ok, const char *what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    g_failed++;
  }
}

struct FakeCard final : rtlsta::Card {
  struct Sent {
    std::vector<uint8_t> frame;
    std::string rate;
  };
  std::vector<Sent> sent;
  bool armed = false, cleared = false;
  unsigned fail_next = 0; /* sends to refuse before taking them again */
  uint8_t channel = 149, width = 80;
  bool send(const uint8_t *f, size_t len, rtlsta::Rate rate) override {
    if (fail_next) {
      fail_next--;
      return false;
    }
    sent.push_back({std::vector<uint8_t>(f, f + len), rate.spec});
    return true;
  }
  bool tune(uint8_t ch, uint8_t w) override {
    channel = ch;
    width = w;
    return true;
  }
  bool arm_station(const uint8_t *, const uint8_t *) override { return armed = true; }
  void clear_station() override { cleared = true; }
};

const uint8_t kAp[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
const uint8_t kUs[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
const uint8_t kOther[6] = {0x02, 0x99, 0x99, 0x99, 0x99, 0x99};
const uint8_t kTk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

/* A data frame from the AP (from DS), LLC/SNAP + a payload. */
std::vector<uint8_t> from_ap(const uint8_t *to, uint16_t seq, const char *payload) {
  std::vector<uint8_t> f(24, 0);
  f[0] = 0x08;
  f[1] = 0x02; /* from DS */
  std::memcpy(&f[4], to, 6);
  std::memcpy(&f[10], kAp, 6);
  std::memcpy(&f[16], kAp, 6);
  f[22] = static_cast<uint8_t>(seq << 4);
  f[23] = static_cast<uint8_t>(seq >> 4);
  const uint8_t llc[8] = {0xaa, 0xaa, 0x03, 0, 0, 0, 0x08, 0x00};
  f.insert(f.end(), llc, llc + 8);
  f.insert(f.end(), payload, payload + std::strlen(payload));
  return f;
}

void test_channels() {
  using rtlsta::fast_move;
  using rtlsta::fit_width;
  /* devourer's blocks sit above the channel: centre + 6 at 80, + 2 at 40. */
  check(fit_width(44, 80) == 80 && fit_width(144, 80) == 80 && fit_width(157, 80) == 80, "80 MHz fits");
  check(fit_width(161, 80) == 40 && fit_width(163, 40) == 40 && fit_width(165, 80) == 20, "top of the band");
  check(fit_width(6, 80) == 20 && fit_width(44, 40) == 40 && fit_width(44, 20) == 20, "2.4 GHz and narrower asks");
  /* Seen on the card: 44<->157 at 80 MHz takes the fast retune. */
  check(fast_move(44, 80, 157, 80) && fast_move(44, 80, 36, 80) && fast_move(149, 40, 161, 40), "same width: fast");
  check(!fast_move(44, 80, 165, 20) && !fast_move(44, 20, 6, 20), "width or band change: full set");
}

void test_pn_window() {
  rtlsta::PnWindow w;
  w.reset();
  check(!w.accept(0, true), "packet number 0 never goes through");
  check(w.accept(1, false) && w.accept(5, false), "rising numbers in order");
  check(!w.accept(3, false), "in order: below the highest is a replay");
  check(w.accept(3, true) && !w.accept(3, true), "reordering: once inside the window");
  check(!w.accept(5, true), "the highest again is a replay");
  check(w.accept(200, true) && !w.accept(200 - rtlsta::PnWindow::kSpan, true), "below the window is a replay");
  check(w.accept(200 - rtlsta::PnWindow::kSpan + 1, true), "the window's oldest number goes through");
  check(w.accept(260, true) && w.accept(199, true) && !w.accept(199, true), "a new number 61 below, once, after a 60 shift");
  check(w.accept(330, true) && !w.accept(260, true), "a seen number kept across a 70 shift");
}

void test_station() {
  FakeCard card;
  std::vector<std::string> log;
  rtlsta::RtlStation st(card, [&log](const std::string &l) { log.push_back(l); });
  StaParams p{};
  std::memcpy(p.bssid, kAp, 6);
  std::memcpy(p.addr, kUs, 6);
  p.channel = 36;
  check(st.sta_join(p) && card.armed, "join arms port 1");
  check(st.joined() && !st.associated() && st.width() == 20, "joined, not associated, 20 MHz");

  /* Away from the AP: held, then sent on return. */
  uint8_t auth[30] = {0xb0, 0};
  std::memcpy(auth + 4, kAp, 6);
  std::memcpy(auth + 10, kUs, 6);
  std::memcpy(auth + 16, kAp, 6);
  TxRate six; /* 6 Mb/s */
  check(st.sta_transmit(auth, sizeof(auth), six, false) == 0 && card.sent.empty(), "held while away");
  st.on_channel(true);
  check(card.sent.size() == 1 && card.sent[0].rate == "6M", "sent on return at 6 Mb/s");
  check(card.sent.size() == 1 && (card.sent[0].frame[22] >> 4 | card.sent[0].frame[23] << 4) == 1,
        "numbered from 1");

  /* The handshake's message 2 is logged on its way out. */
  {
    std::vector<uint8_t> m2(24, 0);
    m2[0] = 0x08;
    m2[1] = 0x01; /* to DS */
    std::memcpy(&m2[4], kAp, 6);
    std::memcpy(&m2[10], kUs, 6);
    std::memcpy(&m2[16], kAp, 6);
    const uint8_t head[] = {0xaa, 0xaa, 0x03, 0, 0, 0, 0x88, 0x8e, /* LLC/SNAP, EAPOL */
                            2, 3, 0, 95, 2, 0x01, 0x0a, 0, 16, 0, 0, 0, 0, 0, 0, 0, 1};
    m2.insert(m2.end(), head, head + sizeof(head));
    m2.resize(m2.size() + 80, 0);
    log.clear();
    check(st.sta_transmit(m2.data(), m2.size(), TxRate{}, false) == 0, "message 2 sent");
    bool seen = false;
    for (const auto &l : log) seen |= l.find("EAPOL 2/4 to the access point (replay 1,") != std::string::npos;
    check(seen, "message 2 logged");
  }

  /* Keys, then a protected data frame out. */
  check(st.sta_set_key(false, 0, kTk), "pairwise key");
  check(st.sta_associated(1, 1) && st.associated(), "associated");
  std::vector<uint8_t> data(24, 0);
  data[0] = 0x08;
  data[1] = 0x41; /* to DS, protected */
  std::memcpy(&data[4], kAp, 6);
  std::memcpy(&data[10], kUs, 6);
  std::memcpy(&data[16], kAp, 6);
  const char body[] = "\xaa\xaa\x03\x00\x00\x00\x08\x00hello";
  data.insert(data.end(), body, body + sizeof(body) - 1);
  TxRate autorate;
  autorate.kind = TxRate::Auto;
  card.sent.clear();
  check(st.sta_transmit(data.data(), data.size(), autorate, true) == 0, "protected data sent");
  check(card.sent.size() == 1 && card.sent[0].frame.size() == data.size() + ccmp::kHeaderLen + ccmp::kMicLen &&
            (card.sent[0].frame[1] & 0x40) && card.sent[0].rate == "24M",
        "sealed, protected bit, 24 Mb/s before HT");

  /* A protected frame from the AP: opened once, a replay dropped. */
  ccmp::Key ap_key;
  check(ap_key.set(kTk), "AP key");
  std::vector<uint8_t> plain = from_ap(kUs, 7, "world"), sealed;
  check(ap_key.seal(plain.data(), plain.size(), 5, 0, sealed), "AP seals");
  st.receive(sealed.data(), sealed.size(), -40, 36);
  RxFrame rx{};
  check(st.take(rx), "opened frame taken");
  check(rx.status == (kStaRxDecDone | kStaRxMicOk) && rx.mic_stripped, "status bits");
  check(rx.len == plain.size() + ccmp::kHeaderLen &&
            std::memcmp(rx.data + 24 + ccmp::kHeaderLen, plain.data() + 24, plain.size() - 24) == 0,
        "plaintext after the CCMP header");
  st.receive(sealed.data(), sealed.size(), -40, 36);
  check(!st.take(rx) && st.stats().rx_replay == 1, "replay dropped");

  /* A forged MIC and the AP's frames to other clients. */
  std::vector<uint8_t> bad = sealed;
  bad.back() ^= 1;
  bad[22] = 0x90; /* another sequence number */
  st.receive(bad.data(), bad.size(), -40, 36);
  check(!st.take(rx) && st.stats().rx_bad_mic == 1, "bad MIC dropped");
  const auto other = from_ap(kOther, 9, "not ours");
  st.receive(other.data(), other.size(), -40, 36);
  check(!st.take(rx) && st.stats().rx_others == 1, "other client's frame dropped");

  /* A plain broadcast from the AP goes through untouched. */
  const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  const auto b = from_ap(bcast, 10, "arp");
  st.receive(b.data(), b.size(), -40, 36);
  check(st.take(rx) && rx.len == b.size() && rx.status == 0, "plain broadcast");

  /* Without Block Ack a number below the highest is a replay; with a
   * session on the TID it goes through once (an A-MPDU retry). */
  {
    const auto seal = [&](uint16_t seq, uint64_t pn) {
      std::vector<uint8_t> out;
      const auto pl = from_ap(kUs, seq, "agg");
      check(ap_key.seal(pl.data(), pl.size(), pn, 0, out), "AP seals an aggregate frame");
      return out;
    };
    const uint64_t replays = st.stats().rx_replay;
    const auto p12 = seal(20, 12), p11 = seal(19, 11), p14 = seal(22, 14), p13 = seal(21, 13);
    st.receive(p12.data(), p12.size(), -40, 36);
    check(st.take(rx), "in order without a session");
    st.receive(p11.data(), p11.size(), -40, 36);
    check(!st.take(rx) && st.stats().rx_replay == replays + 1, "late number dropped without a session");
    check(st.sta_add_rx_ba(0, 19, 64) && st.rx_ba(0) && st.stats().ba_sessions == 1, "session on TID 0");
    st.receive(p14.data(), p14.size(), -40, 36);
    check(st.take(rx), "ahead with a session");
    st.receive(p13.data(), p13.size(), -40, 36);
    check(st.take(rx) && st.stats().rx_late == 1, "late number opened once with a session");
    st.receive(p13.data(), p13.size(), -40, 36);
    check(!st.take(rx) && st.stats().rx_replay == replays + 2, "the same late number again is a replay");
    check(st.sta_remove_rx_ba(0) && !st.rx_ba(0), "session closed");
  }

  /* Repeats are told per TID: the AP numbers each TID apart, so a retry
   * on another TID with the same number is a new frame. */
  {
    const auto qos = [](uint8_t tid, uint16_t seq, uint8_t frag, bool retry) {
      std::vector<uint8_t> f(26, 0);
      f[0] = 0x88; /* QoS data */
      f[1] = static_cast<uint8_t>(0x02 | (retry ? 0x08 : 0)); /* from DS */
      std::memcpy(&f[4], kUs, 6);
      std::memcpy(&f[10], kAp, 6);
      std::memcpy(&f[16], kAp, 6);
      f[22] = static_cast<uint8_t>(seq << 4 | frag);
      f[23] = static_cast<uint8_t>(seq >> 4);
      f[24] = tid;
      const uint8_t llc[8] = {0xaa, 0xaa, 0x03, 0, 0, 0, 0x08, 0x00};
      f.insert(f.end(), llc, llc + 8);
      return f;
    };
    const uint64_t repeats = st.stats().rx_repeat;
    const auto t1 = qos(1, 40, 0, false), t2 = qos(2, 40, 0, true), t2b = qos(2, 40, 0, true);
    const auto f0 = qos(1, 41, 0, false), f1 = qos(1, 41, 1, true);
    st.receive(t1.data(), t1.size(), -40, 36);
    check(st.take(rx), "QoS data on TID 1");
    st.receive(t2.data(), t2.size(), -40, 36);
    check(st.take(rx) && st.stats().rx_repeat == repeats, "the same number on TID 2 is no repeat");
    st.receive(t2b.data(), t2b.size(), -40, 36);
    check(!st.take(rx) && st.stats().rx_repeat == repeats + 1, "TID 2's frame again is a repeat");
    st.receive(f0.data(), f0.size(), -40, 36);
    st.receive(f1.data(), f1.size(), -40, 36);
    check(st.take(rx) && st.take(rx) && st.stats().rx_repeat == repeats + 1, "the next fragment is no repeat");

    /* Under Block Ack the MAC hands up an A-MPDU's retry after the frames
     * that followed it: the station puts them back in sequence order. */
    const auto seq_of_rx = [](const RxFrame &x) { return static_cast<unsigned>(x.data[22] >> 4 | x.data[23] << 4); };
    st.tick(1000000);
    check(st.sta_add_rx_ba(3, 100, 64) && st.rx_ba(3), "session on TID 3 at 100");
    const auto r101 = qos(3, 101, 0, false), r100 = qos(3, 100, 0, false), r103 = qos(3, 103, 0, false);
    st.receive(r101.data(), r101.size(), -40, 36);
    check(!st.take(rx), "a frame after a gap waits");
    st.receive(r100.data(), r100.size(), -40, 36);
    check(st.take(rx) && seq_of_rx(rx) == 100 && st.take(rx) && seq_of_rx(rx) == 101 && !st.take(rx),
          "the gap filled: both in order");
    st.receive(r100.data(), r100.size(), -40, 36);
    check(!st.take(rx) && st.reorder_duplicates() == 1, "behind the window: a duplicate");
    st.receive(r103.data(), r103.size(), -40, 36);
    st.tick(1000000 + 10000);
    check(!st.take(rx), "a missing frame is waited for");
    st.tick(1000000 + 50000);
    check(st.take(rx) && seq_of_rx(rx) == 103 && st.reorder_timeouts() == 1, "given up after 40 ms");
    const auto r104 = qos(3, 104, 0, false);
    check(st.sta_remove_rx_ba(3) && !st.rx_ba(3), "session on TID 3 closed");
    st.receive(r104.data(), r104.size(), -40, 36);
    check(st.take(rx) && seq_of_rx(rx) == 104, "no session: straight through");
  }

  /* A send that fails while held frames go out leaves them first in line:
   * a new frame waits behind them instead of overtaking them. */
  {
    const auto frame = [](uint8_t mark) {
      std::vector<uint8_t> f(26, 0);
      f[0] = 0xd0; /* action */
      std::memcpy(&f[4], kAp, 6);
      std::memcpy(&f[10], kUs, 6);
      std::memcpy(&f[16], kAp, 6);
      f[24] = mark;
      return f;
    };
    const auto h1 = frame(1), h2 = frame(2), h3 = frame(3);
    st.on_channel(false);
    card.sent.clear();
    check(st.sta_transmit(h1.data(), h1.size(), six, false) == 0 && st.sta_transmit(h2.data(), h2.size(), six, false) == 0,
          "two frames held while away");
    card.fail_next = 1;
    st.on_channel(true);
    check(card.sent.empty(), "the first send fails: both still held");
    check(st.sta_transmit(h3.data(), h3.size(), six, false) == 0, "a new frame on the channel");
    check(card.sent.size() == 3 && card.sent[0].frame[24] == 1 && card.sent[1].frame[24] == 2 &&
              card.sent[2].frame[24] == 3,
          "held frames go out before the new one");
  }

  /* Power save around a move. */
  card.sent.clear();
  check(st.send_null(true), "sleep null sent");
  check(card.sent.size() == 1 && card.sent[0].frame[0] == 0x48 && card.sent[0].frame[1] == 0x11 &&
            card.sent[0].rate == "6M",
        "null data, to DS, power management");

  st.sta_leave();
  check(card.cleared && !st.joined(), "leave clears port 1");
}

} // namespace

int main() {
  test_channels();
  test_pn_window();
  test_station();
  if (g_failed) {
    std::printf("rtl_station_test: %d failed\n", g_failed);
    return 1;
  }
  std::printf("rtl_station_test: all passed\n");
  return 0;
}
