# OPENGD77-reborn

**An open, community continuation of the OpenGD77 firmware for the Radioddity GD-77.**

OpenGD77 was originally created by Kai DG4KLU and developed by Roger VK3KYY,
Daniel F1RMB and many other contributors, and was released under the **GNU
General Public License version 2 (GPL v2)** for DMR handhelds built around the
NXP MK22 MCU, AT1846S RF transceiver and HR-C6000 baseband chip.

The official OpenGD77 project later stopped publishing its source code and
moved new firmware releases to a closed-source download site, but the
original codebase and derivative works remain governed by GPL v2.
`OPENGD77-reborn` continues from the last publicly available GPL v2 source
snapshot under the same license, with the complete corresponding source in
this repository. Our goal is to restore the features that disappeared from
the open codebase and add genuinely useful new ones, with the GD-77 hardware
as the focused target.

## What is in this repository

- Complete GD-77 firmware source (C, NXP K22F SDK drivers, GPL v2).
- Working **cleartext DMR SMS** with on-radio compose/inbox/sent/quick text,
  ACK handling and persistent SPI-flash storage.
- Working **native FM APRS** (Bell 202 AFSK, AX.25 UI, APRS messaging) with
  fixed station position, beacon/message transmit, 1200 baud receive, inbox,
  sent, auto-ACK, background receive and a live monitor — **without GPS and
  without needing a CPS/codeplug APRS field**.
- A real-firmware **GD-77 emulator and radio-style simulator** built on
  Unicorn and Pillow/Tkinter, including a clickable GD-77 front panel with a
  live 128×64 LCD, LEDs, keypad, side keys and PTT.
- Automated regression tests covering boot/UI, SMS, APRS TX/RX, flash storage
  and hardware register paths.
- Linux/macOS Makefile build and Python DFU flashing tool.

![OPENGD77-reborn GD-77 simulator](docs/media/gd77-simulator.png)

## Why `OPENGD77-reborn`?

When the official project moved to closed-source releases, the public GPL tree
stopped receiving the new features and fixes. Instead of treating the last
public snapshot as a museum piece, this fork continues from it in the open:

- **GPL v2 continuity.** The original OpenGD77 was GPL v2 open-source
  firmware. Because that license applies to the original code and its
  derivatives, this continuation stays GPL v2 and publishes its complete
  corresponding source in this repository. Closed-source firmware releases
  cannot replace the open GPL v2 tree.
- **GD-77 only.** Supporting four different handhelds and fifteen languages
  consumed flash and engineering time. This tree targets the Radioddity GD-77
  (TYT MD-760 / GD-77 hardware), is English-only, and uses the recovered space
  for features that actually make a difference on this radio.
- **Restoring open features.** Cleartext DMR SMS, APRS messaging and the
  on-radio messaging UI are available again as source, together with the
  storage and menu plumbing needed to use them without a computer.
- **Native APRS.** FM APRS is implemented directly in the GD-77 firmware:
  AT1846S-based 1200/300 baud AFSK transmit, HR-C6000 FM audio capture over
  I2S, an AX.25/HDLC decoder, message storage, auto-ACK and a monitor screen.
  No external TNC, GPS module or proprietary CPS APRS fields are required.
- **Open testing.** The emulator runs the actual linked firmware (not a
  reimplementation), and the simulator presents it as a physical GD-77 so UI
  changes, SMS and APRS workflows can be tested before touching a radio.

## Feature highlights

### Cleartext DMR SMS

- Compose and send up to 64 ASCII characters through the DMR network in
  clear text (ETSI/TYT-style IP/UDP/TMS PDU framing with CRC32 and checksums).
- On-radio **Send SMS**, **Inbox**, **Quick Text**, **Sent** and **SMS Options**
  menus, with multi-tap text entry and private-call destination selection.
- Receive notifications with the SMS melody, unread tracking, open/reply/delete.
- Optional **Wait for ACK** link-layer confirmation and **In filter: PC** mode.
- 32-message ring and 10 quick-text slots stored persistently in SPI flash
  (`0x90000`–`0x92FFF`), separate from APRS storage.
- HR-C6000 data-burst RX/TX and ACK automation integrated with the timeslot
  state machine.

### Native FM APRS (no GPS)

- Fixed manual position (latitude/longitude), callsign/SSID, comment, symbol,
  path (`DIRECT`, `WIDE1-1`, `WIDE1-1,WIDE2-1`, `WIDE2-1`), baud rate
  (1200/300), auto-beacon interval, background RX and auto-ACK, all editable
  from the radio and stored in EEPROM.
