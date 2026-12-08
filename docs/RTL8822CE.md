# Realtek RTL8822CE (`10EC:C822`): experimental

The RTL8822CE is the PCIe RTL8822C, the Wi-Fi 5 2T2R chip in many laptops
(often with Bluetooth on the same module). nekodrop drives it **on demand**
(Windows keeps the card for ordinary Wi-Fi, and nekodrop takes it only while
AirDrop runs, then hands it back) or, experimentally, in **Concurrent** mode
(nekodrop keeps the card and joins a 5 GHz network beside AirDrop).

## How it is driven

The same daemon as the RTL8852BE and RTL8852CE, `nekodrop-radio-rtl.exe`
(winawdl's radio over [devourer](https://github.com/xiaoyueRX/devourer)), with
the RTL8822CE added by `scripts/patches/devourer-rtl8822ce.patch`, which
`scripts/patch-radio-rtl8822ce.py` applies during `scripts/build-radio-rtl.ps1`:

- **Chip**: devourer's Jaguar3 HAL, which drives the USB RTL8822CU. The PCIe
  part differs in its power sequences (the PCI rows of rtw88's
  `rtw8822c.c`, with rtw88's PCIe poll retry), the page table (64 extra-queue
  pages, management on the extra queue), `REG_HCI_OPT_CTRL` bit 8, and the
  USB-only steps it skips.
- **Bus**: devourer's 88xx buffer-descriptor rings (the rtw88 `pci.c`
  contract, used on Linux for the RTL8821CE), ported to Windows' register
  proxy: polled RX, every DMA object inside one locked 2 MiB block below
  4 GiB (the descriptors are 32-bit), 256 RX buffers, and the per-queue DMA
  stop bits (`PCIE_CTRL` 0x300[14:0], `H2CQ_CSR`[0]) as the stop the proxy
  replays if the daemon dies.
- **Firmware**: the RTL8822C firmware built into devourer.

## Limits

- Wi-Fi 5 (HT/VHT, 20/40/80 MHz); no HE.
- Concurrent mode is experimental, 5 GHz networks only, and the station is
  not yet confirmed on the card (below); On-Demand stays available.
- TX is synchronous (one frame in flight per ring); expect lower throughput
  than the RTL8852 cards until it is measured and tuned.
- The module's Bluetooth shares the antenna; the 8822C coex firmware may
  pause it during transfers. Not measured.
- Confirmed on one PC (`SUBSYS_1E251058`, Windows 11 26H2): bring-up in about 5 s, two-way AirDrop with an iPhone, card handed back and Windows Wi-Fi reconnected about 10 s after AirDrop closed. Throughput and Block Ack (no aggregation agreement was made) are not measured yet.

## Test plan (owner of the card)

1. Make a system restore point. Keep a cable or phone tethering at hand.
2. Install a build with this support and leave the mode at **On-Demand**.
3. In nekodrop, open AirDrop. The diagnostic log must show
   `radio: ready on channel N, waiting for a client`. A
   `radio: bring-up failed: <why>` line is the first thing to report.
4. On an iPhone, open AirDrop: the PC must appear. Send a photo, then a
   file over 100 MB, to the PC; then send one from the PC to the iPhone.
5. Close AirDrop: Windows Wi-Fi must come back on its own within a few
   seconds (`Get-NetAdapter` shows the Realtek adapter Up).
6. Reboot once and check Windows Wi-Fi again.

If the card does not come back: run `installer\restore.ps1` as
administrator, or reboot. Either way, attach the report from
`installer\report.ps1` to an issue.

## Concurrent mode (Wi-Fi beside AirDrop)

Goal: Windows keeps its internet through nekodrop while AirDrop runs, as on
the Intel and MediaTek cards (and as macOS does). Status: **on in the
catalog, experimental**. The channel moves passed on the card; the station
itself (join, data, AirDrop alongside) was installed without the station
test, at the card owner's request, and is confirmed by use. On-Demand stays
available as the fallback.

