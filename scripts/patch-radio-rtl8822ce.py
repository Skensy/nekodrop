# Adds the Realtek RTL8822CE (10EC:C822) to the Realtek radio daemon
# (nekodrop-radio-rtl.exe, winawdl's radio over devourer).
# Usage: python patch-radio-rtl8822ce.py <winawdl folder>
#
# devourer drives the RTL8822C over USB (RTL8822CU, its Jaguar3 HAL) and the
# RTL8821CE over PCIe on Linux (the 88xx buffer-descriptor DMA rings, the
# rtw88 pci.c contract). The RTL8822CE is the same Jaguar3 chip on those PCIe
# rings, and rtw88 drives both PCIe parts with one pci.c, so
# patches/devourer-rtl8822ce.patch joins the two:
#
# - Jaguar3 over PCIe: rtw88 rtw8822c.c's PCIe power sequences (with its
#   PCIe poll retry), the ring setup (hci_setup) before power-on, the PCIe
#   page table (64 extra-queue pages, management on the extra queue), the
#   PCIe-only REG_HCI_OPT_CTRL bit, and no USB-only steps (0xFE5B, the USB
#   RX-DMA and TX-aggregation settings, the bulk-IN C2H drain).
# - The 88xx rings on Windows: polled RX (no MSI through the register proxy),
#   a layout that keeps every DMA object inside one locked 2 MiB block and
#   below 4 GiB (the buffer descriptors are 32-bit), 256 RX buffers so two
#   blocks do, and the per-queue DMA stop bits (PCIE_CTRL 0x300[14:0],
#   H2CQ_CSR[0]) as the stop the proxy replays if the daemon dies; ring setup
#   clears them again.
# - The factory takes PCIe chip-id 0x13 to the Jaguar3 HAL.
# - Jaguar3's microsecond waits use devourer's precise delay: sleep_for rounds
#   up to the 15.6 ms Windows tick, which turns the calibration polls into
#   minutes. Identical on Linux, where precise_delay_us is that sleep_for.
#
# And winawdl/radio/CMakeLists.txt turns on DEVOURER_JAGUAR3_8822C.
#
# Idempotent; exits with an error when the sources no longer match.
import pathlib
import subprocess
import sys

NL = chr(10)
winawdl = pathlib.Path(sys.argv[1])
devourer = winawdl / 'upstream' / 'devourer'
patch = pathlib.Path(__file__).resolve().parent / 'patches' / 'devourer-rtl8822ce.patch'


def git_apply(*args):
    return subprocess.run(['git', '-C', str(devourer), 'apply', *args, str(patch)],
                          capture_output=True, text=True)


if git_apply('--reverse', '--check').returncode == 0:
    print('devourer: RTL8822CE already patched in')
else:
    check = git_apply('--check')
    if check.returncode != 0:
        sys.exit('devourer: patches/devourer-rtl8822ce.patch does not apply; '
                 'update it for the pinned devourer' + NL + check.stderr)
    done = git_apply()
    if done.returncode != 0:
        sys.exit('devourer: applying the RTL8822CE patch failed' + NL + done.stderr)
    print('devourer: RTL8822CE (Jaguar3 over the 88xx PCIe rings, Windows) patched in')

cmake = winawdl / 'radio' / 'CMakeLists.txt'
ctext = cmake.read_text(encoding='utf-8')
OLD_LIST = 'foreach(chip JAGUAR1 8814 JAGUAR2_8822B JAGUAR2_8821C JAGUAR3_8822C' + NL
NEW_LIST = 'foreach(chip JAGUAR1 8814 JAGUAR2_8822B JAGUAR2_8821C' + NL
OLD_ON = 'set(DEVOURER_KESTREL_8852C ON CACHE BOOL "" FORCE)' + NL
NEW_ON = OLD_ON + 'set(DEVOURER_JAGUAR3_8822C ON CACHE BOOL "" FORCE) # nekodrop: RTL8822CE' + NL
if 'set(DEVOURER_JAGUAR3_8822C ON' in ctext:
    print('radio/CMakeLists.txt: DEVOURER_JAGUAR3_8822C already enabled')
else:
    if ctext.count(OLD_LIST) != 1 or ctext.count(OLD_ON) != 1:
        sys.exit('radio/CMakeLists.txt: the chip options moved; update patch-radio-rtl8822ce.py')
    cmake.write_text(ctext.replace(OLD_LIST, NEW_LIST).replace(OLD_ON, NEW_ON),
                     encoding='utf-8')
    print('radio/CMakeLists.txt: enabled DEVOURER_JAGUAR3_8822C for the RTL8822CE')
