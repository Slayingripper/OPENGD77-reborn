#!/usr/bin/env python3
"""APRS / AX.25 / Bell-202 helpers for the GD-77 emulator tests."""
from __future__ import annotations

import math
import random
import struct
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

FCS_RESIDUE = 0xF0B8
APRS_MSG_MAGIC = 0x314D5250  # "PRM1"
APRS_MSG_FLASH_ADDR = 0x94000
APRS_MSG_SLOTS = 32
APRS_MSG_TEXT_MAX = 64
APRS_MSG_FLAG_LIVE = 0x01
APRS_MSG_FLAG_UNREAD = 0x02
APRS_MSG_FLAG_OUTGOING = 0x04
APRS_MSG_FLAG_ACKED = 0x08
APRS_MSG_FLAG_REJECTED = 0x10
APRS_MSG_FLAG_UNSENT = 0x20


def crc16_x25(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc >> 1) ^ 0x8408) if (crc & 1) else (crc >> 1)
    return crc & 0xFFFF


def _address(call: str, ssid: int = 0, last: bool = False, repeated: bool = False) -> bytes:
    call = call.upper()[:6].ljust(6)
    out = bytearray((ord(c) << 1) & 0xFE for c in call)
    b = 0x60 | ((ssid & 0x0F) << 1)
    if last:
        b |= 0x01
    if repeated:
        b |= 0x80
    out.append(b)
    return bytes(out)


def build_ax25_frame(info: bytes | str, src: str, src_ssid: int = 0,
                     dest: str = "APRS", dest_ssid: int = 0,
                     path: Sequence[Tuple[str, int]] = (),
                     control: int = 0x03, pid: int = 0xF0) -> bytes:
    """Return an AX.25 UI frame including the 2-byte FCS (no flags)."""
    if isinstance(info, str):
        info = info.encode("latin-1")
    out = bytearray()
    out += _address(dest, dest_ssid, False)
    out += _address(src, src_ssid, len(path) == 0)
    for i, (call, ssid) in enumerate(path):
        out += _address(call, ssid, i == len(path) - 1)
    out.append(control)
    out.append(pid)
    out += info
    fcs = crc16_x25(bytes(out))
    out += bytes([(~fcs) & 0xFF, ((~fcs) >> 8) & 0xFF])
    return bytes(out)


def build_aprs_message_frame(src: str, src_ssid: int, peer: str, text: str,
                             msg_id: str = "", dest: str = "APRS",
                             path: Sequence[Tuple[str, int]] = ()) -> bytes:
    addressee = peer.upper()[:9].ljust(9)
    info = f":{addressee}:{text}"
    if msg_id:
        info += "{" + msg_id[:5]
    return build_ax25_frame(info, src, src_ssid, dest=dest, path=path)


def build_aprs_position_frame(src: str, src_ssid: int, info: str,
                              dest: str = "APRS",
                              path: Sequence[Tuple[str, int]] = ()) -> bytes:
    return build_ax25_frame(info, src, src_ssid, dest=dest, path=path)


def parse_ax25_frame(frame: bytes) -> dict:
    """Parse a frame without flags (with FCS); verifies the FCS."""
    if len(frame) < 18:
        raise ValueError("frame too short")
    if crc16_x25(frame) != FCS_RESIDUE:
        raise ValueError("bad FCS")
    body = frame[:-2]
    pos = 0
    addrs = []
    last = False
    while not last and pos + 7 <= len(body):
        a = body[pos:pos + 7]
        call = "".join(chr((b >> 1) & 0x7F) for b in a[:6]).rstrip()
        ssid = (a[6] >> 1) & 0x0F
        last = bool(a[6] & 1)
        addrs.append((call, ssid, bool(a[6] & 0x80)))
        pos += 7
    if len(addrs) < 2:
        raise ValueError("bad address list")
    dest = addrs[0]
    src = addrs[1]
    path = addrs[2:]
    ctrl = body[pos] if pos < len(body) else 0
    pos += 1
    pid = body[pos] if pos < len(body) else None
    if pid is not None:
        pos += 1
    info = body[pos:]
    return {
        "dest": dest[0],
        "dest_ssid": dest[1],
        "src": src[0],
        "src_ssid": src[1],
        "path": path,
        "control": ctrl,
        "pid": pid,
        "info": info,
    }


def encode_nrzi_levels(frame: bytes, lead_flags: int = 16, tail_flags: int = 4,
                       stuffed: bool = True) -> List[int]:
    """Encode AX.25 frame bytes (no flags) into NRZI line levels (1 -> 2200 Hz, 0 -> 1200 Hz).
    Bit stuffing and FCS are already included in frame as passed (FCS is at the end)."""
    levels: List[int] = []
    nrzi = 0
    ones = 0
    def emit(level: int):
        levels.append(1 if level else 0)
    def flag():
        nonlocal nrzi, ones
        for i in range(8):
            bit = (0x7E >> i) & 1
            if bit:
                emit(nrzi)
            else:
                nrzi ^= 1
                emit(nrzi)
            ones = 0
    for _ in range(lead_flags):
        flag()
    ones = 0
    for b in frame:
        for i in range(8):
            bit = (b >> i) & 1
            if bit:
                emit(nrzi)
                ones += 1
                if stuffed and ones == 5:
                    nrzi ^= 1
                    emit(nrzi)
                    ones = 0
            else:
                nrzi ^= 1
                emit(nrzi)
                ones = 0
    ones = 0
    for _ in range(tail_flags):
        flag()
    return levels