- **Transmit:** Bell 202 1200 baud (1200/2200 Hz) or 300 baud (1600/1800 Hz)
  via the AT1846S tone generator and FTM1 bit clock; beacons and APRS messages
  with message IDs and `ackNN` replies.
- **Receive:** 1200 baud AFSK/AX.25 UI decoding from the HR-C6000 FM receive
  stream captured over I2S, with fixed-point 9-sample squared-energy
  quadrature correlators, ten tone-twist slicers, centre-of-bit DPLL, NRZI,
  HDLC deframing and CRC-16/X.25.
- **Messaging:** Inbox/Sent rings (`0x94000`–`0x95FFF`), notifications,
  reply, delete, auto-ACK for messages containing `{id`, and deduplication of
  digipeated copies.
- **Monitor:** last eight decoded frames in TNC2 form with coordinate
  decoding (uncompressed/compressed and third-party unwrapping), plus live
  receiver diagnostics and switchable SAI/DMA/HR-C6000 register pages (`*`).
- Pauses automatically for beeps, voice prompts, normal transmissions and DMR
  mode, and resumes afterwards; holds off RX power saving while listening.

### GD-77 hardware and audio fixes

- **HR-C6000 FM receive over I2S:** explicit I2S master/clock setup
  (`0x22=0x86`, `0x2F=0x0B`, `0x32=0x02`, `0x33=0xFF`), proper PTC5 audio
  routing and HR-C6000 register save/restore so DMR returns cleanly.
- **eDMA reliability:** 4-byte aligned I2S RX buffers, safe ping-pong re-arm
  order, and RX DMA mux/error/HALT recovery before arming. (The previous
  odd-address buffer triggered an eDMA destination-address error and halted
  DMA while the SAI FIFO overflowed.)
- **Demodulator robustness:** replaced the fragile 7-sample L1 envelope
  detector with 9-sample squared-energy correlators, centre-of-bit DPLL, and
  ten slicers covering de-emphasis/discriminator tilt.
- Private-call flag consistency in the VFO path and related UI fixes.

### GD-77 radio simulator and firmware emulator

- `emulator/gd77_emulator.py` models the MK22F Cortex-M4F, SVC/PendSV/SysTick,
  NVIC, PIT0, GPIO/PORT interrupts, HR-C6000 pages, AT1846S register/tone
  writes, FTM1 AFSK timing, EEPROM, SPI flash, UC1701 display buffer and the
  I2S RX/TX paths. It executes the real `firmware.bin`/`firmware.axf`.
- `emulator/gd77_sms.py` and `emulator/gd77_aprs.py` provide SMS burst
  encoding/decoding and AX.25/Bell 202 AFSK synthesis/injection helpers.
- `emulator/gd77_gui.py` + `emulator/gd77_art.py` render a realistic GD-77
  handheld with procedurally generated artwork, a live recessed 128×64 LCD,
  status LEDs, the complete keypad, side PTT/SK1/SK2 buttons and the orange
  top key. Keys and buttons are clickable and keyboard-driven; the LCD is the
  actual firmware screen buffer, and LEDs reflect the real firmware GPIO state.
- `emulator/test_emulator.py` runs 12 end-to-end regression tests against the
  real firmware.

### Cleaner build and repository

- GD-77-only Makefile with Linux/macOS `bin2sgl` selection and object/header
  dependency handling.
- Removed non-GD-77 platform code, unused language tables, old Windows/.NET
  binaries, duplicate firmware loaders, obsolete bootloader patches, stale
  PDF/Chinese guides and large reference datasheets.
- The firmware source remains GPL v2; codec binary sections from the official
  Radioddity firmware are kept out of the source tree for licensing reasons
  (see **Building** below).

## Running the simulator

The simulator needs the linked firmware artifacts in
`firmware/build/bin/` (see **Building**).

```sh
python3 -m venv /tmp/emuvenv
/tmp/emuvenv/bin/pip install -r emulator/requirements.txt
# On Debian/Ubuntu also install python3-tk if it is not already present:
# sudo apt install python3-tk

/tmp/emuvenv/bin/python emulator/gd77_gui.py
```

The default simulator profile starts on an analog **144.800 MHz APRS** VFO
with callsign `N0CALL-7`, ready to open the APRS menu or inject a packet from
Python. The GUI lets you:

- click any keypad key, green/red menu keys, arrows, side PTT/SK1/SK2 and the
  orange top key;
- hold **PTT** with mouse-down or Space;
- use arrow keys, Enter (Green), Esc (Red), digits, `*`, `#`, F1/F2/F3 and
  Space from the keyboard;
