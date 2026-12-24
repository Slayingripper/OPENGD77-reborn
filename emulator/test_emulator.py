#!/usr/bin/env python3
"""
Integration tests for the GD-77 OpenGD77 firmware emulator.

Run with:
    /tmp/emuvenv/bin/python emulator/test_emulator.py -v
(or any Python environment with unicorn installed).
"""
from __future__ import annotations

import os
import struct
import sys
import tempfile
import time
import unittest
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))

import gd77_emulator as emu_mod
import gd77_sms as sms
import gd77_aprs as aprs

FW_BIN = str(ROOT / "firmware/build/bin/firmware.bin")
FW_AXF = str(ROOT / "firmware/build/bin/firmware.axf")

# menuSystem.h enum values used by the tests (keep in sync with firmware)
MENU_MAIN_MENU = 4
MENU_SMS_MENU = 32
MENU_SMS_COMPOSE = 33
MENU_SMS_INBOX = 34
MENU_SMS_MESSAGE = 36
MENU_SMS_QUICKTEXT = 37
MENU_SMS_OPTIONS = 39
UI_VFO_MODE = 2
UI_MESSAGE_BOX = 31
PC_CALL_FLAG = 0x03

# APRS menu numbers / storage flags (firmware aprs.h / menuSystem.h)
MENU_APRS_MENU = 40
MENU_APRS_BEACON = 41
MENU_APRS_COMPOSE = 42
MENU_APRS_INBOX = 43
MENU_APRS_SENT = 44
MENU_APRS_MESSAGE = 45
MENU_APRS_MONITOR = 46
MENU_APRS_SETTINGS = 47
MENU_APRS_TEXTEDIT = 48
MENU_APRS_COORDEDIT = 49
APRS_TX_OK = 0
APRS_TX_FAILED = 10

MY_ID = 1234567
PC_ID = 1234568
REMOTE_ID = 7654321


def new_emulator(eeprom=None, spi_flash=None, slot_period_ms=2.0, verbose=False):
    if eeprom is None:
        eeprom = emu_mod.make_default_eeprom(dmr_id=MY_ID)
    if spi_flash is None:
        spi_flash = emu_mod.make_full_spi_flash(pc_dest=PC_ID)
    return emu_mod.GD77Emulator(FW_BIN, FW_AXF, eeprom=eeprom, spi_flash=spi_flash,
                                slot_period_ms=slot_period_ms, verbose=verbose)


def boot_and_open_quicktext(emu, text="Hello from GD77"):
    assert emu.boot_to_ui(), emu.cpu_summary()
    assert emu.goto_sms_menu(), emu.cpu_summary()
    # SMS menu list: Send SMS(0), Inbox(1), Quick Text(2), Sent(3), Options(4)
    emu.press_key("down")
    emu.press_key("down")
    emu.press_key("green")   # enter Quick Text list
    assert emu.get_menu_stack()[-1] == MENU_SMS_QUICKTEXT, emu.get_menu_stack()
    emu.press_key("green")   # prefill compose from slot 0
    assert emu.get_menu_stack()[-1] == MENU_SMS_COMPOSE, emu.get_menu_stack()


def wait_until(emu, predicate, timeout_ms=2000.0, step_ms=5.0):
    elapsed = 0.0
    while elapsed <= timeout_ms and not emu.halted:
        if predicate():
            return True
        emu.run_ms(step_ms)
        elapsed += step_ms
    return bool(predicate())


# Multi-tap keypad alpha map: (key, number of presses) for the first page of
# each key (keypadAlphaMap[] in firmware/source/io/keyboard.c).
KEYPAD_ALPHA = {
    "0": ("0", 1), "1": ("1", 1), "2": ("2", 4), "3": ("3", 4), "4": ("4", 4),
    "5": ("5", 4), "6": ("6", 4), "7": ("7", 5), "8": ("8", 4), "9": ("9", 5),
    "A": ("2", 5), "B": ("2", 6), "C": ("2", 7), "D": ("3", 4), "E": ("3", 5),
    "F": ("3", 6), "G": ("4", 5), "H": ("4", 6), "I": ("4", 7), "J": ("5", 5),
    "K": ("5", 6), "L": ("5", 7), "M": ("6", 5), "N": ("6", 6), "O": ("6", 7),
    "P": ("7", 6), "Q": ("7", 7), "R": ("7", 8), "S": ("7", 9), "T": ("8", 5),
    "U": ("8", 6), "V": ("8", 7), "W": ("9", 6), "X": ("9", 7), "Y": ("9", 8),
    "Z": ("9", 9),
}


def type_keypad_text(emu, text):
    """Type ASCII text through the multi-tap keypad editor.

    The firmware commits a pending multi-tap character after one second of
    virtual time.  Tests set the PIT timeout counter to 1 tick instead of
    spending a full virtual second per character; the keyboard state machine,
    preview buffer update and commit path are still the real firmware ones.
    """
    for ch in text:
        key, presses = KEYPAD_ALPHA[ch]
        for _ in range(presses):
            emu.press_key(key)
        emu.write_symbol("timer_keypad_timeout", 1, 4)
        emu.run_ms(2)