def decode_nrzi_levels(levels: Sequence[int]) -> bytes:
    """Decode NRZI levels (as packed in firmware txBits) back to an AX.25 frame with FCS."""
    data_bits = []
    if not levels:
        return b""
    # The first bit of a flag (0x7E, LSB first) is a 0/transition.  The line
    # state before it is arbitrary, so synthesize the opposite as previous.
    first = 1 if levels[0] else 0
    last = 1 - first
    for level in levels:
        v = 1 if level else 0
        data_bits.append(1 if v == last else 0)
        last = v
    raw_shift = 0
    in_frame = False
    ones = 0
    acc = 0
    bit_count = 0
    out = bytearray()
    frames = []
    for bit in data_bits:
        raw_shift = ((raw_shift >> 1) | (0x80 if bit else 0)) & 0xFF
        if raw_shift == 0x7E:
            if in_frame and out:
                frames.append(bytes(out))
            in_frame = True
            out = bytearray()
            ones = 0
            bit_count = 0
            acc = 0
            continue
        if bit:
            ones += 1
            if ones >= 7:
                in_frame = False
                continue
        else:
            stuffed = (ones == 5)
            ones = 0
            if stuffed:
                continue
        if not in_frame:
            continue
        acc = ((acc >> 1) | (0x80 if bit else 0)) & 0xFF
        bit_count += 1
        if bit_count >= 8:
            out.append(acc)
            bit_count = 0
    for f in frames:
        if len(f) >= 18 and crc16_x25(f) == FCS_RESIDUE:
            return f
    if frames:
        return frames[0]
    return b""


def synth_afsk(levels: Sequence[int], sample_rate: int = 8000, baud: int = 1200,
               twist_db: float = 0.0, noise: float = 0.0, amp: int = 12000,
               seed: int = 1) -> List[int]:
    """Continuous-phase Bell 202 AFSK at baud from NRZI levels.

    level 1 -> 2200 Hz, level 0 -> 1200 Hz (the initial polarity is arbitrary
    for NRZI; twist_db attenuates the 2200 Hz tone like de-emphasis).
    """
    rng = random.Random(seed)
    total = int(len(levels) * sample_rate / baud)
    out: List[int] = []
    phase = 0.0
    bitpos = 0.0
    atten = 10 ** (-twist_db / 20.0)
    for _ in range(total):
        idx = min(len(levels) - 1, int(bitpos))
        bit = levels[idx]
        freq = 2200.0 if bit else 1200.0
        a = amp * (atten if bit else 1.0)
        bitpos += baud / sample_rate
        phase += 2.0 * math.pi * freq / sample_rate
        v = a * math.sin(phase)
        if noise:
            v += rng.gauss(0.0, noise)
        out.append(int(max(-32768, min(32767, round(v)))))
    return out


def i2s_stereo_bytes(samples: Sequence[int], slot: Optional[int] = None) -> bytes:
    """Pack 8 kHz samples as 4-byte stereo frames in the layout read by sound.c.

    slot=None writes the sample to both I2S slots (the FM RX case); slot 0 or
    1 writes only that slot and zeroes the other.
    """
    out = bytearray(len(samples) * 4)
    for i, s in enumerate(samples):
        v = (int(s) & 0xFFFF).to_bytes(2, "little")
        if slot is None or slot == 0:
            out[4 * i:4 * i + 2] = v
        if slot is None or slot == 1:
            out[4 * i + 2:4 * i + 4] = v
    return bytes(out)


def parse_aprs_records(spi_flash: bytes) -> List[Dict[str, Any]]:
    """Parse the APRS message ring at SPI flash 0x94000 (32 x 256-byte pages)."""
    out: List[Dict[str, Any]] = []
    for slot in range(APRS_MSG_SLOTS):
        page = bytes(spi_flash[APRS_MSG_FLASH_ADDR + slot * 256:
                               APRS_MSG_FLASH_ADDR + slot * 256 + 256])
        magic, seq = struct.unpack_from("<II", page, 0)
        if magic != APRS_MSG_MAGIC:
            continue
        flags = page[8]
        length = page[9]
        if length > APRS_MSG_TEXT_MAX:
            continue
        peer = page[10:20].split(b"\0", 1)[0].decode("latin-1", "replace")
        msg_id = page[20:26].split(b"\0", 1)[0].decode("latin-1", "replace")
        text = page[26:26 + length].decode("latin-1", "replace")
        out.append({
            "slot": slot, "seq": seq, "flags": flags, "len": length,
            "peer": peer, "msg_id": msg_id, "text": text,
        })
    out.sort(key=lambda r: -r["seq"])
    return out
