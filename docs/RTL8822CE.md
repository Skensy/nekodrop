# Realtek RTL8822CE (`10EC:C822`): experimental

The RTL8822CE is the PCIe RTL8822C, the Wi-Fi 5 2T2R chip in many laptops
(often with Bluetooth on the same module). nekodrop drives it **on demand**:
Windows keeps the card for ordinary Wi-Fi, and nekodrop takes it only while
AirDrop runs, then hands it back.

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
- On demand only (no station, so no Concurrent mode).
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