### What the contract asks

The service runs a Concurrent card's radio with `--sta-config <sta.conf>`
(network, password or PSK, TAP adapter, air MAC), writes `scan [SSID hex]`
and `rejoin` on its stdin, and reads `event: wifi <state>`,
`event: wifi-unsupported`, `event: bss ...`, `event: scan-done` from its
output. Inside the radio, iwxradio's `WifiStation` (`iwxradio/src/wifi_sta.*`)
does the join, WPA2/WPA3-SAE/OWE and the bridge to the TAP adapter over a
`StaDevice` (`iwxradio/src/sta_device.h`). Intel implements `StaDevice` with
the firmware's station; MediaTek's MT7902 (`mtradio/src/mt_station.*`) does
it on the host beside its sniffer, and is the model here: the RTL8822CE runs
devourer's monitor + inject, like the MT7902 runs its sniffer.

### What was missing, and how it is filled

| Need | RTL8822CE before | Now |
|---|---|---|
| Authentication, association, 4-way handshake, SAE, OWE | none: winawdl's radio relays AWDL frames only | `WifiStation` from iwxradio, linked into `nekodrop-radio-rtl.exe` (as mtradio links it) |
| CCMP | the chip has a security CAM (rtw88 `sec.c`), but devourer never programs it and monitor RX hands frames over raw | on the host: mtradio's `ccmp.*` (Windows CNG AES-CCM), sealed before `send_packet`, opened after RX; replay counters per TID and per group key |
| The MAC acknowledging the AP | port 0 holds AWDL's identity (`SetStationIdentity(own, AWDL BSSID)`) | port 1, rtw88's `rtw_vif_port[1]`: MACID1 `0x0700`, BSSID1 `0x0708`, net_type `0x0102[3:2]` = Infra; read back, and cleared before the card stops |
| Two threads sending | the 88xx rings' `tx_submit_sync` has one bounce buffer per ring and no lock (one sender: the pipe thread) | a lock per ring (`scripts/patches/devourer-rtl8822ce-station.patch`) |
| One channel at a time (rtw88: `num_different_channels = 1`) | the radio never retunes ("staying on channel N") | time-sharing as on the MT7902: the AW clock from the sync TLV of awdld's frames, Apple's coexistence tables (`iwxradio/src/coex_plan.h`), TLV 4/18 rewritten to name the router's channel in the entries spent there, a power-save null frame to the AP before each move, awdld's frames held while the card is away. Moves keep AWDL's width and use devourer's `FastRetune` (about 2 ms on the card); `SetMonitorChannel` (about 15 ms) only for a width or band change |
| Beacon / TSF tracking toward the AP | none | not needed for this design: the AP buffers on the PM bit of our null frames and we wake it on return; `WifiStation` already tolerates missed beacons (20 s without a frame) |
| Data path | none | `WifiStation`'s TAP bridge, a TAP reader thread, and the station's own worker thread (frames from the receive callback are copied to it, so the RX loop never waits on TAP) |
| Scans for the Wi-Fi list | none | `scan` visits the 5 GHz channels one by one between AWDL entries and reports `event: bss` lines as the MT7902 does |
| Rate control toward the AP | n/a | fixed OFDM/HT rates with acknowledgement requested; per-frame TX status is not exposed on the 88xx path, so no ladder yet |
| Channel width toward the AP | n/a | 20 MHz: the station advertises neither HT 40 nor VHT (`max_width` 20, honoured by `WifiStation`), so the AP sends us 20 MHz frames on its primary; see below |

The station joins **5 GHz networks only**, like the MT7902: AWDL runs on
44 or 149 (5 GHz), and a 2.4 GHz router would make every move a band change
(the full channel set and AGC tables). The catalog marks the card
`StationOn24GHz: false`, so the service looks for a dual-band network's
5 GHz access point and leaves 2.4 GHz-only networks out of its list; if a
2.4 GHz channel reaches the radio anyway, it logs
`station: "<name>" is on 2.4 GHz ...` and `event: wifi failed`.

