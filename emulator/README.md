# OPENGD77-reborn GD-77 Emulator & Radio Simulator

GD-77 (`PLATFORM_GD77`) firmware emulator built on
[Unicorn](https://www.unicorn-engine.org/). It runs the real linked firmware
(`firmware/build/bin/firmware.bin` + symbols from `firmware.axf`) and models
the MK22F51212 core plus just enough GD-77 hardware to exercise the UI, the
DMR SMS engine and the native FM APRS engine (AX.25/AFSK TX and RX, APRS
messaging) before flashing hardware.

The project includes both a headless emulator for scripting/CI and a
clickable, radio-style **GD-77 simulator GUI** that looks and behaves like a
real handheld.

The emulator is intended for firmware logic/protocol regression testing. It is
not cycle-accurate and does not emulate RF, audio, USB, or real DMR air timing.

## Quick start

Build the GD-77 firmware first (requires the codec data files
`firmware/linkerdata/codec_bin_section_1.bin` and
`codec_bin_section_2.bin`, see `BUILD.md`):

```sh
rm -rf firmware/build && mkdir -p firmware/build
cd firmware/build
PATH="$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin:$PATH" \
  make -f ../Makefile -j$(nproc) RADIO=GD77
cd ../..
```

Install Python dependencies (a virtualenv is recommended):

```sh
python3 -m venv /tmp/emuvenv
/tmp/emuvenv/bin/pip install -r emulator/requirements.txt
```

Boot the firmware through the splash screen to the VFO screen and save a PNG
screenshot:

```sh
/tmp/emuvenv/bin/python emulator/gd77_emulator.py \
  --mode vfo --screenshot /tmp/gd77_vfo.png
```

Useful CLI options:

- `--mode vfo` auto-dismisses the splash with RED; `--mode splash` leaves it up.
- `--slot-period-ms 30` is realistic DMR TDMA timing; tests use `2` to run faster.
- `--dmr-id` / `--pc-id` change the synthetic user ID and private-call contact.
- `--eeprom FILE` / `--spi-flash FILE` load raw 64 KiB EEPROM / 1 MiB SPI-flash images.
- `--screenshot FILE` writes the 128x64 UC1701 screen; `--no-ascii` disables the ASCII dump.
- `--verbose` logs exception entries, EEPROM accesses, etc.

## Interactive radio simulator GUI

A Tkinter GUI with procedurally rendered GD-77 hardware artwork is included
(needs the system `python3-tk` package plus Pillow from `requirements.txt`):

![GD-77 simulator](../docs/media/gd77-simulator.png)

```sh
/tmp/emuvenv/bin/python emulator/gd77_gui.py
```

The simulator renders the physical GD-77 front panel: top antenna, volume
knob, status LEDs, brand plate, twin speaker grilles, a recessed 128×64 LCD
driven by the real firmware screen buffer, the navigation/numeric keypad, and
the side PTT/SK1/SK2 keys plus the orange top key. The red/green LEDs follow
the firmware's real `LEDsState` output and the current TX state.

It starts on an analog **144.800 MHz APRS** VFO with callsign `N0CALL-7` by
default, so you can go straight to **Menu → APRS** and try beacon/message
send, monitor, settings and the diagnostics pages. Controls:

- Click keys; press and hold PTT/SK1/SK2/orange for side buttons.
- Keyboard: arrow keys = UP/DOWN/LEFT/RIGHT; Enter or G = GREEN; Esc or R =
  RED; `0`–`9`, `*` = STAR, `#` = HASH; F1 = SK1, F2 = SK2, F3 = ORANGE;
  Space = PTT (hold).
- Mouse wheel over the radio = UP/DOWN (channel/frequency/knob-like
  navigation).
- **Save screen** composes the current radio image to the system temp
  directory as `gd77_simulator_*.png`.
- Use `--mode splash` to stay on the boot screen, `--instructions N` to lower
  the per-slice instruction budget for a faster (less rigorous) GUI, or
  `--dmr-id` / `--pc-id` / `--eeprom` / `--spi-flash` to customize the
  fixture.

The GUI runs the emulator in a background worker thread so the window stays
responsive; key presses and button holds use the same emulator key-debounce
and GPIO paths as the automated tests. The artwork lives in
`emulator/gd77_art.py` and is generated with Pillow at startup, so there are
no large binary image assets to maintain.

## Automated tests

```sh
/tmp/emuvenv/bin/python emulator/test_emulator.py -v
```

The suite takes roughly 2–2.5 minutes on a normal desktop. It currently verifies:

1. **Boot and VFO UI** — real firmware boots through FreeRTOS/scheduler, settings
   and codeplug loading, splash screen, UC1701 rendering, and lands on the VFO
   screen with the correct DMR ID and private-call destination.
2. **SMS options** — options menu toggles `smsAckWait` / `smsInFilter` and
   persists them to the synthetic EEPROM.
3. **Send SMS from the UI** — Quick Text opens a prefilled compose screen; GREEN
   sends. The emulator captures every HR-C6000 transmit burst and the test
   verifies:
   - 6 CSBK preambles, 1 data header, and the expected number of rate 1/2 blocks;
   - header CRC, PDU CRC32, IPv4/UDP checksums, TMS text, source and destination;
   - the Sent record is stored in SPI flash and its UNSENT flag is cleared only
     once the transmit state machine finishes.
4. **Receive SMS** — injects a valid synthetic over-air SMS through the HR-C6000
   register/IRQ interface; verifies SPI-flash Inbox storage, unread flag,
   on-screen notification, dismissing with RED, Inbox listing, opening marks the
   message read, and HASH deletes it.
5. **ACK wait** — sends with `smsAckWait=1` (header request-ACK bit set), checks
   the record stays UNSENT while waiting, injects a link-layer Response header
   from the peer, and verifies the sent record is confirmed after the grace
   period.
6. **Incoming PC filter** — with `smsInFilter=PC`, a private message is stored
   while a group message is discarded.
7. **APRS settings UI** — edits callsign, SSID, latitude, longitude and option
   toggles through the real settings menus/editors, checks the packed APRS
   settings bytes in EEPROM, including long-LEFT coordinate clearing.
8. **APRS beacon TX (1200 baud)** — sends a beacon from the APRS menu; decodes
   the NRZI/bit-stuffed `txBits` frame and checks AX.25 FCS, source/SSID,
   path, fixed position/comment, 1200/2200 Hz AT1846 tone writes, key-up and
   return to analog RX/MIC path.
9. **APRS 300 baud TX / abort** — checks 1600/1800 Hz tones, the FTM1
   bit period, valid frame assembly and `aprsAbort()` unkey/cleanup.
10. **APRS message TX + ACK** — types a peer and message through the 3-stage
    compose UI, checks the `:ADDRESSEE:text{NN` AX.25 frame, Sent storage, and
    sets the ACK flag from an injected `ackNN` frame (exercises the NOR-flash
    sector rewrite needed for 0->1 flag bits).
11. **APRS receive / auto-ACK / inbox** — injects a 1200 baud AFSK message
    through the I2S RX callback, checks notification, SPI-flash storage and
    unread state, auto-ACK frame (accelerating the 1.5 s ack timer), capture
    release during TX, Inbox read/reply/delete, and multi-tap alpha cleanup.
12. **APRS monitor / FM RX capture** — injects a twisted/noisy position frame
    and checks decoded history/coordinates and duplicate suppression, slot
    0-only and slot 1-only decoding with the diagnostics counters, plus
    HR-C6000 FM register programming/restore (including `0x22=0x86` I2S
    master mode and the 8 kHz `0x2F`/`0x32`/`0x33` clock setup), the hardware
    diagnostic snapshot, the aligned eDMA destination-buffer assertion and
    the PTC5 audio-switch route when switching to DMR and back. The same
    decoder was also validated against harsher synthetic audio matching
    hardware levels before the on-air GD-77 smoke test.

## Scripting API

```python
import sys
sys.path.insert(0, "emulator")
import gd77_emulator as g
import gd77_sms as sms
import gd77_aprs as aprs

emu = g.GD77Emulator(
    "firmware/build/bin/firmware.bin",
    "firmware/build/bin/firmware.axf",
    eeprom=g.make_default_eeprom(analog_vfo=True, callsign="N0CALL",
                                 aprs_call="N0CALL", aprs_ssid=7),
    spi_flash=g.make_full_spi_flash(quicktext=(0, "Test", "Hello from GD77")),
    slot_period_ms=2.0,
)

assert emu.boot_to_ui()          # dismiss splash with RED, reach VFO
assert emu.goto_sms_menu()       # GREEN, DOWN x5, GREEN (DMR SMS)

emu.press_key("green")           # Main menu etc. (see goto_sms_menu)
emu.save_screenshot("/tmp/screen.png")
print(emu.get_menu_stack())      # e.g. [2, 4, 32]
print(emu.get_screen_buffer())   # raw 1024-byte UC1701 page buffer
print(emu.get_sms_records())     # parsed ring-buffer records
print(emu.get_aprs_records())    # parsed APRS message records (0x94000 ring)
print(emu.get_aprs_rx_history()) # decoded monitor frames/positions
```

Key names accepted by `set_key()` / `press_key()`: `0`–`9`, `*` (`star`),
`#` (`hash`), `up`, `down`, `left`, `right`, `green`, `red`. Buttons can be
driven with `set_button("ptt"|"orange"|"sk1"|"sk2", bool)`.

For receive testing, `inject_rx_sms(text, src, dst=...)` builds a cleartext
PDU using the same ETSI/TYT framing as the firmware and feeds header/rate 1/2
bursts through the emulated HR-C6000 SYS interrupt. Low-level helpers
`inject_rx_data_bursts()` and `inject_rx_sms()` return once each burst is
consumed. Bursts transmitted by the firmware are recorded in `emu.tx_bursts`;
`gd77_sms.decode_tx_bursts()` validates CRC and reassembles the text.

For APRS, `gd77_aprs.py` provides AX.25 frame builders/parser, CRC-16/X.25,
NRZI encoding/decoding and Bell 202 AFSK synthesis. `emu.inject_aprs_frame()`
feeds AFSK through the emulated I2S RX callback (the firmware capture must be
armed, i.e. `emu.i2s_rx_addr` non-zero — open APRS Monitor or enable background
RX). `inject_aprs_frame(..., slot=None|0|1)` and `inject_aprs_audio(...,
slot=...)` can put the audio on both I2S slots or only one;
`emu.get_aprs_rx_diag()` returns the firmware monitor counters plus the
sampled SAI/DMA registers (`saiRcsr`, `saiRcr3`, `saiRfr`, `dmaErq`, `dmaCsr`,
`dmaCiter`, `dmaCr`, `dmaErr`, `dmaEs`, `dmaHrs`, `dmaMuxCfg`, `dmaAttr`,
`dmaNbytes`, `simScgc`) and packed HR-C6000 diagnostics (`hrcI2s`, `hrcAudio`,
`hrcMisc`).
`emu.decode_aprs_tx_frame()` decodes the last frame built in firmware
`txBits`; `emu.at1846_tone_log` records `(virtual_us, tone_reg_value)` writes
for checking 1200/2200 or 1600/1800 Hz keying. `make_default_eeprom()` accepts
APRS fixture keywords: `analog_vfo`, `aprs_call`, `aprs_ssid`, `aprs_comment`,
`aprs_lat_e6`, `aprs_lon_e6`, `aprs_pos_valid`, `aprs_path_mode`,
`aprs_bg_rx`, `aprs_auto_beacon`, `aprs_baud300`, `aprs_auto_ack`,
`aprs_interval_min`.

## What is modelled

- **CPU / RTOS** — Unicorn Cortex-M4 model with manual M-profile exception
  entry/return, EXC_RETURN, MSP/PSP, lazy FPU extended frames, PRIMASK/BASEPRI,
  NVIC enable/pending/priorities, SVC, PendSV, SysTick, and PIT0.
- **Virtual time** — one emulation slice is 100 µs (800 instructions by
  default): PIT0 fires every 100 µs and SysTick every 1 ms, so FreeRTOS delays
  and firmware `fw_millis()` timers run without wall-clock sleep. A DMR timeslot
  event fires every `slot_period_ms`.
- **GPIO/PORT** — GPIO A–E input/output registers for buttons, keypad scan,
  power switch (`PA13=0` = on), and PORTC pin interrupt flags (`ISFR`, W1C) for
  HR-C6000 SYS/RX/TX/TS events. Keypad scan itself is injected at
  `keyboardRead()` so key debounce and the firmware keyboard state machine run.
- **HR-C6000** — register/page model for SPI pages 1–4, TX burst capture when
  reg `0x41` bit 7 arms a transmission, TS/SYS/TX PORTC interrupts, timecode and
  colour-code register `0x52`, and register-level RX burst injection. RX
  payload goes into page 2 and regs `0x51/0x5F/0x82` exactly as read by
  `HR-C6000.c`.
- **EEPROM / SPI flash** — real firmware code paths read/write a 64 KiB EEPROM
  and 1 MiB SPI flash buffer through `EEPROM_Read/Write` and `SPI_Flash_*` hooks.
  Flash page-program is NOR-ANDed, sector erase fills `0xFF`.
- **UC1701 display** — `screenBuf` is kept by the real UI code; `ucRenderRows`
  is stubbed. Screenshots render the 128x64 page buffer.
- **FTM1 / AT1846S / I2S APRS path** — FTM1 models the 1200/300 baud AFSK bit
  timer (prescaler, MOD, overflow interrupt); AT1846S writes to the tone
  register `0x35` are recorded in `emu.at1846_tone_log`; HR-C6000 FM RX
  register changes (`0x10`, `0x26`, `0x34`, `0x36`, `0x60`, `0x81`, `0x85`,
  `0xE0`, `0x22`, `0x2F`, `0x32`, `0x33`) are observable in
  `emu.hrc_page4`, and `I2STransferReceive()` arms the buffer used by the RX
  audio injection helpers. The simulator's shell/key/LCD renderer is in
  `gd77_art.py`.
- **Clocks / ADC / DAC / USB / codec** — ADC returns safe values (battery
  voltage = 80 ≈ 8.0 V, temperature, VOX 0); the K22F clock tree reports the
  real HSRUN/RUN/VLPR frequencies and follows `clockManagerSetRunMode()`. The
  AMBE codec routines are stubbed out because voice audio is not tested.

## Synthetic fixture layout

Unless you pass raw `--eeprom`/`--spi-flash` images, the emulator creates:

- **EEPROM**
  - callsign at `0x00E0`, BCD DMR ID at `0x00E8` (default 1234567);
  - VFO A / VFO B channel records at `0x7590` / `0x75C8` (VFO A = digital
    438.50000 MHz, PC contact index 1);
  - `settingsStruct_t` at `0x6000` (140 bytes) with valid magic `0x475C` and
    `BIT_SETTINGS_UPDATED` cleared so the boot "Settings update" box is skipped;
    the packed APRS settings block starts at offset 0x54 (`callsign[7]`,
    `comment[33]`, `latE6`, `lonE6`, `ssid`, `pathMode`, `symbol`, `flags`,
    `beaconIntervalMin`);
  - VFO A as an analog 144.800 MHz simplex channel when
    `make_default_eeprom(analog_vfo=True)` is used (VFO B stays digital);
  - empty zone/channel in-use tables.
- **SPI flash**
  - calibration marker `A0 0F C0 12 A0 0F C0 12` at `0xF000` plus a benign
    calibration table, with a copy at `0x8F000`;
  - Contact #1 = private call `PC TEST` with ID 1234568 at `0x87620`;
  - RX group in-use cache zeroed at `0x8D620` so the VFO channel's direct
    contact is used;
  - optional Quick Text #0 (`Test` / `Hello from GD77`) at `0x92000`;
  - APRS message ring at `0x94000` (32 × 256-byte pages, magic `PRM1`) when
    APRS messages are sent/received.

## Emulator limitations / hardware caveat

- No RF modulator/demodulator, DMR burst timing accuracy, RSSI/noise, analog
  audio path, codec, LCD controller commands, USB/CPS, watchdog reset, or flash
  programming of the MK22 itself are modelled.
- APRS RX is tested by injecting synthesized 8 kHz PCM samples at the I2S RX
  callback and checking the HR-C6000 register setup. The full I2S/DMA/FM
  audio receive path and the 1200 baud decoder were also confirmed on a real
  GD-77 receiving on-air APRS packets. APRS TX checks the tone register
  sequence and frame bits, not RF deviation.
- Virtual time is instruction-slice based, not cycle accurate. The 2 ms timeslot
  used in tests is intentionally accelerated; use `--slot-period-ms 30` for
  closer DMR slot pacing.
- Calibration/codeplug data are synthetic; only the paths exercised by the
  tests are populated.
- Results prove firmware logic, UI state machines, storage, and PDU/burst
  framing. They do **not** replace a final on-hardware smoke test for RF,
  audio, current consumption, or external flash/codec behavior.

## Firmware issue found by the emulator

The VFO path in `firmware/source/user_interface/uiVFOMode.c` was setting
`trxTalkGroupOrPcId` from the selected contact without applying
`PC_CALL_FLAG << 24` when the contact was a private call (the channel-mode and
`updateTrxID()` paths did set it). That made SMS reject a PC destination on the
initial VFO screen until another action refreshed the ID. The VFO load path and
channel-detail display were fixed to set the PC flag consistently.
