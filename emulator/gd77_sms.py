"""Host-side DMR SMS PDU / burst helpers for the GD-77 emulator tests.

Pure Python ports of the transmit path in firmware/source/functions/dmrSmsPdu.c
and a small parser for the persistent flash records written by dmrSms.c.
"""
from __future__ import annotations
import struct
from typing import List, Tuple, Dict, Any

DMR_SMS_TEXT_MAX = 140
DMR_SMS_TX_PREAMBLE = 6
DMR_SMS_TX_BLOCK_LEN = 12
CSBK_PREAMBLE = 0xBD
TMS_HDR_LEN = 10
DPF_UNCONFIRMED = 0x02
DPF_CONFIRMED = 0x03
SMS_REC_MAGIC = 0x314D5344  # "DSM1"
SMS_FLAG_LIVE = 0x01
SMS_FLAG_UNREAD = 0x02
SMS_FLAG_GROUP = 0x04
SMS_FLAG_OUTGOING = 0x08
SMS_FLAG_UNSENT = 0x10


def crc16_ccitt(data: bytes) -> int:
    crc = 0
    for b in data:
        for k in range(7, -1, -1):
            bit = (b >> k) & 1
            if ((crc >> 15) & 1) ^ bit:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return (crc ^ 0xFFFF) & 0xFFFF


def hdr_crc(hdr10: bytes) -> bytes:
    v = (crc16_ccitt(hdr10) ^ 0xCCCC) & 0xFFFF
    return bytes([(v >> 8) & 0xFF, v & 0xFF])


def crc32_over(a: bytes, length: int) -> int:
    crc = 0
    nbits = length * 8 - 32
    bitno = 0
    done = False
    for i in range(0, length - 1, 2):
        for pass_no in (0, 1):
            idx = i + 1 if pass_no == 0 else i
            byte = a[idx]
            for k in range(7, -1, -1):
                if bitno >= nbits:
                    done = True
                    break
                bit = (byte >> k) & 1
                if ((crc >> 31) & 1) ^ bit:
                    crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF
                else:
                    crc = (crc << 1) & 0xFFFFFFFF
                bitno += 1
            if done:
                break
        if done:
            break
    return (((crc & 0xFF) << 24) | ((crc & 0xFF00) << 8) |
            ((crc >> 8) & 0xFF00) | ((crc >> 24) & 0xFF)) & 0xFFFFFFFF


def pdu_crc32(pdu: bytes) -> int:
    return crc32_over(pdu, len(pdu))


def ones_sum(s: int, b: bytes, length: int | None = None) -> int:
    if length is None:
        length = len(b)
    for i in range(0, length, 2):
        hi = b[i]
        lo = b[i + 1] if (i + 1) < length else 0
        s += (hi << 8) | lo
    return s & 0xFFFFFFFF


def ones_fold(s: int) -> int:
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def put24(buf: bytearray, off: int, v: int) -> None:
    buf[off] = (v >> 16) & 0xFF
    buf[off + 1] = (v >> 8) & 0xFF
    buf[off + 2] = v & 0xFF


def tx_preamble(src: int, dst: int, group: bool, following: int) -> bytes:
    out = bytearray(12)
    out[0] = CSBK_PREAMBLE
    out[1] = 0x00
    out[2] = 0xC0 if group else 0x80
    out[3] = following & 0xFF
    put24(out, 4, dst)
    put24(out, 7, src)
    v = (crc16_ccitt(out[:10]) ^ 0xA5A5) & 0xFFFF
    out[10] = (v >> 8) & 0xFF
    out[11] = v & 0xFF
    return bytes(out)