### What only the card can tell

These are what only the card can confirm:

1. **Port-1 acknowledgements.** rtw88 runs a station on port 1 beside
   another interface, but devourer's monitor configuration (RCR, the ACK
   responder on port 0) was only measured on port 0. If port 1 does not
   acknowledge, the AP repeats every frame (the station lines show a high
   `retried by the AP` count) and the join may still succeed slowly.
2. **Channel move time.** Every register access is one IOCTL to the
   register proxy. `--test-switch N` times N moves between AWDL's channel
   and another; the MT7902 needs about 11 ms, and an AWDL entry is 64 ms.
   **Measured** (2026-12-08, `SUBSYS_1E251058`, 40 moves each, none
   failed): fast retune 44<->157 at 80 MHz median 2.2 ms, 90% 9.0 ms,
   longest 37.6 ms; full channel set 44<->36 at 80 MHz median 15.1 ms,
   90% 18.6 ms, longest 62.4 ms.
3. **Bluetooth coexistence** on the combo module while the card moves.

**devourer's wide channels.** The same run showed that devourer's Jaguar3
tunes 40 and 80 MHz with the given channel as the *lowest* 20 MHz of the
block (centre + 2 / + 6), not 802.11's block around it: AWDL on 44 at 80 MHz
is centre 50. The 20 MHz primary is right, which is what AWDL and the
station use, but an AP's own 40/80 MHz frames would not decode unless its
primary is the lowest channel of its block. So the station asks for 20 MHz
frames only (HT MCS 0-15 at 20 MHz, up to 144 Mb/s), and since devourer's
primary code never changes at a given width, every 5 GHz move at AWDL's
width is a fast retune. AWDL's own 80 MHz block on 44 or 149 is a
pre-existing matter of the on-demand bring-up and unchanged here.

**First joins (2026-12-08, `SUBSYS_1E251058`).** With port 1's beacon
function on, the station joined a WPA2 router on channel 44 within a second
and passed traffic. AirDrop from an iPhone on the same router was slow,
though: 0.45 MB/s for 9 MB, and 0.15-0.6 MB/s for a 140 MB video. AWDL ran
on 149, the peer channel learned earlier. The phone's sequence was
`44 44 149 0 0 0 0 44 6 44 44 44 0 0 0 44`: 44 in seven entries, 149 in
one. The card moved between 149 and 44, spent 23-50% of the time on the
router's channel, and met the phone in one entry of 16. The shared rule
(`awdl_policy.h` `peer_channel()`) counts 44 in the phone's Wi-Fi entries
(7, 15) against it whenever 149 appears at all, so it named 149. In
Concurrent mode the radio now reports the router's channel as the peer's
whenever the phone's sequence names it in an AWDL entry. The service then
moves AWDL there once (after its usual idle and steady-peer wait) and
remembers it, so AWDL and the station share one channel and nothing moves.
In On-Demand mode the rule is unchanged.

