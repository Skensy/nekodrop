// SPDX-License-Identifier: GPL-2.0-only
/* Concurrent mode on the RTL8822CE: a Wi-Fi station beside AWDL in
 * nekodrop-radio-rtl.exe (winawdl's radio over devourer).
 *
 * iwxradio's WifiStation (join, WPA2/WPA3, the TAP bridge) runs over
 * RtlStation (rtl_station.h) on a worker thread of its own. The card has one
 * channel at a time, so when the access point is on another channel than
 * AWDL the worker moves the card between the two in step with AWDL's
 * 16-entry channel sequence, clocked from the sync TLV of awdld's frames,
 * and names the router's channel in the entries it spends there (Apple's
 * coexistence tables, iwxradio's coex_plan.h), as mtradio does for the
 * MT7902. awdld's frames wait while the card is away.
 *
 * stdin takes the service's "scan [SSID hex]" and "rejoin"; the radio's
 * output carries "event: wifi <state>", "event: bss ...", "event: scan-done N"
 * for Supervisor.OnRadioLine.
 *
 * This header stays free of Windows and devourer headers: winawdl_radio.cpp
 * (built /W4 /WX) includes it. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "rtl_card.h"

namespace rtlsta {

class Concurrent {
public:
  using Say = std::function<void(const std::string &)>;
  /* `awdl_channel` / `awdl_width`: where the radio was started for AWDL. */
  Concurrent(Card &card, uint8_t awdl_channel, uint8_t awdl_width, Say say);
  ~Concurrent();
  Concurrent(const Concurrent &) = delete;
  Concurrent &operator=(const Concurrent &) = delete;

  /* Starts the worker and the stdin reader, and the station when
   * `sta_config` names a file (which is deleted once read: it holds the
   * password). Without one, scans still work for the service's list. */
  void start(const std::string &sta_config);
  /* Leaves the AP, takes the card back to AWDL's channel and stops the
   * threads. Before the card stops. */
  void stop();

  /* The receive thread: a frame heard, without FCS. Notes networks for the
   * scan list; true when the frame is the station's (it is taken, and not
   * for awdld). */
  bool on_rx(const uint8_t *frame, size_t len, int8_t dbm);
  /* The pipe thread, before one of awdld's frames (radiotap header first)
   * goes to the card: notes AWDL's clock, rewrites the channel sequence
   * while the card time-shares, and waits while the card is away. False:
   * the card did not come back in time; drop the frame. */
  bool before_awdl_tx(std::vector<uint8_t> &message);
  /* The pipe thread, after that frame went out: lets the worker move. */
  void after_awdl_tx();

  /* Any thread: the access point's channel once the station has started,
   * 0 without one (or after stop). The radio reports it as the peer's
   * channel when the phone spends AWDL slots there too, so AWDL and the
   * station share one channel instead of the card moving between two. */
  uint8_t router_channel() const;

  /* --test-switch: times `moves` moves between the AWDL channel and another
   * (a fast retune and a full channel set), then returns the exit code. */
  static int test_switch(Card &card, uint8_t channel, uint8_t width, unsigned moves, const Say &say);

private:
  struct Impl;
  /* Shared with the stdin reader, which is left blocked in fgets when the
   * radio stops: it must not outlive what it pushes to. */
  std::shared_ptr<Impl> _impl;
};

} // namespace rtlsta
