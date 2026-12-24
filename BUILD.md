# Building OPENGD77-reborn for the GD-77

This tree is built as a normal command-line project with the ARM GNU
toolchain and GNU make. The old MCUXpresso IDE project files and the
multi-radio build configurations are intentionally not used here.

## 1. Toolchain

You need:

- `arm-none-eabi-gcc` (Cortex-M4, hard-float ABI). For example, the PlatformIO
  package is usually at
  `$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin`.
- GNU `make`, `git` and Python 3.
- Optional for flashing: Python with the requirements used by
  `tools/Python/FirmwareLoader/gd-77_firmware_loader.py`.
- Optional for the simulator/tests: Python 3 with
  `pip install -r emulator/requirements.txt`, plus `python3-tk` on Linux.

Add the toolchain `bin` directory to `PATH` before building.

## 2. Codec data sections (required, not in this repository)

The firmware links two binary sections containing the DMR AMBE codec taken
from the official Radioddity GD-77 firmware v3.1.1. They cannot be
redistributed in the source repository for licensing reasons.

Place these two files in `firmware/linkerdata/`:

- `codec_bin_section_1.bin` — 15,360 bytes
- `codec_bin_section_2.bin` — 176,128 bytes

If you have a previous build tree or obtained them from the official
firmware/extraction process, copy them into `firmware/linkerdata/`. They are
listed in `.gitignore` and will not be committed.

See `firmware/linkerdata/readme.txt` for the expected layout.

## 3. Build

From the repository root:

```sh
rm -rf firmware/build && mkdir -p firmware/build
cd firmware/build
PATH="$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin:$PATH" \
  make -f ../Makefile -j"$(nproc)" RADIO=GD77
```

Only `RADIO=GD77` is supported by this firmware tree. The build produces:

- `firmware/build/bin/firmware.bin` — raw linked binary
- `firmware/build/bin/firmware.axf` — ELF with symbols (used by the emulator)
- `firmware/build/bin/OpenGD77.sgl` — flashable SGL image

The Makefile uses `firmware/tools/bin2sgl.Linux` or `bin2sgl.Darwin`,
depending on the host OS.

## 4. Flash the GD-77

Put the radio into DFU/download mode (see the user guide) and run:

```sh
python3 tools/Python/FirmwareLoader/gd-77_firmware_loader.py \
  -m GD-77 -f firmware/build/bin/OpenGD77.sgl
```

On Linux you may need the udev rules under `Linux/etc/udev/rules.d/` for
non-root USB access to the radio (`15a2:0073`).

## 5. Emulator and tests

With the firmware built:

```sh
python3 -m venv /tmp/emuvenv
/tmp/emuvenv/bin/pip install -r emulator/requirements.txt
/tmp/emuvenv/bin/python emulator/test_emulator.py -v
/tmp/emuvenv/bin/python emulator/gd77_gui.py
```

The emulator tests take roughly 2–2.5 minutes and run the real linked
firmware through UI, SMS and APRS scenarios. See `emulator/README.md`.