- use the mouse wheel for UP/DOWN (channel/frequency/knob-like navigation);
- watch the live LCD and real red/green LED state;
- save a composed PNG of the radio via **Save screen** (written to your
  system temp directory as `gd77_simulator_*.png`).

For the headless/firmware-only emulator:

```sh
/tmp/emuvenv/bin/python emulator/gd77_emulator.py --mode vfo --screenshot /tmp/gd77_vfo.png
/tmp/emuvenv/bin/python emulator/test_emulator.py -v
```

See [`emulator/README.md`](emulator/README.md) for the scripting API, test
descriptions and hardware model details.

## Building

### Prerequisites

- An ARM GNU toolchain (`arm-none-eabi-gcc`), for example the PlatformIO
  package used on the GD-77 build, or MCUXpresso's GCC.
- GNU `make` and Python 3.
- The two codec data sections in `firmware/linkerdata/`:
  - `codec_bin_section_1.bin`
  - `codec_bin_section_2.bin`

  These sections are extracted from the official Radioddity GD-77 firmware
  v3.1.1 and contain the AMBE codec binaries. They are **not included** in this
  repository for intellectual-property reasons. See
  [`BUILD.md`](BUILD.md) and `firmware/linkerdata/readme.txt`.

### Build command

```sh
rm -rf firmware/build && mkdir -p firmware/build
cd firmware/build
PATH="$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin:$PATH" \
  make -f ../Makefile -j"$(nproc)" RADIO=GD77
```

Outputs (in `firmware/build/bin/`):

- `firmware.bin` — raw linked firmware
- `OpenGD77.sgl` — encrypted SGL image for the GD-77 bootloader / DFU loader

### Flash

Put the GD-77 into DFU mode (details in the user guide), then:

```sh
python3 tools/Python/FirmwareLoader/gd-77_firmware_loader.py \
  -m GD-77 -f firmware/build/bin/OpenGD77.sgl
```

On Linux the udev rules in `Linux/etc/udev/rules.d/` may be useful for
non-root DFU access.

## Documentation

- [`docs/OpenGD77_User_Guide.md`](docs/OpenGD77_User_Guide.md) — complete
  GD-77 user guide, including the **SMS** and **APRS** sections and APRS
  monitor diagnostics.
- [`emulator/README.md`](emulator/README.md) — emulator/simulator API, test
  suite and limitations.
- [`BUILD.md`](BUILD.md) — detailed build and codec-section notes.

## Credits

`OPENGD77-reborn` is maintained by **Vasilis Ieropoulos (Slayingripper)**, who
contributed the cleartext DMR SMS engine, native FM APRS (TX/RX, messaging and
monitor), the GD-77 hardware/I2S/DMA reliability fixes, the Unicorn firmware
emulator and radio-style simulator, repository cleanup and the GPL v2 open
continuation.

It builds on the work of the original OpenGD77 community:

- Originally conceived by **Kai DG4KLU**.
- Further development by **Roger VK3KYY / G4KYF**, **Daniel F1RMB**,
  **Alex DL4LEX**, **Colin G4EML** and many others.
- RD-5R initial development by **EW1ADG**.
- RF hardware and memory-map research by **Jason VK7ZJA**.
- Requirements coordination for blind and visually impaired operators by
  **Ian DJ0HF**.
- Translation contributors: CT4TX, CT1HSN, DG3GSP, DL4LEX, EA3IGM, EA5SW,
  EB3AM, EA3BIL, F1CXG, F1RMB, IU4LEG, IZ2EIB, JE4SMQ, OH1E, OK2HAD, ON7LDS,
  OZ1MAX, PU4RON, SQ7PTE, TA5AYX and others.

The DMR SMS and native APRS engines, the GD-77 simulator and the cleanup/
continuation work in this repository are maintained as part of
`OPENGD77-reborn`.

## License and codec note

The original OpenGD77 was released under the **GNU General Public License,
version 2**, and `OPENGD77-reborn` is distributed under the same **GPL v2**
license (see [`LICENCE`](LICENCE)); it is intended for amateur radio and
educational use. The complete source for this project and its releases is
published in this repository, together with the build scripts needed to
reproduce the firmware.

The source tree does **not** include the proprietary AMBE codec binary
sections extracted from Radioddity's official firmware. To build a complete
flashable image, provide those two files yourself as described in
[`BUILD.md`](BUILD.md). Prebuilt release firmware, if distributed, contains
those official codec sections and is offered as a convenience for GD-77
owners; check that your use complies with the applicable firmware/codec terms.
