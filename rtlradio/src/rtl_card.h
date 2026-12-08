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

/* Which 20 MHz channel of its 40/80 MHz block `channel` is (0 for the
 * lowest), the blocks being 802.11's on 5 GHz; 0 at 20 MHz and on 2.4 GHz.
 * A move that keeps the band, the width and this index can take devourer's
 * fast retune, which leaves the primary channel bits alone. */
inline unsigned primary_index(uint8_t channel, uint8_t width_mhz) {
  if (channel <= 14 || width_mhz < 40 || channel == 165) return 0;
  const unsigned base = channel >= 149 ? 149 : 36;
  const unsigned n = (channel - base) / 4;
  return width_mhz >= 80 ? n % 4 : n % 2;
}

/* Whether `width_mhz` fits around `channel` (5 GHz blocks; 2.4 GHz and 165
 * are 20 MHz only here). */
inline uint8_t fit_width(uint8_t channel, uint8_t width_mhz) {
  if (channel <= 14 || channel == 165 || channel > 165) return 20;
  if (channel > 144 && channel < 149) return 20;
  return width_mhz >= 80 ? 80 : width_mhz >= 40 ? 40 : 20;
}

} // namespace rtlsta