def build_tx_pdu(text: str, src: int, dst: int, group: bool = False,
                 request_ack: bool = False, ip_id: int = 0,
                 tms_seq: int = 0) -> Tuple[int, bytes, bytes]:
    """Return (blocks, header12, pdu_bytes) matching dmrSmsTxBuildEx."""
    raw = text.encode("latin-1", "replace")[:DMR_SMS_TEXT_MAX]
    n = len(raw)
    if n == 0:
        raise ValueError("empty SMS text")
    tms_len = TMS_HDR_LEN + 2 * n
    udp_len = 8 + tms_len
    ip_len = 20 + udp_len
    total = ((ip_len + 4 + DMR_SMS_TX_BLOCK_LEN - 1) // DMR_SMS_TX_BLOCK_LEN) * DMR_SMS_TX_BLOCK_LEN
    pad = total - 4 - ip_len
    pdu = bytearray(total)
    tms = 28
    pdu[tms + 0] = ((tms_len - 2) >> 8) & 0xFF
    pdu[tms + 1] = (tms_len - 2) & 0xFF
    pdu[tms + 2] = 0xA0
    pdu[tms + 3] = 0x00
    pdu[tms + 4] = tms_seq & 0xFF
    pdu[tms + 5] = 0x04
    pdu[tms + 6] = 0x0D
    pdu[tms + 8] = 0x0A
    for i, ch in enumerate(raw):
        if (0x20 <= ch < 0x7F) or ch in (0x0D, 0x0A):
            pdu[tms + TMS_HDR_LEN + 2 * i] = ch
        else:
            pdu[tms + TMS_HDR_LEN + 2 * i] = ord('?')
    # IPv4
    pdu[0] = 0x45
    pdu[2] = (ip_len >> 8) & 0xFF
    pdu[3] = ip_len & 0xFF
    pdu[4] = (ip_id >> 8) & 0xFF
    pdu[5] = ip_id & 0xFF
    pdu[8] = 0x40
    pdu[9] = 0x11
    pdu[12] = 0x0C
    put24(pdu, 13, src)
    pdu[16] = 0xE1 if group else 0x0C
    put24(pdu, 17, dst)
    c = ones_fold(ones_sum(0, bytes(pdu[:20]), 20))
    pdu[10] = (c >> 8) & 0xFF
    pdu[11] = c & 0xFF
    # UDP 4007 -> 4007
    udp = 20
    pdu[udp + 0] = 0x0F
    pdu[udp + 1] = 0xA7
    pdu[udp + 2] = 0x0F
    pdu[udp + 3] = 0xA7
    pdu[udp + 4] = (udp_len >> 8) & 0xFF
    pdu[udp + 5] = udp_len & 0xFF
    c = ones_fold((ones_sum((0x0011 + udp_len) & 0xFFFFFFFF, bytes(pdu[12:20]), 8) +
                   ones_sum(0, bytes(pdu[udp:udp + udp_len]), udp_len)) & 0xFFFFFFFF)
    if c == 0:
        c = 0xFFFF
    pdu[udp + 6] = (c >> 8) & 0xFF
    pdu[udp + 7] = c & 0xFF
    crc = pdu_crc32(bytes(pdu))
    pdu[total - 4] = (crc >> 24) & 0xFF
    pdu[total - 3] = (crc >> 16) & 0xFF
    pdu[total - 2] = (crc >> 8) & 0xFF
    pdu[total - 1] = crc & 0xFF
    blocks = total // DMR_SMS_TX_BLOCK_LEN
    hdr = bytearray(12)
    hdr[0] = ((0x80 if group else 0) | (0x10 if (pad & 0x10) else 0) |
              (0x40 if request_ack else 0) | DPF_UNCONFIRMED)
    hdr[1] = (0x40 | (pad & 0x0F)) & 0xFF
    put24(hdr, 2, dst)
    put24(hdr, 5, src)
    hdr[8] = (0x80 | (blocks & 0x7F)) & 0xFF
    hdr[9] = 0x00
    hdr[10:12] = hdr_crc(bytes(hdr[:10]))
    return blocks, bytes(hdr), bytes(pdu)


def build_tx_bursts(text: str, src: int, dst: int, group: bool = False,
                    request_ack: bool = False, ip_id: int = 0,
                    tms_seq: int = 0) -> List[Tuple[int, bytes]]:
    """Return [(slot_data_type, 12-byte payload), ...] including preamble."""
    blocks, hdr, pdu = build_tx_pdu(text, src, dst, group, request_ack, ip_id, tms_seq)
    total = DMR_SMS_TX_PREAMBLE + 1 + blocks
    out: List[Tuple[int, bytes]] = []
    for k in range(DMR_SMS_TX_PREAMBLE):
        out.append((0x30, tx_preamble(src, dst, group, (total - 1 - k) & 0xFF)))
    out.append((0x60, hdr))
    for i in range(blocks):
        out.append((0x70, pdu[i * 12:(i + 1) * 12]))
    return out


def decode_tx_bursts(bursts: List[Dict[str, Any]]) -> Dict[str, Any]:
    """Reassemble and decode the SMS bursts captured from HR-C6000 TX writes."""
    preambles = []
    headers = []
    data_blocks = []
    for b in bursts:
        dt = b["data_type"]
        pl = b["payload"][:12]
        if dt == 0x30:
            preambles.append(pl)
        elif dt == 0x60:
            headers.append(pl)
        elif dt == 0x70:
            data_blocks.append(pl)
    if not headers or not data_blocks:
        raise ValueError("captured bursts do not contain header+data")
    hdr = headers[0]
    if hdr_crc(hdr[:10]) != hdr[10:12]:
        raise ValueError("captured header CRC mismatch")
    blocks = hdr[8] & 0x7F
    if len(data_blocks) < blocks:
        raise ValueError(f"only {len(data_blocks)} data blocks, header says {blocks}")
    pdu = b"".join(data_blocks[:blocks])
    if pdu_crc32(pdu) != int.from_bytes(pdu[-4:], "big"):
        raise ValueError("captured PDU CRC32 mismatch")
    # decode IP/UDP/TMS cleartext
    ip_len = int.from_bytes(pdu[2:4], "big")
    udp_len = int.from_bytes(pdu[24:26], "big")
    tms_off = 28
    tms_len = int.from_bytes(pdu[tms_off:tms_off + 2], "big") + 2
    n = max(0, (tms_len - TMS_HDR_LEN) // 2)
    chars = bytes(pdu[tms_off + TMS_HDR_LEN + 2 * i] for i in range(n))
    src = (pdu[13] << 16) | (pdu[14] << 8) | pdu[15]
    dst = (pdu[17] << 16) | (pdu[18] << 8) | pdu[19]
    hdr_dst = (hdr[2] << 16) | (hdr[3] << 8) | hdr[4]
    hdr_src = (hdr[5] << 16) | (hdr[6] << 8) | hdr[7]
    return {
        "text": chars.decode("latin-1", "replace"),
        "blocks": blocks,
        "src": src,
        "dst": dst,
        "hdr_src": hdr_src,
        "hdr_dst": hdr_dst,
        "group": bool(hdr[0] & 0x80),
        "request_ack": bool(hdr[0] & 0x40),
        "preambles": len(preambles),
        "pdu": pdu,
        "header": hdr,
    }


def parse_sms_records(spi_flash: bytes) -> List[Dict[str, Any]]:
    """Scan the 32 SMS storage pages at SPI flash 0x90000 and return valid records."""
    out = []
    for slot in range(32):
        page = bytes(spi_flash[0x90000 + slot * 256:0x90000 + slot * 256 + 256])
        magic, seq, src, dst, flags, length = struct.unpack_from("<IIIIBB", page, 0)
        if magic != SMS_REC_MAGIC or length > DMR_SMS_TEXT_MAX:
            continue
        text = page[20:20 + length].decode("latin-1", "replace")
        out.append({
            "slot": slot, "seq": seq, "src": src, "dst": dst,
            "flags": flags, "len": length, "text": text,
        })
    out.sort(key=lambda r: r["seq"])
    return out


def parse_quicktext_records(spi_flash: bytes) -> List[Dict[str, Any]]:
    out = []
    for slot in range(10):
        page = bytes(spi_flash[0x92000 + slot * 256:0x92000 + slot * 256 + 256])
        magic = struct.unpack_from("<I", page, 0)[0]
        if magic != 0x31544D51:
            continue
        title = page[4:21].split(b"\x00", 1)[0].decode("latin-1", "replace")
        text = page[21:86].split(b"\x00", 1)[0].decode("latin-1", "replace")
        out.append({"slot": slot, "title": title, "text": text})
    return out