def long_press_key(emu, key, hold_ms=700.0):
    emu.set_key(None)
    emu.run_ms(2.0)
    emu.set_key(key)
    emu.run_ms(hold_ms)
    emu.set_key(None)
    emu.run_ms(10.0)


def open_aprs_menu(emu):
    assert emu.get_menu_stack()[0] in (UI_VFO_MODE, 3)
    emu.press_key("green")       # main menu
    emu.press_key("up")          # APRS is the last main-menu entry
    emu.press_key("green")
    assert emu.get_menu_stack()[-1] == MENU_APRS_MENU, emu.get_menu_stack()


def open_aprs_item(emu, index):
    open_aprs_menu(emu)
    for _ in range(index):
        emu.press_key("down")
    emu.press_key("green")


class GD77EmulatorTests(unittest.TestCase):
    maxDiff = None

    def test_01_boot_and_vfo_ui(self):
        emu = new_emulator()
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())
        self.assertFalse(emu.halted, emu.cpu_summary())
        self.assertEqual(emu.get_menu_stack(), [UI_VFO_MODE])
        self.assertGreater(sum(1 for b in emu.get_screen_buffer() if b), 100)
        self.assertEqual(emu.read_symbol("trxDMRID"), MY_ID)
        # The VFO's direct contact is a private call; the firmware must expose
        # it with PC_CALL_FLAG set so SMS can address it.
        self.assertEqual(emu.read_symbol("trxTalkGroupOrPcId"),
                         (PC_CALL_FLAG << 24) | PC_ID)
        self.assertEqual(emu.read_symbol("currentMode"), 2)  # RADIO_MODE_DIGITAL
        # Persisted quick-text fixture is visible through the firmware mapping.
        flash = emu_mod.make_full_spi_flash(pc_dest=PC_ID,
                                            quicktext=(0, "Test", "Hello from GD77"))
        self.assertEqual(emu_mod.sms_util.parse_quicktext_records(flash)[0]["text"],
                         "Hello from GD77")
        if emu_mod.Image is not None:
            with tempfile.TemporaryDirectory() as td:
                p = os.path.join(td, "vfo.png")
                emu.save_screenshot(p)
                self.assertGreater(os.path.getsize(p), 0)

    def test_02_sms_options_toggle_persists(self):
        emu = new_emulator()
        self.assertTrue(emu.boot_to_ui())
        self.assertTrue(emu.goto_sms_menu())
        for _ in range(4):
            emu.press_key("down")
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_SMS_OPTIONS)
        # Toggle Wait ACK on
        emu.press_key("right")
        self.assertEqual(emu.eeprom[0x6000 + 82], 1)
        # Down to Incoming PC filter and toggle it on, then off
        emu.press_key("down")
        emu.press_key("right")
        self.assertEqual(emu.eeprom[0x6000 + 83], 1)
        emu.press_key("left")
        self.assertEqual(emu.eeprom[0x6000 + 83], 0)
        # Back to SMS menu
        emu.press_key("red")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_SMS_MENU)

    def test_03_send_sms_via_ui_and_check_dmr_bursts(self):
        text = "Hello from GD77"
        eeprom = emu_mod.make_default_eeprom(dmr_id=MY_ID)
        flash = emu_mod.make_full_spi_flash(pc_dest=PC_ID, quicktext=(0, "Test", text))
        emu = new_emulator(eeprom=eeprom, spi_flash=flash)
        boot_and_open_quicktext(emu, text)
        emu.press_key("green")  # send
        self.assertEqual(emu.read_symbol("trxTransmissionEnabled", 1), 1)
        self.assertTrue(wait_until(
            emu,
            lambda: bool(emu.get_sms_records()) and
                    not (emu.get_sms_records()[0]["flags"] & sms.SMS_FLAG_UNSENT),
            timeout_ms=1500.0), f"{emu.cpu_summary()} records={emu.get_sms_records()}")
        self.assertEqual(emu.read_symbol("trxTransmissionEnabled", 1), 0)
        self.assertEqual(emu.read_symbol("trxIsTransmitting", 1), 0)

        recs = emu.get_sms_records()
        self.assertEqual(len(recs), 1)
        rec = recs[0]
        self.assertEqual(rec["seq"], 1)
        self.assertEqual(rec["src"], MY_ID)
        self.assertEqual(rec["dst"], PC_ID)
        self.assertEqual(rec["flags"], sms.SMS_FLAG_LIVE | sms.SMS_FLAG_OUTGOING)
        self.assertEqual(rec["text"], text)
        self.assertEqual(rec["len"], len(text))

        expected_blocks, _, _ = sms.build_tx_pdu(text, MY_ID, PC_ID)
        self.assertEqual(len(emu.tx_bursts), sms.DMR_SMS_TX_PREAMBLE + 1 + expected_blocks)
        kinds = Counter(b["data_type"] for b in emu.tx_bursts)
        self.assertEqual(kinds, {0x30: sms.DMR_SMS_TX_PREAMBLE, 0x60: 1, 0x70: expected_blocks})
        decoded = sms.decode_tx_bursts(emu.tx_bursts)
        self.assertEqual(decoded["text"], text)
        self.assertEqual(decoded["src"], MY_ID)
        self.assertEqual(decoded["dst"], PC_ID)
        self.assertEqual(decoded["hdr_src"], MY_ID)
        self.assertEqual(decoded["hdr_dst"], PC_ID)
        self.assertEqual(decoded["blocks"], expected_blocks)
        self.assertEqual(decoded["preambles"], sms.DMR_SMS_TX_PREAMBLE)
        self.assertFalse(decoded["request_ack"])
        self.assertFalse(decoded["group"])

    def test_04_receive_sms_notification_inbox_read_delete(self):
        text = "Remote SMS test"
        emu = new_emulator()
        self.assertTrue(emu.boot_to_ui())
        self.assertTrue(emu.inject_rx_sms(text, REMOTE_ID, ip_id=0x3344, tms_seq=0x66))
        self.assertTrue(wait_until(
            emu,
            lambda: UI_MESSAGE_BOX in emu.get_menu_stack() and bool(emu.get_sms_records()),
            timeout_ms=200.0), f"menu={emu.get_menu_stack()} recs={emu.get_sms_records()}")
        self.assertEqual(emu.get_menu_stack(), [UI_VFO_MODE, UI_MESSAGE_BOX])
        msgbox = emu.get_message_box_message()
        self.assertIn(text, msgbox)
        self.assertIn(str(REMOTE_ID), msgbox)

        recs = emu.get_sms_records()
        self.assertEqual(len(recs), 1)
        rec = recs[0]
        self.assertEqual(rec["seq"], 1)
        self.assertEqual(rec["src"], REMOTE_ID)
        self.assertEqual(rec["dst"], MY_ID)
        self.assertEqual(rec["flags"], sms.SMS_FLAG_LIVE | sms.SMS_FLAG_UNREAD)
        self.assertEqual(rec["text"], text)

        # Dismiss notification (DISMISS -> RED)
        emu.press_key("red")
        self.assertEqual(emu.get_menu_stack(), [UI_VFO_MODE])
        self.assertTrue(emu.goto_sms_menu())
        # SMS menu -> Inbox
        emu.press_key("down")
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_SMS_INBOX)
        # Open the message: unread flag must clear
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_SMS_MESSAGE)
        rec = emu.get_sms_records()[0]
        self.assertEqual(rec["flags"], sms.SMS_FLAG_LIVE)
        # Delete with HASH: live flag clears (record disappears from active list)
        emu.press_key("hash")
        rec = emu.get_sms_records()[0]
        self.assertEqual(rec["flags"] & sms.SMS_FLAG_LIVE, 0)

    def test_05_ack_wait_and_response_received(self):
        text = "Hello ACK"
        eeprom = emu_mod.make_default_eeprom(dmr_id=MY_ID)
        emu_mod.write_settings(eeprom, sms_ack_wait=1)
        flash = emu_mod.make_full_spi_flash(pc_dest=PC_ID, quicktext=(0, "Test", text))
        emu = new_emulator(eeprom=eeprom, spi_flash=flash)
        boot_and_open_quicktext(emu, text)
        emu.press_key("green")  # send

        expected_blocks, _, _ = sms.build_tx_pdu(text, MY_ID, PC_ID, request_ack=True)
        total_bursts = sms.DMR_SMS_TX_PREAMBLE + 1 + expected_blocks
        self.assertTrue(wait_until(
            emu,
            lambda: len(emu.tx_bursts) >= total_bursts and
                    emu.read_symbol("trxTransmissionEnabled", 1) == 0,
            timeout_ms=1000.0), f"bursts={len(emu.tx_bursts)} {emu.cpu_summary()}")
        rec = emu.get_sms_records()[0]
        # Still marked unsent while waiting for the link-layer ACK.
        self.assertTrue(rec["flags"] & sms.SMS_FLAG_UNSENT)
        decoded = sms.decode_tx_bursts(emu.tx_bursts)
        self.assertTrue(decoded["request_ack"])
        self.assertEqual(decoded["text"], text)

        # Inject a link-layer Response from the destination peer.
        resp = bytearray(12)
        resp[0] = 0x01  # DPF_RESPONSE
        resp[1] = 0x40
        resp[2:5] = MY_ID.to_bytes(3, "big")
        resp[5:8] = PC_ID.to_bytes(3, "big")
        resp[8] = 0x00
        resp[9] = 0x08  # response N(S)=0
        resp[10:12] = sms.hdr_crc(bytes(resp[:10]))
        self.assertTrue(emu.inject_rx_data_bursts([(6, bytes(resp))]))
        self.assertTrue(wait_until(
            emu,
            lambda: bool(emu.get_sms_records()) and
                    not (emu.get_sms_records()[0]["flags"] & sms.SMS_FLAG_UNSENT),
            timeout_ms=1000.0), f"records={emu.get_sms_records()}")
        rec = emu.get_sms_records()[0]
        self.assertEqual(rec["flags"], sms.SMS_FLAG_LIVE | sms.SMS_FLAG_OUTGOING)

    def test_06_incoming_pc_filter_drops_group(self):
        eeprom = emu_mod.make_default_eeprom(dmr_id=MY_ID)
        emu_mod.write_settings(eeprom, sms_in_filter=1)  # SMS_IN_FILTER_PC
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui())
        # Private message must be accepted
        self.assertTrue(emu.inject_rx_sms("Private text", REMOTE_ID, dst=MY_ID,
                                          ip_id=0x1001, tms_seq=0x11))
        self.assertTrue(wait_until(emu, lambda: len(emu.get_sms_records()) == 1,
                                   timeout_ms=100.0))
        # Dismiss notification so VFO screen is clean again
        if UI_MESSAGE_BOX in emu.get_menu_stack():
            emu.press_key("red")
        # Group message must be filtered out by SMS_IN_FILTER_PC
        self.assertTrue(emu.inject_rx_sms("Group text", REMOTE_ID, dst=9, group=True,
                                          ip_id=0x1002, tms_seq=0x12))
        emu.run_ms(30.0)
        recs = emu.get_sms_records()
        self.assertEqual([r["text"] for r in recs], ["Private text"])


    def test_07_aprs_settings_edit_persists(self):
        # Empty codeplug radio name and APRS callsign: Settings must let the
        # operator enter a callsign, fixed position and option toggles.
        eeprom = emu_mod.make_default_eeprom(
            dmr_id=MY_ID, callsign="", analog_vfo=True, aprs_call="",
            aprs_ssid=7, aprs_comment="Test")
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())
        self.assertEqual(emu.eeprom[0x6000 + 84], 0)

        open_aprs_item(emu, 5)  # APRS settings
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_SETTINGS)
        self.assertEqual(emu.eeprom[0x6000 + 84:0x6000 + 91], b"\x00" * 7)

        # Callsign editor
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_TEXTEDIT)
        type_keypad_text(emu, "K1A")
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_SETTINGS)
        self.assertEqual(bytes(emu.eeprom[0x6000 + 84:0x6000 + 91]),
                         b"K1A\x00\x00\x00\x00")

        # SSID 7 -> 8
        emu.press_key("down")
        emu.press_key("right")
        self.assertEqual(emu.eeprom[0x6000 + 132], 8)

        # Latitude: 48 deg 51.07 min N = 48.851167 -> 48851167
        emu.press_key("down")
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_COORDEDIT)
        for digit in "485107":
            emu.press_key(digit)
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_SETTINGS)
        lat = int.from_bytes(emu.eeprom[0x6000 + 124:0x6000 + 128], "little", signed=True)
        self.assertEqual(lat, 48851167)
        self.assertTrue(emu.eeprom[0x6000 + 135] & 0x01)

        # Longitude: clear preloaded 00000.00 with a long LEFT, then
        # 002 deg 21.45 min E = 2.357500 deg -> 2357500
        emu.press_key("down")
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_COORDEDIT)
        long_press_key(emu, "left", 700.0)
        for digit in "0022145":
            emu.press_key(digit)
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_SETTINGS)
        lon = int.from_bytes(emu.eeprom[0x6000 + 128:0x6000 + 132], "little", signed=True)
        self.assertEqual(lon, 2357500)

        # Remaining settings: path, auto beacon, interval, baud, background
        # RX and auto ACK all toggle through the UI and persist.
        emu.press_key("down")  # comment
        emu.press_key("down")  # path
        emu.press_key("right")  # W1-1,W2-1 (2) -> WIDE2-1 (3)
        self.assertEqual(emu.eeprom[0x6000 + 133], 3)
        emu.press_key("down")  # auto beacon
        emu.press_key("right")
        self.assertTrue(emu.eeprom[0x6000 + 135] & 0x04)
        emu.press_key("down")  # interval
        emu.press_key("right")
        self.assertEqual(
            int.from_bytes(emu.eeprom[0x6000 + 136:0x6000 + 138], "little"), 11)
        emu.press_key("down")  # baud
        emu.press_key("right")
        self.assertTrue(emu.eeprom[0x6000 + 135] & 0x02)
        emu.press_key("down")  # background RX
        emu.press_key("right")
        self.assertTrue(emu.eeprom[0x6000 + 135] & 0x08)
        emu.press_key("down")  # auto ACK
        emu.press_key("right")
        self.assertFalse(emu.eeprom[0x6000 + 135] & 0x10)
        self.assertEqual(emu.eeprom[0x6000 + 135], 0x0F)
        self.assertEqual(bytes(emu.eeprom[0x6000 + 91:0x6000 + 95]), b"Test")

        emu.press_key("red")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_MENU)
        self.assertFalse(emu.halted, emu.cpu_summary())

    def test_08_aprs_send_beacon_1200(self):
        eeprom = emu_mod.make_default_eeprom(
            dmr_id=MY_ID, callsign="N0CALL", analog_vfo=True,
            aprs_call="N0CALL", aprs_ssid=7,
            aprs_lat_e6=48851230, aprs_lon_e6=2357460,
            aprs_pos_valid=True, aprs_comment="Hello from GD77")
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())

        open_aprs_item(emu, 0)  # Send beacon
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_BEACON)
        emu.press_key("green")
        self.assertEqual(emu.read_symbol("trxTransmissionEnabled", 1), 1)
        self.assertEqual(emu.read_symbol("aprsTxActive", 1), 1)
        self.assertGreater(emu.read_symbol("aprsTxBitCount", 2), 100)
        self.assertTrue(wait_until(
            emu,
            lambda: emu.read_symbol("aprsTxActive", 1) == 0 and
                    emu.read_symbol("trxTransmissionEnabled", 1) == 0,
            timeout_ms=2000.0), emu.cpu_summary())
        self.assertEqual(
            emu.call_function(emu.symbols["aprsTxResult"] & ~1, ()), APRS_TX_OK)

        raw = emu.decode_aprs_tx_frame()
        parsed = aprs.parse_ax25_frame(raw)
        self.assertEqual(parsed["dest"], "APRS")
        self.assertEqual(parsed["src"], "N0CALL")
        self.assertEqual(parsed["src_ssid"], 7)
        self.assertEqual(parsed["path"], [("WIDE1", 1, False), ("WIDE2", 1, False)])
        self.assertEqual(parsed["info"],
                         b"!4851.07N/00221.45E>Hello from GD77")
        # Both Bell 202 tones (1200 / 2200 Hz, stored as Hz*10) toggled out.
        tones = {val for _, val in emu.at1846_tone_log}
        self.assertEqual(tones, {12000, 22000})
        self.assertGreater(emu.read_symbol("aprsTxToneChanges", 4), 100)
        # Transmitter keyed down, AT1846S back to analog RX and MIC path.
        self.assertEqual(emu.at1846_regs.get(0x30), 0x4026)
        self.assertEqual(emu.at1846_regs.get(0x3a, 0) & 0x0F, 0)
        self.assertEqual(emu.hrc_page4[0x10], 0x6E)
        self.assertIsNone(emu.i2s_rx_addr)
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_BEACON)

    def test_09_aprs_send_beacon_300_baud_and_abort(self):
        eeprom = emu_mod.make_default_eeprom(
            dmr_id=MY_ID, callsign="N0CALL", analog_vfo=True,
            aprs_call="N0CALL", aprs_ssid=7,
            aprs_lat_e6=48851230, aprs_lon_e6=2357460,
            aprs_pos_valid=True, aprs_comment="Hello", aprs_baud300=True)
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())

        open_aprs_item(emu, 0)
        emu.press_key("green")
        self.assertEqual(emu.read_symbol("aprsTxActive", 1), 1)
        emu.run_ms(130.0)  # 100 ms TX delay + a few 300-baud bit periods
        self.assertTrue(emu.ftm1_running)
        self.assertAlmostEqual(emu.ftm1_period_us, 1000.0 / 0.3, delta=5.0)
        self.assertGreater(emu.read_symbol("aprsTxBitIndex", 2), 3)
        self.assertEqual({val for _, val in emu.at1846_tone_log}, {16000, 18000})

        # Build frame still valid; abort must unkey and return to RX.
        parsed = aprs.parse_ax25_frame(emu.decode_aprs_tx_frame())
        self.assertEqual((parsed["src"], parsed["src_ssid"]), ("N0CALL", 7))
        emu.call_function(emu.symbols["aprsAbort"] & ~1, ())
        emu.run_ms(20.0)
        self.assertEqual(emu.read_symbol("aprsTxActive", 1), 0)
        self.assertEqual(emu.read_symbol("trxTransmissionEnabled", 1), 0)
        self.assertFalse(emu.ftm1_running)
        self.assertEqual(emu.at1846_regs.get(0x30), 0x4026)
        self.assertEqual(
            emu.call_function(emu.symbols["aprsTxResult"] & ~1, ()), APRS_TX_FAILED)

    def test_10_aprs_send_message_ui_and_ack(self):
        eeprom = emu_mod.make_default_eeprom(
            dmr_id=MY_ID, callsign="N0CALL", analog_vfo=True,
            aprs_call="N0CALL", aprs_ssid=7, aprs_bg_rx=True,
            aprs_auto_ack=True)
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())

        open_aprs_item(emu, 1)  # Send message
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_COMPOSE)
        type_keypad_text(emu, "K1A")
        emu.press_key("green")  # to SSID stage
        emu.press_key("green")  # SSID 0, to text stage
        type_keypad_text(emu, "A")
        emu.press_key("green")  # send
        self.assertEqual(emu.read_symbol("trxTransmissionEnabled", 1), 1)
        self.assertEqual(emu.read_symbol("aprsTxActive", 1), 1)
        self.assertTrue(wait_until(
            emu,
            lambda: emu.read_symbol("aprsTxActive", 1) == 0 and
                    emu.read_symbol("trxTransmissionEnabled", 1) == 0,
            timeout_ms=1500.0), emu.cpu_summary())

        parsed = aprs.parse_ax25_frame(emu.decode_aprs_tx_frame())
        self.assertEqual((parsed["src"], parsed["src_ssid"]), ("N0CALL", 7))
        self.assertEqual(parsed["info"], b":K1A      :A{01")
        recs = emu.get_aprs_records()
        self.assertEqual(len(recs), 1)
        rec = recs[0]
        self.assertEqual(rec["flags"],
                         aprs.APRS_MSG_FLAG_LIVE | aprs.APRS_MSG_FLAG_OUTGOING)
        self.assertEqual((rec["peer"], rec["msg_id"], rec["text"]), ("K1A", "01", "A"))

        # The receiver restarts; inject the peer's APRS ack.  The ACK flag is
        # a 0->1 bit change in NOR flash, so this also exercises the sector
        # rewrite path in the message store.
        self.assertTrue(wait_until(emu, lambda: emu.i2s_rx_addr is not None,
                                   timeout_ms=500.0, step_ms=5.0))
        ack = aprs.build_aprs_message_frame("K1A", 0, "N0CALL-7", "ack01")
        emu.inject_aprs_frame(ack)
        emu.run_ms(30.0)
        rec = emu.get_aprs_records()[0]
        self.assertEqual(
            rec["flags"],
            aprs.APRS_MSG_FLAG_LIVE | aprs.APRS_MSG_FLAG_OUTGOING |
            aprs.APRS_MSG_FLAG_ACKED)

    def test_11_aprs_rx_message_notification_auto_ack_inbox(self):
        eeprom = emu_mod.make_default_eeprom(
            dmr_id=MY_ID, callsign="N0CALL", analog_vfo=True,
            aprs_call="N0CALL", aprs_ssid=7, aprs_bg_rx=True,
            aprs_auto_ack=True)
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())
        self.assertTrue(wait_until(emu, lambda: emu.i2s_rx_addr is not None,
                                   timeout_ms=300.0, step_ms=5.0))
        self.assertEqual(emu.hrc_page4[0x10], 0x80)
        self.assertEqual(emu.hrc_page4[0x36], 0x02)
        self.assertEqual(emu.hrc_page4[0x81], 0x19)
        self.assertEqual(emu.hrc_page4[0x85], 0x00)
        # The HR-C6000 must be in I2S master mode with a valid 8 kHz frame
        # clock so the K22F SAI (slave) actually receives blocks.
        self.assertEqual(emu.hrc_page4[0x22], 0x86)
        self.assertEqual(emu.hrc_page4[0x2F], 0x0B)
        self.assertEqual(emu.hrc_page4[0x32], 0x02)
        self.assertEqual(emu.hrc_page4[0x33], 0xFF)

        frame = aprs.build_aprs_message_frame(
            "REMOTE", 9, "N0CALL-7", "Hello APRS msg", msg_id="42")
        emu.inject_aprs_frame(frame)
        emu.run_ms(30.0)
        self.assertEqual(emu.get_menu_stack(), [UI_VFO_MODE, UI_MESSAGE_BOX])
        msgbox = emu.get_message_box_message()
        self.assertIn("REMOTE-9", msgbox)
        self.assertIn("Hello APRS msg", msgbox)
        recs = emu.get_aprs_records()
        self.assertEqual(len(recs), 1)
        rec = recs[0]
        self.assertEqual(rec["flags"],
                         aprs.APRS_MSG_FLAG_LIVE | aprs.APRS_MSG_FLAG_UNREAD)
        self.assertEqual((rec["peer"], rec["msg_id"], rec["text"]),
                         ("REMOTE-9", "42", "Hello APRS msg"))
        self.assertEqual(emu.read_symbol("ackQueueCount", 1), 1)
        # The firmware queues the ack for 1.5 s later; move its deadline to
        # now instead of spending that virtual time in the test.
        now = emu.call_function(emu.symbols["fw_millis"] & ~1, ())
        emu.uc.mem_write(emu.symbols["ackQueue"] + 16,
                         struct.pack("<I", (now - 1) & 0xFFFFFFFF))
        emu.run_ms(20.0)
        self.assertEqual(emu.read_symbol("aprsTxActive", 1), 1)
        self.assertEqual(emu.read_symbol("trxTransmissionEnabled", 1), 1)
        # Capture is released while transmitting.
        self.assertIsNone(emu.i2s_rx_addr)
        self.assertEqual(emu.hrc_page4[0x10], 0x6E)
        self.assertTrue(wait_until(
            emu,
            lambda: emu.read_symbol("aprsTxActive", 1) == 0 and
                    emu.read_symbol("trxTransmissionEnabled", 1) == 0,
            timeout_ms=1500.0, step_ms=10.0), emu.cpu_summary())
        ack = aprs.parse_ax25_frame(emu.decode_aprs_tx_frame())
        self.assertEqual((ack["src"], ack["src_ssid"]), ("N0CALL", 7))
        self.assertEqual(ack["info"], b":REMOTE-9 :ack42")

        # Dismiss notification, open Inbox, read and reply, then delete.
        emu.press_key("red")
        self.assertEqual(emu.get_menu_stack(), [UI_VFO_MODE])
        open_aprs_menu(emu)
        emu.press_key("down")
        emu.press_key("down")
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_INBOX)
        emu.press_key("green")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_MESSAGE)
        rec = emu.get_aprs_records()[0]
        self.assertEqual(rec["flags"], aprs.APRS_MSG_FLAG_LIVE)

        emu.press_key("green")  # reply, prefilled with REMOTE-9
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_COMPOSE)
        self.assertEqual(emu.read_symbol("keypadAlphaEnable", 1), 1)
        self.assertEqual(emu.read_symbol("composeSsid", 1), 9)
        emu.press_key("red")
        emu.press_key("red")
        emu.press_key("red")
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_MESSAGE)
        self.assertEqual(emu.read_symbol("keypadAlphaEnable", 1), 0)

        emu.press_key("hash")  # delete from message view
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_INBOX)
        rec = emu.get_aprs_records()[0]
        self.assertEqual(rec["flags"] & aprs.APRS_MSG_FLAG_LIVE, 0)

    def test_12_aprs_monitor_decode_and_fmr_capture_toggle(self):
        eeprom = emu_mod.make_default_eeprom(
            dmr_id=MY_ID, callsign="N0CALL", analog_vfo=True,
            aprs_call="N0CALL", aprs_ssid=7, aprs_bg_rx=False)
        emu = new_emulator(eeprom=eeprom)
        self.assertTrue(emu.boot_to_ui(), emu.cpu_summary())
        active = lambda: emu.call_function(emu.symbols["aprsRxI2SActive"] & ~1, ())
        self.assertEqual(active(), 0)
        self.assertIsNone(emu.i2s_rx_addr)
        self.assertEqual(emu.hrc_page4[0x10], 0x6E)

        open_aprs_item(emu, 4)  # Monitor
        self.assertEqual(emu.get_menu_stack()[-1], MENU_APRS_MONITOR)
        self.assertTrue(wait_until(emu, lambda: emu.i2s_rx_addr is not None,
                                   timeout_ms=500.0, step_ms=10.0))
        self.assertEqual(active(), 1)
        # HR-C6000 FM RX setup (0x36=0x02 is the FM/I2S feed-through gate)
        self.assertEqual(emu.hrc_page4[0x10], 0x80)
        self.assertEqual(emu.hrc_page4[0x34], 0x3C)
        self.assertEqual(emu.hrc_page4[0x36], 0x02)
        self.assertEqual(emu.hrc_page4[0x81], 0x19)
        self.assertEqual(emu.hrc_page4[0x85], 0x00)
        self.assertEqual(emu.hrc_page4[0x26], 0xFD)
        self.assertEqual(emu.hrc_page4[0xE0], 0x99)
        self.assertEqual(emu.hrc_page4[0xE2] & 0x02, 0x02)
        self.assertEqual(emu.hrc_page4[0x22], 0x86)
        self.assertEqual(emu.hrc_page4[0x2F], 0x0B)
        self.assertEqual(emu.hrc_page4[0x32], 0x02)
        self.assertEqual(emu.hrc_page4[0x33], 0xFF)
        # PTC5 (PC5) low routes AT1846S audio into the HR-C6000 / amplifier.
        self.assertEqual(emu.gpio_pdor[2] & (1 << 5), 0)
        # The 16-bit eDMA destination buffer must be at an even address.
        self.assertEqual(emu.symbols["i2sRxBuffer"] & 1, 0)
        # Hardware diagnostic snapshot is sampled as soon as RX is armed.
        diag = emu.get_aprs_rx_diag()
        self.assertEqual(diag["hrcI2s"], 0xFF020B86)
        self.assertEqual(diag["hrcAudio"] & 0xFFFF, 0x9902)
        self.assertEqual((diag["hrcAudio"] >> 16) & 0xFF & 0x02, 0x02)
        self.assertEqual((diag["hrcAudio"] >> 24) & 0xFF, 0x80)
        self.assertEqual(diag["hrcMisc"] & 0xFFFF, 0x3CFD)

        # Decode a position frame with 6 dB twist and noise, and confirm a
        # repeated digipeater copy is suppressed by the dedup window.
        pos_frame = aprs.build_aprs_position_frame(
            "REMOTE", 1, "!4903.50N/07201.75W>Test position",
            path=[("WIDE1", 1)])
        emu.inject_aprs_frame(pos_frame, twist_db=6.0, noise=500.0)
        emu.run_ms(20.0)
        hist = emu.get_aprs_rx_history()
        self.assertEqual(len(hist), 1)
        rec = hist[0]
        self.assertEqual((rec["src"], rec["dst"]), ("REMOTE-1", "APRS"))
        self.assertEqual(
            rec["line"],
            "REMOTE-1>APRS,WIDE1-1:!4903.50N/07201.75W>Test position")
        self.assertEqual(rec["lat_e6"], 49058333)
        self.assertEqual(rec["lon_e6"], -72029167)
        self.assertEqual(rec["flags"] & 0x01, 0x01)
        diag = emu.get_aprs_rx_diag()
        self.assertGreater(diag["callbacks"], 0)
        self.assertGreater(diag["peak"], 0)
        self.assertGreater(diag["bits"], 0)
        self.assertGreaterEqual(diag["framesOk"], 1)
        self.assertEqual(diag["reqFails"], 0)
        emu.inject_aprs_frame(pos_frame, twist_db=6.0, noise=500.0)
        emu.run_ms(20.0)
        self.assertEqual(
            emu.call_function(emu.symbols["aprsRxHistoryCount"] & ~1, ()), 1)

        # The decoder works with FM audio on either I2S slot alone, and the
        # diagnostics show which slot carried the signal.
        slot0_frame = aprs.build_aprs_position_frame(
            "SLOT0", 0, "!4904.00N/07202.00W>slot0")
        emu.inject_aprs_frame(slot0_frame, slot=0)
        emu.run_ms(20.0)
        self.assertEqual(
            emu.call_function(emu.symbols["aprsRxHistoryCount"] & ~1, ()), 2)
        diag = emu.get_aprs_rx_diag()
        self.assertGreater(diag["lastPeak0"], 0)
        self.assertEqual(diag["lastPeak1"], 0)
        slot1_frame = aprs.build_aprs_position_frame(
            "SLOT1", 0, "!4904.00N/07202.00W>slot1")
        emu.inject_aprs_frame(slot1_frame, slot=1)
        emu.run_ms(20.0)
        self.assertEqual(
            emu.call_function(emu.symbols["aprsRxHistoryCount"] & ~1, ()), 3)
        diag = emu.get_aprs_rx_diag()
        self.assertEqual(diag["lastPeak0"], 0)
        self.assertGreater(diag["lastPeak1"], 0)

        # Switching to DMR stops capture and restores all FM-modified HR-C6000
        # registers; returning to analog FM restarts capture.
        emu.call_function(emu.symbols["trxSetModeAndBandwidth"] & ~1, (2, 0))
        emu.run_ms(20.0)
        self.assertEqual(active(), 0)
        self.assertIsNone(emu.i2s_rx_addr)
        self.assertEqual(emu.hrc_page4[0x10], 0x6E)
        self.assertEqual(emu.hrc_page4[0x34], 0xF0)
        self.assertEqual(emu.hrc_page4[0x36], 0x00)
        self.assertEqual(emu.hrc_page4[0x81], 0xFF)
        self.assertEqual(emu.hrc_page4[0x85], 0x00)
        self.assertEqual(emu.hrc_page4[0x26], 0x7D)
        self.assertEqual(emu.hrc_page4[0xE0], 0x8B)
        self.assertEqual(emu.hrc_page4[0xE2], 0x06)
        # The I2S master/clock setup matches the DMR init state and stays set.
        self.assertEqual(emu.hrc_page4[0x22], 0x86)
        self.assertEqual(emu.hrc_page4[0x2F], 0x0B)
        self.assertEqual(emu.hrc_page4[0x32], 0x02)
        self.assertEqual(emu.hrc_page4[0x33], 0xFF)

        emu.call_function(emu.symbols["trxSetModeAndBandwidth"] & ~1, (1, 0))
        self.assertTrue(wait_until(emu, lambda: emu.i2s_rx_addr is not None,
                                   timeout_ms=500.0, step_ms=10.0))
        self.assertEqual(active(), 1)
        self.assertEqual(emu.gpio_pdor[2] & (1 << 5), 0)
        self.assertEqual(emu.hrc_page4[0x10], 0x80)
        self.assertEqual(emu.hrc_page4[0x36], 0x02)

        # Stopping capture restores the analog FM speaker-source switch and
        # the DMR HR-C6000 register state.
        emu.call_function(emu.symbols["aprsRxCaptureStop"] & ~1, ())
        self.assertEqual(active(), 0)
        self.assertIsNone(emu.i2s_rx_addr)
        self.assertEqual(emu.gpio_pdor[2] & (1 << 5), 1 << 5)
        self.assertEqual(emu.hrc_page4[0x10], 0x6E)
        self.assertEqual(emu.hrc_page4[0x36], 0x00)


if __name__ == "__main__":
    t0 = time.time()
    unittest.main(verbosity=2)
