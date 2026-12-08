# Adds the Wi-Fi station beside AWDL (Concurrent mode) to the Realtek radio
# daemon (nekodrop-radio-rtl.exe, winawdl's radio over devourer), for the
# RTL8822CE. Usage: python patch-radio-rtl-station.py <winawdl folder>
# Runs after patch-radio-rtl8822ce.py.
#
# - devourer (patches/devourer-rtl8822ce-station.patch): a lock per 88xx TX
#   ring, so the station's worker and the AWDL relay can both send, and
#   port 1 of the Jaguar3 MAC as a second station identity
#   (IRadio::SetSecondStationIdentity; rtw88's rtw_vif_port[1]), so the AP's
#   unicast is acknowledged while port 0 keeps AWDL's.
# - radio/CMakeLists.txt: links nekodrop's station into winawdl_radio:
#   iwxradio's WifiStation (join, WPA2/WPA3, TAP bridge), mtradio's host CCMP
#   and rtlradio/src (RtlStation and the channel time-sharing), plus the
#   rtl_station_test offline test.
# - radio/winawdl_radio.cpp: on a card whose devourer backend can run a
#   station (AdapterCaps::station_mode_ok: the 8822C die), a
#   rtlsta::Concurrent sees every received frame first, gates awdld's frames
#   while the card is on the router's channel, and takes the service's
#   "scan"/"rejoin" on stdin; --sta-config FILE starts the station and
#   --test-switch N times channel moves. Other cards run as before. With a
#   station on 44 or 149, the peer channel it reports is the router's when
#   the phone's sequence names it, so AWDL joins the station's channel.
#
# Idempotent; exits with an error when the sources no longer match.
import pathlib
import subprocess
import sys

NL = chr(10)
winawdl = pathlib.Path(sys.argv[1])
devourer = winawdl / 'upstream' / 'devourer'
patch = pathlib.Path(__file__).resolve().parent / 'patches' / 'devourer-rtl8822ce-station.patch'
MARK = 'nekodrop (Concurrent mode, RTL8822CE)'


def git_apply(*args):
    return subprocess.run(['git', '-C', str(devourer), 'apply', *args, str(patch)],
                          capture_output=True, text=True)


if git_apply('--reverse', '--check').returncode == 0:
    print('devourer: RTL8822CE station already patched in')
else:
    check = git_apply('--check')
    if check.returncode != 0:
        sys.exit('devourer: patches/devourer-rtl8822ce-station.patch does not apply; '
                 'update it for the pinned devourer' + NL + check.stderr)
    done = git_apply()
    if done.returncode != 0:
        sys.exit('devourer: applying the RTL8822CE station patch failed' + NL + done.stderr)
    print('devourer: TX ring locks and the port-1 station identity patched in')


def edit(path, pairs, what):
    text = path.read_text(encoding='utf-8')
    if MARK in text:
        print(f'{path.name}: {what} already patched in')
        return
    for old, new in pairs:
        if text.count(old) != 1:
            sys.exit(f'{path.name}: cannot find the place for {what}; update patch-radio-rtl-station.py'
                     + NL + 'missing: ' + old.splitlines()[0])
        text = text.replace(old, new)
    path.write_text(text, encoding='utf-8')
    print(f'{path.name}: {what} patched in')


CMAKE_ANCHOR = 'winawdl_radio_program(winawdl_radio winawdl_radio.cpp radio_link.h)' + NL
CMAKE_ADD = CMAKE_ANCHOR + '''
# ''' + MARK + ''': the Wi-Fi station beside AWDL. iwxradio's
# join, WPA2/WPA3 and TAP bridge, mtradio's host CCMP and the station and its
# channel time-sharing (rtlradio/src), built with their own warning level.
get_filename_component(NEKODROP_ROOT "${WINAWDL_ROOT}/../.." ABSOLUTE)
set(NEKODROP_IWX "${NEKODROP_ROOT}/iwxradio/src")
add_library(nekodrop_rtlsta STATIC
    "${NEKODROP_IWX}/wifi_sta.cpp" "${NEKODROP_IWX}/tap.cpp"
    "${NEKODROP_IWX}/crypto.cpp" "${NEKODROP_IWX}/wpa3.cpp"
    "${NEKODROP_ROOT}/mtradio/src/ccmp.cpp"
    "${NEKODROP_ROOT}/rtlradio/src/rtl_station.cpp"
    "${NEKODROP_ROOT}/rtlradio/src/rtl_concurrent.cpp")
target_compile_features(nekodrop_rtlsta PUBLIC cxx_std_20)
target_include_directories(nekodrop_rtlsta
    PUBLIC "${NEKODROP_ROOT}/rtlradio/src" "${NEKODROP_IWX}" "${NEKODROP_ROOT}/mtradio/src")
target_compile_definitions(nekodrop_rtlsta PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(nekodrop_rtlsta PRIVATE /W3 /EHsc /wd4005 /utf-8)
endif()
target_link_libraries(nekodrop_rtlsta PUBLIC bcrypt setupapi winmm)
target_link_libraries(winawdl_radio PRIVATE nekodrop_rtlsta)

add_executable(rtl_station_test "${NEKODROP_ROOT}/rtlradio/tests/rtl_station_test.cpp")
target_link_libraries(rtl_station_test PRIVATE nekodrop_rtlsta)
target_compile_definitions(rtl_station_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
    target_compile_options(rtl_station_test PRIVATE /W4 /EHsc /utf-8 /UNDEBUG)
endif()
'''

