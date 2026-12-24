The OPENGD77-reborn firmware links two binary codec data sections taken from
the official Radioddity GD-77 firmware version 3.1.1 (the AMBE decoder and
encoder). These files are not included in this repository for licensing
reasons.

To build the firmware you must place these two files in this directory:

  codec_bin_section_1.bin   (15,360 bytes)
  codec_bin_section_2.bin   (176,128 bytes)

They are loaded by firmware/source/dmr_codec/codec_bin.S and placed at the
addresses expected by the linker script. The files are listed in the root
.gitignore so they are never committed accidentally.

If you already have a previous OpenGD77 build tree containing those files,
copy them into this folder before running make. See BUILD.md at the repository
root for build instructions.
