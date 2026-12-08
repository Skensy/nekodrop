// SPDX-License-Identifier: GPL-2.0-only
/* What the Wi-Fi station beside AWDL needs from the Realtek radio daemon
 * (nekodrop-radio-rtl.exe, winawdl's radio over devourer): the few card
 * calls, behind an interface so the station and its scheduler build and
 * test without devourer. winawdl_radio.cpp implements it over IRadio
 * (scripts/patch-radio-rtl-station.py). */
#pragma once

#include <cstddef>
#include <cstdint>

namespace rtlsta {

/* A rate in devourer's notation ("6M", "24M", "MCS4", ...). */
struct Rate {
  const char *spec;
};

class Card {
public:
  virtual ~Card() = default;
  /* An 802.11 frame without FCS, sent now at `rate`. Unicast frames ask for
   * an acknowledgement and the MAC retries them. False: refused. */
  virtual bool send(const uint8_t *frame, size_t len, Rate rate) = 0;
  /* Moves the card to `channel` at `width_mhz` (20, 40, 80). */
  virtual bool tune(uint8_t channel, uint8_t width_mhz) = 0;
  /* The MAC acknowledges unicast to `own` from `bssid` (port 1). */
  virtual bool arm_station(const uint8_t own[6], const uint8_t bssid[6]) = 0;
  virtual void clear_station() = 0;
};

/* devourer's Jaguar3 tunes 40 and 80 MHz with `channel` as the LOWEST 20 MHz
 * of the block (centre channel + 2 / + 6, primary code "lowest"), whatever
 * 802.11's blocks say: AWDL on 44 at 80 MHz is centre 50 (seen on the card,
 * docs/RTL8822CE.md). The primary is then always `channel`, which is all the
 * station needs: it asks the AP for 20 MHz frames only (max_width 20), sent
 * on the AP's primary. */

/* The widest of `width_mhz` that fits above `channel` the way devourer tunes
 * it (the block's centre at most 165); 20 on 2.4 GHz. */
inline uint8_t fit_width(uint8_t channel, uint8_t width_mhz) {
  if (channel <= 14 || channel < 36) return 20;
  if (width_mhz >= 80 && channel + 6 <= 165) return 80;
  if (width_mhz >= 40 && channel + 2 <= 165) return 40;
  return 20;
}

/* Whether devourer's fast retune can make this move: same band, same width.
 * Its primary code never changes at a given width (always the lowest), so the
 * 5 GHz channel itself does not matter. Seen on the card: about 2 ms, against
 * about 15 ms for the full channel set. */
inline bool fast_move(uint8_t from, uint8_t from_width, uint8_t to, uint8_t to_width) {
  return from_width == to_width && (from <= 14) == (to <= 14);
}

} // namespace rtlsta