**Receive Block Ack.** The AP asked for a Block Ack session on TID 0 at
every join, and the station declined. The router then sent one frame per
channel access. The station now takes the session (`cfg.block_ack = true`
in `rtl_concurrent.cpp`, whatever `sta.conf`'s Intel-only `ba` line says):
- **The MAC** answers the A-MPDUs addressed to port 1, as rtw88's does: it
  sets nothing per session.
- **RtlStation's reorder** (`rtlradio/src/rtl_rx_ba.h`) puts the opened
  MPDUs back in sequence order. It was WifiStation's `RxBaReorder` until the
  Intel station moved to its firmware's reorder (upstream 8cb5c9f).
- **RtlStation's replay check** opens a TID's CCMP packet numbers out of
  order, each once, within 128 of the highest (`PnWindow`, the RFC 4303
  window), while that TID has a session. Without one it stays strict.

The AP's Block Ack Requests are not passed to the reorder buffer, so a lost
MPDU holds the window for at most its 40 ms stall timeout. No TX
aggregation: RtlStation is not `sta_tx_agg_capable`.

**Untested on the card:** whether the Jaguar3 MAC answers A-MPDUs on port 1
in devourer's monitor configuration. Each report line
`station: Block Ack: N sessions, M frames opened late ...` shows it. A high
`retried by the AP` count together with slow browsing means the AP hears no
Block Acks. In that case, set `cfg.block_ack` back to false.

### Where it lives

- `rtlradio/src/rtl_card.h`: the card calls the station makes (send, tune,
  arm/clear port 1), so the station builds and tests without devourer.
- `rtlradio/src/rtl_station.*`: `RtlStation`, the `StaDevice`.
- `rtlradio/src/rtl_concurrent.*`: the worker, the time-sharing schedule,
  scans, stdin, and `--test-switch`.
- `rtlradio/tests/rtl_station_test.cpp`: offline checks over a fake card
  (held and flushed frames, sealing, opening, replays, the AP's frames to
  other clients, power-save nulls, channel geometry).
- `scripts/patches/devourer-rtl8822ce-station.patch`: port 1 and the TX
  ring locks in devourer. `scripts/patch-radio-rtl-station.py` applies it
  and adds the station to winawdl's radio (`--sta-config`, `--test-switch N`,
  `--run-for S`); `scripts/build-radio-rtl.ps1` runs both and the test.
- The service passes `--sta-config` to a Realtek radio only when the card's
  catalog entry has `SupportsConcurrentWifi`: in `--dump-radio-launches`
  only the `10EC:C822` launches change.

It is on through one field in `app/service/CardCatalog.cs` (the `10EC:C822`
capabilities' first) and its self-test checks; setting it back to false
returns the card to On-Demand only.

### Hardware test plan

See [Concurrent test](#concurrent-test-owner-of-the-card) below.

## Concurrent test (owner of the card)

Nothing here changes the installed nekodrop: the script stops its service,
runs the radio built from this checkout, gives the card back to Realtek's
driver and starts the service again, also on failure. Keep a cable or phone
tethering at hand, and make a restore point first.

1. Build: `scripts\build-radio-rtl.ps1` (it ends with
   `rtl_station_test: all passed`).
2. Save the password of a **5 GHz** network in Windows (connect to it once).
3. As administrator: `scripts\test-rtl-station.ps1` (or
   `-SwitchOnly` for step 4 only, `-Networks "<name>"` for one network,
   `-AwdlChannel 149` for AWDL on 149). The log is in
   `build\rtlradio\logs\station-<time>.log`.
4. **Channel moves.** Two `test-switch:` lines, 40 moves each, `0 failed`:
   AWDL's channel to another at the same width (`fast retune`, the moves
   the station makes; about 2 ms) and to 165 at 20 MHz (`full channel
   set`; about 15 ms). A fast-retune median over a few ms is a
   regression; report it.
5. **The station.** For each network: `connected: True`, a `TAP address`
   with a gateway, 20 ping replies and a `download:` line. The radio's
   `station:` lines every 30 s carry the counters: `retried by the AP` near
   `rx` means port 1 does not acknowledge (point 1 above), `bad MIC` above
   0 is a CCMP fault, and `awdld's frames ... dropped` should stay near 0.
6. **The card comes back.** The log ends `given back to <Realtek INF>`;
   Windows Wi-Fi reconnects on its own.

With a build that has Concurrent on (this one), choose **Concurrent** in
nekodrop and check:

7. Windows keeps internet through the `nekodrop` adapter while AirDrop is
   open (a speed test, a video call); the Wi-Fi list in nekodrop shows
   5 GHz networks.
8. AirDrop to and from an iPhone while a download runs: both finish.
9. Switch back to **On-Demand**: AirDrop and the hand-back work as in the
   first test plan.

Attach the `station-*.log` files and `installer\report.ps1`'s report to the
issue, pass or fail.