edit(winawdl / 'radio' / 'CMakeLists.txt', [(CMAKE_ANCHOR, CMAKE_ADD)], 'the station library')

RADIO = [
    ('#include "reorder_buffer.h"' + NL,
     '#include "reorder_buffer.h"' + NL +
     '#include <map>' + NL +
     '#include "rtl_concurrent.h" /* ' + MARK + ' */' + NL),
    ('unsigned seq_logged = 0; /* pipe thread only */' + NL,
     'unsigned seq_logged = 0; /* pipe thread only */' + NL +
     '/* ' + MARK + ': the station beside AWDL, or null. */' + NL +
     'rtlsta::Concurrent *g_concurrent = nullptr;' + NL),
    # The phone's channel: the router's, when the phone also spends AWDL
    # slots there. An iPhone on the same router names it in most entries
    # ("44 44 149 0 0 0 0 44 6 44 44 44 0 0 0 44") and 149 in one; the rule
    # of patch-radio-rtl.py picked 149, so the card moved between 149 and 44
    # and met the phone in 1 entry of 16 (0.15-0.5 MB/s, the router's
    # channel 23-50% of the time). On one channel nothing moves.
    ('  const bool names149 = names(149, false);' + NL,
     '  /* ' + MARK + ': the router\'s channel when the phone uses it too. */' + NL +
     '  if (const unsigned router = g_concurrent ? g_concurrent->router_channel() : 0u;' + NL +
     '      (router == 44 || router == 149) && names(router, true))' + NL +
     '    return router;' + NL +
     '  const bool names149 = names(149, false);' + NL),
    ('''    if (header.type == RADIO_LINK_TX) {
      if (session.aggregate)''',
     '''    if (header.type == RADIO_LINK_TX) {
      /* ''' + MARK + ''': awdld's frames wait while the card
       * is on the router's channel, and name it in our channel sequence. */
      if (nekodrop::g_concurrent && !nekodrop::g_concurrent->before_awdl_tx(payload)) {
        failed++;
        continue;
      }
      if (session.aggregate)'''),
    ('''      send_frame(radio, capture, rates, frame) ? sent++ : failed++;
''',
     '''      send_frame(radio, capture, rates, frame) ? sent++ : failed++;
      if (nekodrop::g_concurrent) nekodrop::g_concurrent->after_awdl_tx();
'''),
    ('struct Options {' + NL,
     '''/* ''' + MARK + ''': the card calls the station makes. Its
 * frames ask for an acknowledgement (the MAC retries them); a move keeps
 * devourer's fast retune where the band and the width stay (rtl_card.h),
 * and takes the full channel set otherwise. One thread at a
 * time: the station's worker, or main for --test-switch. */
namespace nekodrop {
class RadioCard final : public rtlsta::Card {
public:
  RadioCard(IRadio &radio, uint8_t channel, uint8_t width)
      : _radio(radio), _channel(channel), _width(width) {}
  bool send(const uint8_t *frame, size_t len, rtlsta::Rate rate) override {
    auto it = _radiotap.find(rate.spec);
    if (it == _radiotap.end())
      it = _radiotap
               .emplace(rate.spec, devourer::build_stream_radiotap(
                                       devourer::parse_tx_mode_str(rate.spec), false))
               .first;
    _buffer.assign(it->second.begin(), it->second.end());
    _buffer.insert(_buffer.end(), frame, frame + len);
    return _radio.send_packet(_buffer.data(), _buffer.size());
  }
  bool tune(uint8_t channel, uint8_t width) override {
    if (channel == _channel && width == _width) return true;
    try {
      const bool fast = rtlsta::fast_move(_channel, _width, channel, width);
      if (fast)
        _radio.FastRetune(channel, true);
      else
        _radio.SetMonitorChannel(SelectedChannel{.Channel = channel,
                                                 .ChannelOffset = 0,
                                                 .ChannelWidth = channel_width(width),
                                                 .Band = 0});
    } catch (const std::exception &) {
      return false;
    }
    _channel = channel;
    _width = width;
    return true;
  }
  bool arm_station(const uint8_t own[6], const uint8_t bssid[6]) override {
    devourer::MacAddr o, b;
    std::copy_n(own, 6, o.bytes.begin());
    std::copy_n(bssid, 6, b.bytes.begin());
    return _radio.SetSecondStationIdentity(o, b);
  }
  void clear_station() override { _radio.ClearSecondStationIdentity(); }

private:
  IRadio &_radio;
  uint8_t _channel, _width;
  std::map<std::string, std::vector<uint8_t>> _radiotap;
  std::vector<uint8_t> _buffer;
};
} // namespace nekodrop

struct Options {''' + NL),
    ('  bool quick_submit = true;' + NL,
     '  bool quick_submit = true;' + NL +
     '  std::string sta_config;  /* ' + MARK + ' */' + NL +
     '  unsigned test_switch = 0;' + NL +
     '  unsigned run_for = 0; /* seconds; 0: until the radio is stopped */' + NL),
    ('    else if (argument == "--data-rate" && i + 1 < argc)',
     '''    else if (argument == "--sta-config" && i + 1 < argc) /* ''' + MARK + ''' */
      options.sta_config = argv[++i];
    else if (argument == "--test-switch" && i + 1 < argc)
      options.test_switch = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (argument == "--run-for" && i + 1 < argc)
      options.run_for = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (argument == "--data-rate" && i + 1 < argc)'''),
    ('''  std::thread receiver([&] {
    std::vector<uint8_t> message;
    radio->StartRxLoop([&](const Packet &packet) {
      forward_received(packet, pipe, session, capture.get(), message);
    });
  });
''',
     '''  /* ''' + MARK + ''': a card devourer can run a station on
   * gets the station's scheduler; --sta-config starts the station. */
  const auto say = [logger](const std::string &line) { logger->warn("radio: {}", line); };
  std::unique_ptr<nekodrop::RadioCard> station_card;
  std::unique_ptr<rtlsta::Concurrent> concurrent;
  if (radio->GetAdapterCaps().station_mode_ok) {
    station_card = std::make_unique<nekodrop::RadioCard>(*radio, channel, options->width_mhz);
    if (options->test_switch) {
      const int rc = rtlsta::Concurrent::test_switch(*station_card, channel, options->width_mhz,
                                                     options->test_switch, say);
      radio->Stop();
      return rc;
    }
    concurrent = std::make_unique<rtlsta::Concurrent>(*station_card, channel, options->width_mhz, say);
  } else if (!options->sta_config.empty() || options->test_switch) {
    DeleteFileA(options->sta_config.c_str());
    say("station: this card runs no Wi-Fi station beside AirDrop");
    say("event: wifi failed");
  }
  std::thread receiver([&] {
    std::vector<uint8_t> message;
    radio->StartRxLoop([&](const Packet &packet) {
      if (concurrent && !packet.RxAtrib.crc_err) {
        const size_t n = packet.RxAtrib.fcs_present && packet.Data.size() >= 28 ? packet.Data.size() - 4
                                                                                 : packet.Data.size();
        if (concurrent->on_rx(packet.Data.data(), n,
                              static_cast<int8_t>(kRssiFloorDbm + packet.RxAtrib.rssi[0])))
          return;
      }
      forward_received(packet, pipe, session, capture.get(), message);
    });
  });
  if (concurrent) {
    concurrent->start(options->sta_config);
    nekodrop::g_concurrent = concurrent.get();
  }
  if (options->run_for) /* the hardware test: stop as the service would */
    std::thread([seconds = options->run_for] {
      std::this_thread::sleep_for(std::chrono::seconds(seconds));
      g_devourer_should_stop = true;
    }).detach();
'''),
    ('  g_devourer_should_stop = true;' + NL + '  radio->StopRxLoop();' + NL,
     '  if (concurrent) { /* ' + MARK + ': leave the AP first */' + NL +
     '    nekodrop::g_concurrent = nullptr;' + NL +
     '    concurrent->stop();' + NL +
     '  }' + NL +
     '  g_devourer_should_stop = true;' + NL + '  radio->StopRxLoop();' + NL),
]

edit(winawdl / 'radio' / 'winawdl_radio.cpp', RADIO, 'the Concurrent-mode station')
