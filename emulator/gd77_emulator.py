#!/usr/bin/env python3
"""
GD-77 OpenGD77 firmware emulator (headless, Unicorn based).

This emulates the Kinetis MK22F51212 core and just enough of the GD-77
peripherals/HR-C6000/AT1846S/UC1701/EEPROM/SPI-flash to run the real firmware
image (firmware/build/bin/firmware.bin) for automated SMS, APRS and UI testing.

It is not a cycle accurate MCU model. Cortex-M exceptions are entered and
returned by the Python harness because Unicorn does not implement the NVIC or
M-profile exception return. Timers are virtual: one normal emulation slice is
100us of simulated time, giving a 1ms FreeRTOS SysTick and 100us PIT0 tick.
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
import time
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

from unicorn import (
    Uc,
    UcError,
    UC_ARCH_ARM,
    UC_MODE_THUMB,
    UC_MODE_MCLASS,
    UC_PROT_ALL,
    UC_HOOK_CODE,
    UC_HOOK_MEM_READ,
    UC_HOOK_MEM_WRITE,
    UC_HOOK_INTR,
    UC_ERR_EXCEPTION,
)
from unicorn import arm_const

try:
    from PIL import Image
except Exception:  # pragma: no cover - optional
    Image = None

try:
    from . import gd77_sms as sms_util
    from . import gd77_aprs as aprs_util
except Exception:  # when executed/imported as a top-level module
    import gd77_sms as sms_util
    import gd77_aprs as aprs_util


# ---------------------------------------------------------------------------
# Hardware addresses
# ---------------------------------------------------------------------------
FLASH_BASE = 0x00000000
FLASH_SIZE = 0x80000
APP_FLASH_BASE = 0x00004000
SRAM_BASE = 0x1FFF0000
SRAM_SIZE = 0x20000  # 0x1FFF0000 .. 0x2000FFFF (lower+upper 64K)
PERIPH_BASE = 0x40000000
PERIPH_SIZE = 0x00100000
SCS_BASE = 0xE000E000
SCS_SIZE = 0x1000
PPB_BASE = 0xE000E000

GPIO_BASE = 0x400FF000
GPIO_STRIDE = 0x40
GPIO_PORTS = 5
PORT_BASE = 0x40049000
PORT_STRIDE = 0x1000
PORT_ISFR_OFF = 0xA0
PIT_BASE = 0x40037000
PIT_TCTRL0 = PIT_BASE + 0x100 + 0x8
FTM1_BASE = 0x40039000
TRAMPOLINE_ADDR = 0x60000000

# Exception numbers
EXC_SVC = 11
EXC_PENDSV = 14
EXC_SYSTICK = 15
EXC_PORTC_IRQ = 61
EXC_PORTC = 16 + EXC_PORTC_IRQ
EXC_PIT0_IRQ = 48
EXC_PIT0 = 16 + EXC_PIT0_IRQ
EXC_FTM1_IRQ = 43
EXC_FTM1 = 16 + EXC_FTM1_IRQ

# PORTC pins used by HR-C6000
PIN_C6000_RF_RX = 7
PIN_C6000_RF_TX = 16
PIN_C6000_SYS = 17
PIN_C6000_TS = 18
# Buttons / power switch GPIO pins
PIN_PTT = (0, 1)       # GPIOA pin1, active low
PIN_ORANGE = (0, 2)    # GPIOA pin2, active low
PIN_POWER_SWITCH = (0, 13)  # GPIOA pin13, 0 = on (in this emulator)
PIN_SK1 = (1, 1)       # GPIOB pin1, active low
PIN_SK2 = (1, 9)       # GPIOB pin9, active low

# Screen buffer 128x64 pages
SCREEN_W = 128
SCREEN_H = 64


# ---------------------------------------------------------------------------
# ELF32 symbol reader
# ---------------------------------------------------------------------------
class ELFSymbols:
    def __init__(self, path: str):
        self.by_name: Dict[str, int] = {}
        with open(path, "rb") as f:
            data = f.read()
        if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
            raise ValueError(f"{path} is not a little-endian ELF32 file")
        e_shoff = struct.unpack_from("<I", data, 0x20)[0]
        e_shentsize = struct.unpack_from("<H", data, 0x2E)[0]
        e_shnum = struct.unpack_from("<H", data, 0x30)[0]
        sections = []
        for i in range(e_shnum):
            off = e_shoff + i * e_shentsize
            sh = struct.unpack_from("<IIIIIIIIII", data, off)
            # name, type, flags, addr, offset, size, link, info, addralign, entsize
            sections.append({
                "name": sh[0], "type": sh[1], "addr": sh[3], "offset": sh[4],
                "size": sh[5], "link": sh[6], "entsize": sh[9],
            })
        # section name string table
        shstr_off = sections[struct.unpack_from("<H", data, 0x32)[0]]["offset"]
        for sh in sections:
            end = data.find(b"\0", shstr_off + sh["name"])
            sh["sname"] = data[shstr_off + sh["name"]:end].decode("utf-8", "replace")
        for sh in sections:
            if sh["type"] != 2:  # SHT_SYMTAB
                continue
            strtab = sections[sh["link"]]
            str_off = strtab["offset"]
            count = sh["size"] // 16
            base = sh["offset"]
            for i in range(count):
                st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from(
                    "<IIIBBH", data, base + i * 16)
                if st_name == 0:
                    continue
                end = data.find(b"\0", str_off + st_name)
                name = data[str_off + st_name:end].decode("utf-8", "replace")
                if st_shndx == 0 or st_value == 0:
                    continue
                self.by_name[name] = st_value

    def __getitem__(self, name: str) -> int:
        return self.by_name[name]

    def get(self, name: str, default: Optional[int] = None) -> Optional[int]:
        return self.by_name.get(name, default)


# ---------------------------------------------------------------------------
# Utility helpers
# ---------------------------------------------------------------------------
def u32(data: bytes, off: int = 0) -> int:
    return int.from_bytes(data[off:off + 4], "little")


def bcd_to_int(v: int) -> int:
    r = 0
    m = 1
    while v:
        r += (v & 0xF) * m
        m *= 10
        v >>= 4
    return r


def int_to_bcd(v: int) -> int:
    r = 0
    shift = 0
    while v:
        r |= (v % 10) << shift
        v //= 10
        shift += 4
    return r


def swap32(v: int) -> int:
    return int.from_bytes(v.to_bytes(4, "little"), "big")


# Settings struct layout (for fixture creation / inspection).  This matches
# firmware/include/functions/settings.h. Keep in sync if the struct changes.
# ---------------------------------------------------------------------------
# Emulator
# ---------------------------------------------------------------------------
class GD77Emulator:
    # configurable simulation parameters
    SLICE_INSTRUCTIONS = 800        # instructions per 100us virtual slice
    DEFAULT_SLOT_PERIOD_MS = 30.0   # real DMR timeslot period; tests may accelerate

    def __init__(
        self,
        firmware_bin: str,
        firmware_axf: str,
        eeprom: Optional[bytearray] = None,
        spi_flash: Optional[bytearray] = None,
        slot_period_ms: float = DEFAULT_SLOT_PERIOD_MS,
        verbose: bool = False,
        max_slices_per_second: Optional[int] = None,
    ):
        self.verbose = verbose
        self.symbols = ELFSymbols(firmware_axf)
        with open(firmware_bin, "rb") as f:
            self.firmware = f.read()
        self.eeprom = bytearray(eeprom) if eeprom is not None else bytearray(b"\xff" * 65536)
        if len(self.eeprom) != 65536:
            raise ValueError("EEPROM image must be 64 KiB")
        self.spi_flash = bytearray(spi_flash) if spi_flash is not None else bytearray(b"\xff" * (1 << 20))
        if len(self.spi_flash) != (1 << 20):
            raise ValueError("SPI flash image must be 1 MiB")

        # virtual time / periodic events
        self.slice_time_us = 100
        self.virtual_time_us = 0
        self.slice_count = 0
        self.slot_period_us = int(slot_period_ms * 1000.0)
        self.next_slot_time_us = self.slot_period_us
        self.ts_toggle = 0
        self.tx_bursts: List[dict] = []
        self.max_bursts = 4096
        self.rx_bursts_injected: List[dict] = []

        # keypad / button state
        self.keyboard_scancode = 0
        self.buttons_pressed = set()
        self._kbd_checks = 0

        # GPIO virtual state
        self.gpio_pdor = [0] * GPIO_PORTS
        self.gpio_pddr = [0] * GPIO_PORTS
        # external input levels: default high, except power switch on (low)
        self.gpio_ext_in = [0xFFFFFFFF] * GPIO_PORTS
        self.gpio_ext_in[0] &= ~(1 << PIN_POWER_SWITCH[1])
        self.port_isfr = [0] * GPIO_PORTS

        # SCS / NVIC state
        self.scs = bytearray(SCS_SIZE)
        # CPUID Cortex-M4 r0p1
        struct.pack_into("<I", self.scs, 0xD00, 0x410FC241)
        struct.pack_into("<I", self.scs, 0xD08, APP_FLASH_BASE)  # VTOR
        struct.pack_into("<I", self.scs, 0xD88, 0x00F00000)      # CPACR: CP10/11 on
        self.nvic_enabled = 0
        self.nvic_pending = 0
        self.systick_pending = False
        self.pendsv_pending = False
        self.systick_running = False
        self.systick_irq_enabled = False
        self.pit_enabled = False
        self.active_exceptions: List[dict] = []

        # K22F clock tree (HSRUN at boot, switched to RUN by clockManagerSetRunMode)
        self.core_clock_hz = 118_784_000
        self.bus_clock_hz = 59_392_000
        self.flash_clock_hz = 23_756_800

        # FTM1 (APRS AFSK TX bit timer) model
        self.ftm1_running = False
        self.ftm1_toie = False
        self.ftm1_mod = 0
        self.ftm1_ps = 0
        self.ftm1_clks = 0
        self.ftm1_prescale_div = 1
        self.ftm1_period_us = 0.0
        self.ftm1_next_us = 0.0

        # I2S RX (APRS FM audio capture) model
        self.i2s_rx_addr: Optional[int] = None
        self.i2s_rx_len = 0
        self.at1846_tone_log: List[Tuple[int, int]] = []

        # HR-C6000 model
        self.hrc_pages: Dict[int, bytearray] = {
            0x01: bytearray(256),
            0x02: bytearray(256),
            0x03: bytearray(256),
            0x04: bytearray(256),
        }
        self.hrc_page4 = self.hrc_pages[0x04]
        self.hrc_page2 = self.hrc_pages[0x02]
        self.hrc_timecode = 0
        self.tx_slots_transmitted = 0

        # AT1846S tiny register set
        self.at1846_regs: Dict[int, int] = {}

        # CPU and hooks
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        self.uc.ctl_set_cpu_model(arm_const.UC_CPU_ARM_CORTEX_M4)
        self._setup_memory()
        self._setup_core_hooks()
        self._setup_function_hooks()

        # cached symbol addresses
        self.addr_screenBuf = self.symbols["screenBuf"]
        self.addr_nonVolatileSettings = self.symbols["nonVolatileSettings"]
        self.addr_SystemCoreClock = self.symbols["SystemCoreClock"]
        self.addr_PITCounter = self.symbols["PITCounter"]

        self.stats = {
            "instructions": 0,
            "exceptions": 0,
            "function_hooks": 0,
            "slices": 0,
        }
        self.halted = False
        self.stop_reason: Optional[str] = None
        self.unhandled = None

    # -----------------------------------------------------------------------
    # Setup
    # -----------------------------------------------------------------------
    def _setup_memory(self):
        uc = self.uc
        uc.mem_map(FLASH_BASE, FLASH_SIZE, UC_PROT_ALL)
        uc.mem_map(SRAM_BASE, SRAM_SIZE, UC_PROT_ALL)
        uc.mem_map(PERIPH_BASE, PERIPH_SIZE, UC_PROT_ALL)
        uc.mem_map(0xE0000000, 0x100000, UC_PROT_ALL)
        uc.mem_map(TRAMPOLINE_ADDR, 0x1000, UC_PROT_ALL)
        uc.mem_write(APP_FLASH_BASE, self.firmware)
        # Initial vector table / CPU reset state
        init_sp = u32(self.firmware, 0) if len(self.firmware) >= 8 else 0x20000000
        reset_pc = (u32(self.firmware, 4) & ~1) | 1 if len(self.firmware) >= 8 else 0x4191
        self.reset_sp = init_sp
        self.reset_pc = reset_pc
        uc.reg_write(arm_const.UC_ARM_REG_MSP, init_sp)
        uc.reg_write(arm_const.UC_ARM_REG_PSP, 0x20001000)
        uc.reg_write(arm_const.UC_ARM_REG_CONTROL, 0)
        uc.reg_write(arm_const.UC_ARM_REG_PRIMASK, 0)
        uc.reg_write(arm_const.UC_ARM_REG_BASEPRI, 0)
        uc.reg_write(arm_const.UC_ARM_REG_IPSR, 0)
        uc.reg_write(arm_const.UC_ARM_REG_XPSR, 0x01000000)
        uc.reg_write(arm_const.UC_ARM_REG_PC, reset_pc)

    def _setup_core_hooks(self):
        uc = self.uc
        # SCS (0xE000E000..0xE000EFFF): full software model
        uc.hook_add(UC_HOOK_MEM_READ, self._hook_scs_read, None, SCS_BASE, SCS_BASE + SCS_SIZE - 1)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_scs_write, None, SCS_BASE, SCS_BASE + SCS_SIZE - 1)
        # GPIO A..E
        gpio_end = GPIO_BASE + GPIO_PORTS * GPIO_STRIDE - 1
        uc.hook_add(UC_HOOK_MEM_READ, self._hook_gpio_read, None, GPIO_BASE, gpio_end)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_gpio_write, None, GPIO_BASE, gpio_end)
        # PORT ISFR registers (W1C)
        for i in range(GPIO_PORTS):
            a = PORT_BASE + i * PORT_STRIDE + PORT_ISFR_OFF
            uc.hook_add(UC_HOOK_MEM_READ, self._hook_port_isfr_read, i, a, a + 3)
            uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_port_isfr_write, i, a, a + 3)
        # PIT0 TCTRL (track enable)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_pit_write, None, PIT_TCTRL0, PIT_TCTRL0 + 3)
        # FTM1 timer registers (APRS AFSK bit clock)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._hook_ftm1_mem_write, None, FTM1_BASE, FTM1_BASE + 0x9F)
        # Count calls to keyboardCheckKeyEvent without skipping it, so key
        # injection can wait for debounce/scan iterations deterministically.
        kbd_addr = self.symbols.get("keyboardCheckKeyEvent")
        if kbd_addr is not None:
            kaddr = kbd_addr & ~1

            def _kbd_cb(uc, address, size, ud):
                if address == kaddr:
                    self._kbd_checks += 1

            uc.hook_add(UC_HOOK_CODE, _kbd_cb, None, kaddr, kaddr)
        # Trampoline used to call a firmware function synchronously from Python.
        def _tramp_cb(uc, address, size, ud):
            uc.emu_stop()
        uc.hook_add(UC_HOOK_CODE, _tramp_cb, None, TRAMPOLINE_ADDR, TRAMPOLINE_ADDR)

        # SVC and EXC_RETURN
        uc.hook_add(UC_HOOK_INTR, self._hook_intr)

    # ---- SCS / NVIC / SysTick model ---------------------------------------
    def _sync_scs_dynamic(self):
        # NVIC ISER / ICER
        for w in range(8):
            val = (self.nvic_enabled >> (w * 32)) & 0xFFFFFFFF
            struct.pack_into("<I", self.scs, 0x100 + w * 4, val)
            struct.pack_into("<I", self.scs, 0x180 + w * 4, 0)
            pval = (self.nvic_pending >> (w * 32)) & 0xFFFFFFFF
            struct.pack_into("<I", self.scs, 0x200 + w * 4, pval)
            struct.pack_into("<I", self.scs, 0x280 + w * 4, 0)
        # ICSR: VECTACTIVE, PENDSVSET, PENDSTSET, RETTOBASE
        icsr = 0
        if self.active_exceptions:
            icsr |= self.active_exceptions[-1]["exc"] & 0x1FF
        else:
            icsr |= 0x800  # RETTOBASE
        if self.pendsv_pending:
            icsr |= (1 << 28)
        if self.systick_pending:
            icsr |= (1 << 26)
        # ISRPREEMPT/ISRPENDING if anything pending perhaps
        if self.nvic_pending and not self.active_exceptions:
            icsr |= (1 << 22)
        struct.pack_into("<I", self.scs, 0xD04, icsr)

    def _hook_scs_read(self, uc, access, address, size, value, user_data):
        self._sync_scs_dynamic()
        off = address - SCS_BASE
        data = bytes(self.scs[off:off + size])
        if len(data) < size:
            data = data + b"\x00" * (size - len(data))
        uc.mem_write(address, data)

    def _hook_scs_write(self, uc, access, address, size, value, user_data):
        off = address - SCS_BASE
        raw = (value & ((1 << (size * 8)) - 1)).to_bytes(size, "little")
        # apply to backing storage first
        self.scs[off:off + size] = raw
        # special registers (support aligned 4-byte accesses mostly)
        if off == 0x010 and size == 4:  # SysTick CTRL
            v = value & 0xFFFFFFFF
            self.systick_running = bool(v & 0x1)
            self.systick_irq_enabled = bool(v & 0x2)
            if not self.systick_running:
                self.systick_pending = False
            # COUNTFLAG is read-only, store it as 0
            self.scs[0x010:0x014] = struct.pack("<I", v & ~(1 << 16))
        elif 0x100 <= off < 0x120 and size == 4:  # NVIC ISER
            w = (off - 0x100) // 4
            self.nvic_enabled |= (value & 0xFFFFFFFF) << (w * 32)
            self.nvic_enabled &= (1 << 240) - 1
        elif 0x180 <= off < 0x1A0 and size == 4:  # NVIC ICER
            w = (off - 0x180) // 4
            self.nvic_enabled &= ~((value & 0xFFFFFFFF) << (w * 32))
        elif 0x200 <= off < 0x220 and size == 4:  # NVIC ISPR
            w = (off - 0x200) // 4
            self.nvic_pending |= (value & 0xFFFFFFFF) << (w * 32)
            self.nvic_pending &= (1 << 240) - 1
        elif 0x280 <= off < 0x2A0 and size == 4:  # NVIC ICPR
            w = (off - 0x280) // 4
            self.nvic_pending &= ~((value & 0xFFFFFFFF) << (w * 32))
        elif off == 0xD04 and size == 4:  # ICSR
            v = value & 0xFFFFFFFF
            if v & (1 << 28):
                self.pendsv_pending = True
            if v & (1 << 27):
                self.pendsv_pending = False
            if v & (1 << 26):
                self.systick_pending = True
            if v & (1 << 25):
                self.systick_pending = False
            if self.pendsv_pending and self._can_take_exception(EXC_PENDSV):
                # A yield from thread mode must take effect immediately.
                # Enter PendSV right here, stacking the instruction after the
                # ICSR store; Unicorn will jump to the handler after the store.
                cur_pc = uc.reg_read(arm_const.UC_ARM_REG_PC) & ~1
                next_pc = cur_pc + self._thumb_insn_size(uc, cur_pc)
                self.pendsv_pending = False
                self._enter_exception(EXC_PENDSV, stacked_pc=next_pc)
        elif off == 0xD0C and size == 4:  # AIRCR
            if (value & 0xFFFF0000) == 0x05FA0000 and (value & (1 << 2)):
                self.stop_reason = "reset_requested"
                self.halted = True
        # Cortex-M4 implements 4 priority bits: low nibble of every priority
        # byte reads back as zero. FreeRTOS probes this at scheduler start.
        if (0x400 <= off < 0x500) or (0xD18 <= off < 0xD24):
            for i in range(size):
                self.scs[off + i] &= 0xF0
        # all other registers remain in self.scs

    def _get_priority(self, exc_num: int) -> int:
        if exc_num >= 16:
            irq = exc_num - 16
            if 0 <= irq < 240:
                return self.scs[0x400 + irq]
            return 0xFF
        if 4 <= exc_num <= 15:
            return self.scs[0xD18 + (exc_num - 4)]
        # Fixed priorities for reset/NMI/hardfault are higher than any configurable
        if exc_num == 2:
            return 0x00
        if exc_num == 3:
            return 0x00
        return 0xFF

    def _irq_enabled(self, irq: int) -> bool:
        return ((self.nvic_enabled >> irq) & 1) != 0

    # ---- GPIO / PORT models ----------------------------------------------
    def _hook_gpio_read(self, uc, access, address, size, value, user_data):
        idx = (address - GPIO_BASE) // GPIO_STRIDE
        reg = (address - GPIO_BASE) % GPIO_STRIDE
        if idx < 0 or idx >= GPIO_PORTS:
            return
        # all registers are 32-bit in firmware; synthesize 4 bytes
        if reg == 0x00:
            v = self.gpio_pdor[idx] & 0xFFFFFFFF
        elif reg == 0x04 or reg == 0x08 or reg == 0x0C:
            v = 0
        elif reg == 0x10:
            pdor = self.gpio_pdor[idx]
            pddr = self.gpio_pddr[idx]
            v = ((pdor & pddr) | (self.gpio_ext_in[idx] & ~pddr)) & 0xFFFFFFFF
        elif reg == 0x14:
            v = self.gpio_pddr[idx] & 0xFFFFFFFF
        else:
            v = 0
        data = struct.pack("<I", v)
        # if unaligned/partial, handle best effort
        sub = reg & 0x3
        if sub + size <= 4:
            uc.mem_write(address, data[sub:sub + size])
        else:
            uc.mem_write(address, data[sub:4] + b"\x00" * (sub + size - 4))

    def _hook_gpio_write(self, uc, access, address, size, value, user_data):
        idx = (address - GPIO_BASE) // GPIO_STRIDE
        reg = (address - GPIO_BASE) % GPIO_STRIDE
        if idx < 0 or idx >= GPIO_PORTS:
            return
        v = value & 0xFFFFFFFF
        if reg == 0x00:
            self.gpio_pdor[idx] = v
        elif reg == 0x04:  # PSOR
            self.gpio_pdor[idx] |= v
        elif reg == 0x08:  # PCOR
            self.gpio_pdor[idx] &= ~v
        elif reg == 0x0C:  # PTOR
            self.gpio_pdor[idx] ^= v
        elif reg == 0x14:
            self.gpio_pddr[idx] = v
        # PDIR is read-only; ignore writes

    def _hook_port_isfr_read(self, uc, access, address, size, value, user_data):
        idx = user_data
        uc.mem_write(address, struct.pack("<I", self.port_isfr[idx] & 0xFFFFFFFF))

    def _hook_port_isfr_write(self, uc, access, address, size, value, user_data):
        idx = user_data
        # W1C
        shift = (address - (PORT_BASE + idx * PORT_STRIDE + PORT_ISFR_OFF)) * 8
        mask = ((1 << (size * 8)) - 1) << shift
        self.port_isfr[idx] &= ~((value << shift) & mask)

    def _hook_ftm1_mem_write(self, uc, access, address, size, value, user_data):
        off = address - FTM1_BASE
        if off == 0x08:  # MOD
            self.ftm1_mod = value & 0xFFFF
        elif off == 0x00:  # SC
            new_clks = (value >> 3) & 0x3
            new_ps = value & 0x7
            new_toie = bool(value & 0x40)
            old_clks = self.ftm1_clks
            old_ps = self.ftm1_ps
            self.ftm1_clks = new_clks
            self.ftm1_ps = new_ps
            self.ftm1_prescale_div = 1 << new_ps
            self.ftm1_toie = new_toie
            if new_clks == 0:
                self.ftm1_running = False
            elif (old_clks == 0) or (old_ps != new_ps) or (not self.ftm1_running):
                ticks = (self.ftm1_mod + 1) * self.ftm1_prescale_div
                self.ftm1_period_us = ticks * 1_000_000.0 / float(self.bus_clock_hz)
                if self.ftm1_period_us <= 0.0:
                    self.ftm1_period_us = 100.0
                self.ftm1_next_us = self.virtual_time_us + self.ftm1_period_us
                self.ftm1_running = True

    def _hook_pit_write(self, uc, access, address, size, value, user_data):
        if address == PIT_TCTRL0 and size == 4:
            self.pit_enabled = bool(value & 1)

    # ---- exception model --------------------------------------------------
    def _read_u32(self, addr: int) -> int:
        return int.from_bytes(self.uc.mem_read(addr, 4), "little")

    def _write_u32(self, addr: int, val: int):
        self.uc.mem_write(addr, (val & 0xFFFFFFFF).to_bytes(4, "little"))

    def _fp_regs_get(self) -> List[int]:
        regs = []
        for i in range(16):
            regs.append(self.uc.reg_read(getattr(arm_const, f"UC_ARM_REG_S{i}")) & 0xFFFFFFFF)
        return regs

    def _fp_regs_set(self, vals: List[int]):
        for i, v in enumerate(vals):
            self.uc.reg_write(getattr(arm_const, f"UC_ARM_REG_S{i}"), v & 0xFFFFFFFF)

    def _enter_exception(self, exc_num: int, stacked_pc: Optional[int] = None):
        uc = self.uc
        pc = (uc.reg_read(arm_const.UC_ARM_REG_PC) & ~1) if stacked_pc is None else (stacked_pc & ~1)
        xpsr = uc.reg_read(arm_const.UC_ARM_REG_XPSR)
        ipsr = uc.reg_read(arm_const.UC_ARM_REG_IPSR) & 0x1FF
        control = uc.reg_read(arm_const.UC_ARM_REG_CONTROL)
        in_handler = ipsr != 0
        use_psp = (not in_handler) and bool(control & 0x2)
        sp = uc.reg_read(arm_const.UC_ARM_REG_PSP if use_psp else arm_const.UC_ARM_REG_MSP)
        fp_active = bool(control & 0x4)
        frame_size = 104 if fp_active else 32
        new_sp = (sp - frame_size) & ~7
        pad = 4 if ((sp - frame_size) & 7) else 0
        stacked_xpsr = (xpsr & ~0x9FF) | 0x01000000  # clear IPSR + alignment bit, keep flags, T=1
        if pad:
            stacked_xpsr |= (1 << 9)
        if fp_active:
            core_off = 72
            for i, v in enumerate(self._fp_regs_get()):
                self._write_u32(new_sp + i * 4, v)
            self._write_u32(new_sp + 64, uc.reg_read(arm_const.UC_ARM_REG_FPSCR) & 0xFFFFFFFF)
            self._write_u32(new_sp + 68, 0)
        else:
            core_off = 0
        core = [
            uc.reg_read(arm_const.UC_ARM_REG_R0),
            uc.reg_read(arm_const.UC_ARM_REG_R1),
            uc.reg_read(arm_const.UC_ARM_REG_R2),
            uc.reg_read(arm_const.UC_ARM_REG_R3),
            uc.reg_read(arm_const.UC_ARM_REG_R12),
            uc.reg_read(arm_const.UC_ARM_REG_LR),
            pc & ~1,
            stacked_xpsr & 0xFFFFFFFF,
        ]
        for i, v in enumerate(core):
            self._write_u32(new_sp + core_off + i * 4, v)
        uc.reg_write(arm_const.UC_ARM_REG_PSP if use_psp else arm_const.UC_ARM_REG_MSP, new_sp)
        # EXC_RETURN
        if in_handler:
            exc_ret = 0xFFFFFFF1
        else:
            exc_ret = 0xFFFFFFFD if use_psp else 0xFFFFFFF9
        if fp_active:
            exc_ret &= ~0x10
        else:
            exc_ret |= 0x10
        uc.reg_write(arm_const.UC_ARM_REG_LR, exc_ret)
        uc.reg_write(arm_const.UC_ARM_REG_IPSR, exc_num & 0x1FF)
        vector_base = struct.unpack_from("<I", self.scs, 0xD08)[0]
        handler = self._read_u32(vector_base + exc_num * 4)
        uc.reg_write(arm_const.UC_ARM_REG_PC, (handler & ~1) | 1)
        self.active_exceptions.append({
            "exc": exc_num,
            "priority": self._get_priority(exc_num),
            "from_psp": use_psp,
        })
        self.stats["exceptions"] += 1
        if self.verbose:
            print(f"[exc] enter {exc_num} pc={pc:#x} sp={new_sp:#x} lr={exc_ret:#x} handler={handler:#x} fp={fp_active}", flush=True)

    def _exception_return(self, exc_ret: int):
        uc = self.uc
        exc_ret &= 0xFFFFFFFF
        to_thread = bool(exc_ret & 0x8)
        use_psp = bool(exc_ret & 0x4)
        extended = (exc_ret & 0x10) == 0
        sp_reg = arm_const.UC_ARM_REG_PSP if (to_thread and use_psp) else arm_const.UC_ARM_REG_MSP
        sp = uc.reg_read(sp_reg)
        frame_size = 104 if extended else 32
        core_off = 72 if extended else 0
        if extended:
            fp_vals = [self._read_u32(sp + i * 4) for i in range(16)]
            self._fp_regs_set(fp_vals)
            fp_scr = self._read_u32(sp + 64)
            uc.reg_write(arm_const.UC_ARM_REG_FPSCR, fp_scr)
        vals = [self._read_u32(sp + core_off + i * 4) for i in range(8)]
        r0, r1, r2, r3, r12, lr, pc, xpsr = vals
        pad = 4 if (xpsr & (1 << 9)) else 0
        new_sp = sp + frame_size + pad
        uc.reg_write(sp_reg, new_sp)
        # restore core regs
        uc.reg_write(arm_const.UC_ARM_REG_R0, r0)
        uc.reg_write(arm_const.UC_ARM_REG_R1, r1)
        uc.reg_write(arm_const.UC_ARM_REG_R2, r2)
        uc.reg_write(arm_const.UC_ARM_REG_R3, r3)
        uc.reg_write(arm_const.UC_ARM_REG_R12, r12)
        uc.reg_write(arm_const.UC_ARM_REG_LR, lr)
        # restore flags/T bit, then IPSR
        uc.reg_write(arm_const.UC_ARM_REG_XPSR, (xpsr & ~0x1FF) | 0x01000000)
        if to_thread:
            self.active_exceptions.clear()
            ipsr = 0
            # CONTROL: SPSEL according to frame stack, FPCA from extended frame
            new_ctrl = (0x2 if use_psp else 0x0) | (0x4 if extended else 0x0)
            uc.reg_write(arm_const.UC_ARM_REG_CONTROL, new_ctrl)
        else:
            if self.active_exceptions:
                self.active_exceptions.pop()
            ipsr = self.active_exceptions[-1]["exc"] if self.active_exceptions else 0
            old_ctrl = uc.reg_read(arm_const.UC_ARM_REG_CONTROL)
            new_ctrl = (old_ctrl & 0x3) | (0x4 if extended else 0)
            uc.reg_write(arm_const.UC_ARM_REG_CONTROL, new_ctrl)
        uc.reg_write(arm_const.UC_ARM_REG_IPSR, ipsr & 0x1FF)
        uc.reg_write(arm_const.UC_ARM_REG_PC, (pc & ~1) | 1)
        if self.verbose:
            print(f"[exc] return {exc_ret:#x} pc={pc:#x} sp={new_sp:#x} ipsr={ipsr} fp={extended}", flush=True)

    @staticmethod
    def _is_exc_return_pc(pc: int) -> bool:
        return (pc & 0xFFFFFF00) == 0xFFFFFF00

    @staticmethod
    def _thumb_insn_size(uc, pc: int) -> int:
        hw = int.from_bytes(uc.mem_read(pc & ~1, 2), "little")
        return 4 if (hw >> 11) in (0x1D, 0x1E, 0x1F) else 2

    def _hook_intr(self, uc, intno, user_data):
        pc = uc.reg_read(arm_const.UC_ARM_REG_PC)
        if intno == 2:  # SVC
            # PC is already after the SVC instruction. Writing PC in an
            # interrupt hook redirects execution without stopping Unicorn.
            self._enter_exception(EXC_SVC, stacked_pc=pc)
            return
        if self._is_exc_return_pc(pc):
            exc_ret = (pc & ~1) | 1
            self._exception_return(exc_ret)
            # Tail-chain any pending interrupt that is now allowed before
            # executing further instructions of the returned-to context.
            self._dispatch_pending_exception()
            return
        # Unexpected hardware exception (e.g. undefined instruction / hard fault)
        self.unhandled = (intno, pc, uc.reg_read(arm_const.UC_ARM_REG_LR))
        if self.verbose:
            print(f"[intr] UNHANDLED intno={intno} pc={pc:#x} lr={self.unhandled[2]:#x}", flush=True)
        self.stop_reason = f"unhandled_intno_{intno}_pc_{pc:#x}"
        self.halted = True
        uc.emu_stop()

    def _can_take_exception(self, exc_num: int) -> bool:
        uc = self.uc
        if uc.reg_read(arm_const.UC_ARM_REG_PRIMASK) & 1:
            return False
        pr = self._get_priority(exc_num)
        if self.active_exceptions:
            cur_prio = self.active_exceptions[-1]["priority"]
            if pr >= cur_prio:
                return False
        basepri = uc.reg_read(arm_const.UC_ARM_REG_BASEPRI) & 0xFF
        if basepri != 0 and pr >= basepri:
            return False
        return True

    def _dispatch_pending_exception(self) -> bool:
        """Enter at most one pending IRQ if it is allowed to preempt."""
        if self.halted:
            return False
        uc = self.uc
        if uc.reg_read(arm_const.UC_ARM_REG_PRIMASK) & 1:
            return False
        basepri = uc.reg_read(arm_const.UC_ARM_REG_BASEPRI) & 0xFF
        if self.active_exceptions:
            cur_prio = self.active_exceptions[-1]["priority"]
            in_handler = True
        else:
            cur_prio = 256
            in_handler = False
        candidates = []
        # external NVIC IRQs
        pending = self.nvic_pending
        # limit to enabled/pending intersection for candidates
        active_bits = pending & self.nvic_enabled
        while active_bits:
            lsb = active_bits & -active_bits
            irq = lsb.bit_length() - 1
            active_bits ^= lsb
            if 0 <= irq < 240:
                exc = irq + 16
                pr = self._get_priority(exc)
                candidates.append((pr, exc, 'nvic', irq))
        if self.pendsv_pending:
            exc = EXC_PENDSV
            candidates.append((self._get_priority(exc), exc, 'pendsv', None))
        if self.systick_pending and self.systick_irq_enabled:
            exc = EXC_SYSTICK
            candidates.append((self._get_priority(exc), exc, 'systick', None))
        if not candidates:
            return False
        candidates.sort(key=lambda x: (x[0], x[1]))
        for pr, exc, kind, irq in candidates:
            if pr >= cur_prio:
                continue
            if basepri != 0 and pr >= basepri:
                continue
            # allowed: take it
            if kind == 'nvic':
                self.nvic_pending &= ~(1 << irq)
            elif kind == 'pendsv':
                self.pendsv_pending = False
            elif kind == 'systick':
                self.systick_pending = False
            self._enter_exception(exc)
            return True
        return False

    # -----------------------------------------------------------------------
    # Function hooks
    # -----------------------------------------------------------------------
    def _reg(self, name: str) -> int:
        return self.uc.reg_read(getattr(arm_const, name))

    def _set_reg(self, name: str, value: int):
        self.uc.reg_write(getattr(arm_const, name), value & 0xFFFFFFFF)

    def _ret_from_hook(self, retval: Optional[int] = None, retval64: Optional[int] = None):
        if retval is not None:
            self._set_reg("UC_ARM_REG_R0", retval)
        if retval64 is not None:
            self._set_reg("UC_ARM_REG_R0", retval64 & 0xFFFFFFFF)
            self._set_reg("UC_ARM_REG_R1", (retval64 >> 32) & 0xFFFFFFFF)
        lr = self._reg("UC_ARM_REG_LR")
        # If this was a tail-call from a handler, LR can be EXC_RETURN
        if self._is_exc_return_pc(lr & ~1):
            self._exception_return(lr)
        else:
            self.uc.reg_write(arm_const.UC_ARM_REG_PC, lr | 1)
        self.stats["function_hooks"] += 1

    def _hook_function(self, name: str, handler):
        raw = self.symbols.get(name)
        if raw is None:
            if self.verbose:
                print(f"[hook] warning: symbol {name} not found", file=sys.stderr)
            return
        # ELF function symbols in Thumb code carry bit0 set; Unicorn code hook
        # addresses are the even instruction addresses.
        addr = raw & ~1

        def cb(uc, address, size, ud):
            if address == addr:
                handler(uc, address, size)

        self.uc.hook_add(UC_HOOK_CODE, cb, None, addr, addr)

    def _arg(self, n: int) -> int:
        if n < 4:
            return self._reg(f"UC_ARM_REG_R{n}")
        # stack arguments (rare)
        sp = self._reg("UC_ARM_REG_SP")
        return self._read_u32(sp + (n - 4) * 4)

    def _read_mem(self, addr: int, size: int) -> bytes:
        return bytes(self.uc.mem_read(addr, size))

    def _write_mem(self, addr: int, data: bytes):
        self.uc.mem_write(addr, data)

    # ---- EEPROM / SPI flash ----------------------------------------------
    def _hook_eeprom_read(self, uc, addr, size):
        address = self._arg(0) & 0xFFFF
        buf = self._arg(1)
        length = self._arg(2)
        if length < 0 or address + length > len(self.eeprom):
            self._ret_from_hook(0)
            return
        self._write_mem(buf, bytes(self.eeprom[address:address + length]))
        if self.verbose:
            print(f"[hook] EEPROM_Read({address:#x},{length})", flush=True)
        self._ret_from_hook(1)

    def _hook_eeprom_write(self, uc, addr, size):
        address = self._arg(0) & 0xFFFF
        buf = self._arg(1)
        length = self._arg(2)
        if length < 0 or address + length > len(self.eeprom):
            self._ret_from_hook(0)
            return
        self.eeprom[address:address + length] = self._read_mem(buf, length)
        if self.verbose:
            print(f"[hook] EEPROM_Write({address:#x},{length})", flush=True)
        self._ret_from_hook(1)

    def _flash_bounds(self, address: int, length: int) -> Tuple[int, int]:
        return address & 0xFFFFF, length

    def _hook_spi_flash_init(self, uc, addr, size):
        self._ret_from_hook(1)

    def _hook_spi_flash_read(self, uc, addr, size):
        address, length = self._flash_bounds(self._arg(0), self._arg(2))
        buf = self._arg(1)
        if length < 0 or address + length > len(self.spi_flash):
            self._ret_from_hook(0)
            return
        self._write_mem(buf, bytes(self.spi_flash[address:address + length]))
        self._ret_from_hook(1)

    def _hook_spi_flash_write(self, uc, addr, size):
        address, length = self._flash_bounds(self._arg(0), self._arg(2))
        buf = self._arg(1)
        if length < 0 or address + length > len(self.spi_flash):
            self._ret_from_hook(0)
            return
        self.spi_flash[address:address + length] = self._read_mem(buf, length)
        self._ret_from_hook(1)

    def _hook_spi_flash_write_page(self, uc, addr, size):
        address = self._arg(0) & 0xFFFFF
        buf = self._arg(1)
        page = address & ~0xFF
        data = self._read_mem(buf, 256)
        # NOR page program: bytes can only clear bits
        old = self.spi_flash[page:page + 256]
        self.spi_flash[page:page + 256] = bytes(a & b for a, b in zip(old, data))
        self._ret_from_hook(1)

    def _hook_spi_flash_erase_sector(self, uc, addr, size):
        address = self._arg(0) & 0xFF000
        self.spi_flash[address:address + 4096] = b"\xff" * 4096
        self._ret_from_hook(1)

    def _hook_spi_flash_partid(self, uc, addr, size):
        self._ret_from_hook(0x4015)

    def _hook_spi_flash_manufacturer(self, uc, addr, size):
        self._ret_from_hook(0xEF)

    def _hook_spi_flash_status(self, uc, addr, size):
        self._ret_from_hook(0)

    # ---- HR-C6000 SPI model ----------------------------------------------
    def _hrc_read(self, page: int, reg: int, length: int) -> bytes:
        page &= 0x7F
        p = self.hrc_pages.get(page)
        if p is None:
            p = bytearray(256)
            self.hrc_pages[page] = p
        reg &= 0xFF
        if reg + length <= len(p):
            return bytes(p[reg:reg + length])
        out = bytearray(length)
        for i in range(length):
            out[i] = p[(reg + i) & 0xFF]
        return bytes(out)

    def _hrc_write(self, page: int, reg: int, data: bytes):
        page &= 0x7F
        p = self.hrc_pages.get(page)
        if p is None:
            p = bytearray(256)
            self.hrc_pages[page] = p
        reg &= 0xFF
        for i, b in enumerate(data):
            p[(reg + i) & 0xFF] = b
        if page == 0x04:
            # reg 0x82 cleared by writing to 0x83
            if reg == 0x83 or (reg <= 0x83 < reg + len(data)):
                idx = 0x83 - reg
                if 0 <= idx < len(data):
                    self.hrc_page4[0x82] &= (~data[idx]) & 0xFF
            if reg <= 0x50 < reg + len(data):
                # data type selection; nothing special yet
                pass
            if reg == 0x41:
                # TX/RX control; external event generation handled at TS boundary
                pass
            if reg == 0x1F:
                # colour code upper nibble; also update 0x52 readback CC
                cc = (p[0x1F] >> 4) & 0xF
                p[0x52] = (p[0x52] & 0x0F) | (cc << 4)

    def _hook_spi0_write_byte(self, uc, addr, size):
        page, reg, val = self._arg(0) & 0xFF, self._arg(1) & 0xFF, self._arg(2) & 0xFF
        self._hrc_write(page, reg, bytes([val]))
        self._ret_from_hook(0)

    def _hook_spi0_read_byte(self, uc, addr, size):
        page, reg = self._arg(0) & 0xFF, self._arg(1) & 0xFF
        out = self._arg(2)
        data = self._hrc_read(page, reg, 1)
        if out:
            self._write_mem(out, data)
        self._ret_from_hook(0)

    def _hook_spi0_write_array(self, uc, addr, size):
        page, reg = self._arg(0) & 0xFF, self._arg(1) & 0xFF
        buf, length = self._arg(2), self._arg(3) & 0xFF
        if length:
            data = self._read_mem(buf, length)
            self._hrc_write(page, reg, data)
        self._ret_from_hook(0)

    def _hook_spi0_read_array(self, uc, addr, size):
        page, reg = self._arg(0) & 0xFF, self._arg(1) & 0xFF
        out, length = self._arg(2), self._arg(3) & 0xFF
        if length:
            data = self._hrc_read(page, reg, length)
            if out:
                self._write_mem(out, data)
        self._ret_from_hook(0)

    def _hook_spi0_clear_mask(self, uc, addr, size):
        page, reg, mask, val = (self._arg(0) & 0xFF, self._arg(1) & 0xFF,
                                self._arg(2) & 0xFF, self._arg(3) & 0xFF)
        old = self._hrc_read(page, reg, 1)[0]
        new = (val | (old & mask)) & 0xFF
        self._hrc_write(page, reg, bytes([new]))
        self._ret_from_hook(0)

    def _hook_spi1_write_array(self, uc, addr, size):
        page, reg = self._arg(0) & 0xFF, self._arg(1) & 0xFF
        buf, length = self._arg(2), self._arg(3) & 0xFF
        if length:
            self._hrc_write(page, reg, self._read_mem(buf, length))
        self._ret_from_hook(0)

    def _hook_spi1_read_array(self, uc, addr, size):
        page, reg = self._arg(0) & 0xFF, self._arg(1) & 0xFF
        out, length = self._arg(2), self._arg(3) & 0xFF
        if length:
            data = self._hrc_read(page, reg, length)
            if out:
                self._write_mem(out, data)
        self._ret_from_hook(0)

    # ---- AT1846S hooks ----------------------------------------------------
    def _hook_at1846_read(self, uc, addr, size):
        reg = self._arg(0) & 0xFF
        p1, p2 = self._arg(1), self._arg(2)
        val = self.at1846_regs.get(reg, 0)
        if p1:
            self._write_mem(p1, bytes([(val >> 8) & 0xFF]))
        if p2:
            self._write_mem(p2, bytes([val & 0xFF]))
        self._ret_from_hook(0)

    def _hook_at1846_write(self, uc, addr, size):
        reg = self._arg(0) & 0xFF
        v1 = self._arg(1) & 0xFF
        v2 = self._arg(2) & 0xFF
        val = ((v1 << 8) | v2) & 0xFFFF
        self.at1846_regs[reg] = val
        if reg == 0x35:
            self.at1846_tone_log.append((self.virtual_time_us, val))
            if len(self.at1846_tone_log) > 8192:
                self.at1846_tone_log.pop(0)
        self._ret_from_hook(0)

    def _hook_at1846_setclear(self, uc, addr, size):
        reg = self._arg(0) & 0xFF
        mask1 = self._arg(1) & 0xFF
        mask2 = self._arg(2) & 0xFF
        val1 = self._arg(3) & 0xFF
        val2 = self._arg(4) & 0xFF
        old = self.at1846_regs.get(reg, 0)
        oh, ol = (old >> 8) & 0xFF, old & 0xFF
        nh = (val1 | (oh & mask1)) & 0xFF
        nl = (val2 | (ol & mask2)) & 0xFF
        self.at1846_regs[reg] = (nh << 8) | nl
        self._ret_from_hook(0)

    # ---- FTM1 / I2S models -------------------------------------------------
    def _hook_ftm_init(self, uc, addr, size):
        base = self._arg(0)
        cfg = self._arg(1)
        if base == FTM1_BASE and cfg:
            prescale = int.from_bytes(self._read_mem(cfg, 4), "little")
            self.ftm1_prescale_div = 1 << (prescale & 7)
        self._ret_from_hook(0)

    def _hook_ftm_set_period(self, uc, addr, size):
        if self._arg(0) == FTM1_BASE:
            self.ftm1_mod = self._arg(1) & 0xFFFF
        self._ret_from_hook(0)

    def _hook_ftm_enable_int(self, uc, addr, size):
        if self._arg(0) == FTM1_BASE and (self._arg(1) & (1 << 9)):
            self.ftm1_toie = True
        self._ret_from_hook(0)

    def _hook_ftm_disable_int(self, uc, addr, size):
        if self._arg(0) == FTM1_BASE and (self._arg(1) & (1 << 9)):
            self.ftm1_toie = False
        self._ret_from_hook(0)

    def _hook_ftm_start(self, uc, addr, size):
        if self._arg(0) == FTM1_BASE:
            ticks = (self.ftm1_mod + 1) * self.ftm1_prescale_div
            self.ftm1_period_us = ticks * 1_000_000.0 / 120_000_000.0
            if self.ftm1_period_us <= 0.0:
                self.ftm1_period_us = 100.0
            self.ftm1_next_us = self.virtual_time_us + self.ftm1_period_us
            self.ftm1_running = True
        self._ret_from_hook(0)

    def _hook_ftm_stop(self, uc, addr, size):
        if self._arg(0) == FTM1_BASE:
            self.ftm1_running = False
        self._ret_from_hook(0)

    def _hook_ftm_clear(self, uc, addr, size):
        self._ret_from_hook(0)

    def _hook_i2s_reset(self, uc, addr, size):
        self.i2s_rx_addr = None
        self.i2s_rx_len = 0
        self._ret_from_hook(0)

    def _hook_i2s_terminate(self, uc, addr, size):
        self.i2s_rx_addr = None
        self.i2s_rx_len = 0
        self._ret_from_hook(0)

    def _hook_i2s_receive(self, uc, addr, size):
        self.i2s_rx_addr = self._arg(0)
        self.i2s_rx_len = self._arg(1)
        self._ret_from_hook(1)  # bool true: transfer armed

    def _hook_noop(self, uc, addr, size):
        self._ret_from_hook(0)

    def _hook_clock_getfreq(self, uc, addr, size):
        name = self._arg(0)
        if name in (0, 1):          # kCLOCK_CoreSysClk, kCLOCK_PlatClk
            val = self.core_clock_hz
        elif name == 2:             # kCLOCK_BusClk
            val = self.bus_clock_hz
        elif name == 3:             # kCLOCK_FlexBusClk
            val = self.bus_clock_hz
        elif name == 4:             # kCLOCK_FlashClk
            val = self.flash_clock_hz
        elif name == 6:             # kCLOCK_PllFllSelClk (PLL output)
            val = self.core_clock_hz
        else:
            val = 12_288_000 if name in (8, 9, 10) else 1_000
        self._ret_from_hook(val)

    def _set_clock_state(self, mode: int):
        if mode == 66:  # kAPP_PowerModeRun: 12.288 MHz / 7 * 27, bus / 2
            self.core_clock_hz = 47_396_556
            self.bus_clock_hz = 23_698_278
            self.flash_clock_hz = 11_849_139
        elif mode == 67:  # kAPP_PowerModeHsrun: 12.288 MHz / 3 * 29, bus / 2
            self.core_clock_hz = 118_784_000
            self.bus_clock_hz = 59_392_000
            self.flash_clock_hz = 23_756_800
        elif mode == 65:  # kAPP_PowerModeVlpr: 4 MHz
            self.core_clock_hz = 4_000_000
            self.bus_clock_hz = 4_000_000
            self.flash_clock_hz = 800_000
        try:
            self._write_u32(self.addr_SystemCoreClock, self.core_clock_hz)
        except Exception:
            pass

    def _hook_set_clock(self, uc, addr, size):
        self._set_clock_state(67)
        self._ret_from_hook(0)

    def _hook_clock_set_run_mode(self, uc, addr, size):
        self._set_clock_state(self._arg(0) & 0xFF)
        self._ret_from_hook(0)

    def _hook_adc_get_voltage(self, uc, addr, size):
        self._ret_from_hook(80)

    def _hook_get_vox(self, uc, addr, size):
        self._ret_from_hook(0)

    def _hook_get_temp(self, uc, addr, size):
        self._ret_from_hook(20)

    def _hook_keyboard_read(self, uc, addr, size):
        self._ret_from_hook(self.keyboard_scancode & 0xFFFFF)

    def _hook_display_is_lit(self, uc, addr, size):
        self._ret_from_hook(1)

    def _hook_uc_render_rows(self, uc, addr, size):
        self._ret_from_hook(0)

    def _hook_codec_noop(self, uc, addr, size):
        # codecDecode/Encode return void; codecEncodeInit leaves zeros (not used by SMS)
        self._ret_from_hook(0)

    def _setup_function_hooks(self):
        h = self._hook_function
        # startup / clocks / power
        h("SystemInit", self._hook_noop)
        h("BOARD_BootClockHSRUN", self._hook_set_clock)
        h("clockManagerInit", self._hook_noop)
        h("clockManagerSetRunMode", self._hook_clock_set_run_mode)
        h("CLOCK_GetFreq", self._hook_clock_getfreq)
        h("SPIInit", self._hook_noop)
        h("SPI0Setup", self._hook_noop)
        h("SPI1Setup", self._hook_noop)
        h("I2C0Setup", self._hook_noop)
        h("I2C0aInit", self._hook_noop)
        h("init_I2S", self._hook_noop)
        h("setup_I2S", self._hook_noop)
        h("dac_init", self._hook_noop)
        h("adcInit", self._hook_noop)
        h("adcTriggerConversion", self._hook_noop)
        h("USB_DeviceApplicationInit", self._hook_noop)
        h("I2SReset", self._hook_i2s_reset)
        h("I2STerminateTransfers", self._hook_i2s_terminate)
        h("I2STransferTransmit", self._hook_noop)
        h("I2STransferReceive", self._hook_i2s_receive)
        h("I2STerminateReceive", self._hook_i2s_terminate)
        h("I2SPrepareReceive", self._hook_noop)
        h("DAC_SetBufferValue", self._hook_noop)
        h("WDOG_Refresh", self._hook_noop)
        h("WDOG_Init", self._hook_noop)
        h("WDOG_Deinit", self._hook_noop)
        # EEPROM / SPI flash
        h("EEPROM_Read", self._hook_eeprom_read)
        h("EEPROM_Write", self._hook_eeprom_write)
        h("SPI_Flash_init", self._hook_spi_flash_init)
        h("SPI_Flash_read", self._hook_spi_flash_read)
        h("SPI_Flash_write", self._hook_spi_flash_write)
        h("SPI_Flash_writePage", self._hook_spi_flash_write_page)
        h("SPI_Flash_eraseSector", self._hook_spi_flash_erase_sector)
        h("SPI_Flash_readPartID", self._hook_spi_flash_partid)
        h("SPI_Flash_readManufacturer", self._hook_spi_flash_manufacturer)
        h("SPI_Flash_readStatusRegister", self._hook_spi_flash_status)
        # HR-C6000 SPI
        h("SPI0WritePageRegByte", self._hook_spi0_write_byte)
        h("SPI0ReadPageRegByte", self._hook_spi0_read_byte)
        h("SPI0WritePageRegByteArray", self._hook_spi0_write_array)
        h("SPI0ReadPageRegBytAarray", self._hook_spi0_read_array)
        h("SPI0SeClearPageRegByteWithMask", self._hook_spi0_clear_mask)
        h("SPI1WritePageRegByteArray", self._hook_spi1_write_array)
        h("SPI1ReadPageRegByteArray", self._hook_spi1_read_array)
        # AT1846S
        h("AT1846Init", self._hook_noop)
        h("AT1846Postinit", self._hook_noop)
        h("AT1846SReadReg2byte", self._hook_at1846_read)
        h("AT1846SWriteReg2byte", self._hook_at1846_write)
        h("AT1846SetClearReg2byteWithMask", self._hook_at1846_setclear)
        h("AT1846ReadVoxAndMicStrength", self._hook_noop)
        h("AT1846ReadRSSIAndNoise", self._hook_noop)
        h("I2C_AT1846_set_register_with_mask", self._hook_noop)
        h("I2C_AT1846S_send_Settings", self._hook_noop)
        # ADC
        h("adcGetBatteryVoltage", self._hook_adc_get_voltage)
        h("getVOX", self._hook_get_vox)
        h("getTemperature", self._hook_get_temp)
        # display
        h("ucRenderRows", self._hook_uc_render_rows)
        h("displayIsBacklightLit", self._hook_display_is_lit)
        h("displayEnableBacklight", self._hook_noop)
        h("gpioSetDisplayBacklightIntensityPercentage", self._hook_noop)
        # keyboard
        h("keyboardRead", self._hook_keyboard_read)
        # codec/audio
        h("codecInit", self._hook_noop)
        h("codecInitInternalBuffers", self._hook_noop)
        h("codecDecode", self._hook_codec_noop)
        h("codecEncodeBlock", self._hook_codec_noop)
        h("codecEncode", self._hook_codec_noop)

    # -----------------------------------------------------------------------
    # Key / button helpers (high level)
    # -----------------------------------------------------------------------
    def press_key(self, key: str, hold_checks: int = 24, release_checks: int = 3,
                  max_ms: float = 250.0, settle_ms: float = 1.0):
        """Press and release a key, waiting for real keyboard scan events.

        keyboardCheckKeyEvent needs >20 calls with the key held to debounce into
        KEY_PRESS and one call with the key released to deliver KEY_MOD_UP.
        Waiting on actual scan counts makes this independent of slice timing.
        """
        # Let keyboardReset()'s KEY_WAIT_RELEASED state see a released scan
        # before starting the new press.
        self.set_key(None)
        start = self._kbd_checks
        waited = 0.0
        while self._kbd_checks == start and waited < 20.0 and not self.halted:
            self.run_ms(1.0)
            waited += 1.0
        self.set_key(key)
        start = self._kbd_checks
        waited = 0.0
        while (self._kbd_checks - start) < hold_checks and waited < max_ms and not self.halted:
            self.run_ms(1.0)
            waited += 1.0
        self.set_key(None)
        start = self._kbd_checks
        waited = 0.0
        while (self._kbd_checks - start) < release_checks and waited < max_ms and not self.halted:
            self.run_ms(1.0)
            waited += 1.0
        if settle_ms > 0:
            self.run_ms(settle_ms)

    def press_button(self, name: str, hold_ms: float = 40.0, release_ms: float = 10.0):
        self.set_button(name, True)
        self.run_ms(hold_ms)
        self.set_button(name, False)
        self.run_ms(release_ms)

    def boot_to_ui(self, exit_splash_key: str = "red", timeout_ms: float = 1000.0,
                   step_ms: float = 10.0) -> bool:
        """Run until the splash screen is drawn, press a key, and wait for root UI."""
        elapsed = 0.0
        # Wait for the splash screen (screen becomes non-blank)
        while elapsed < timeout_ms and not self.halted:
            self.run_ms(step_ms)
            elapsed += step_ms
            if sum(1 for b in self.get_screen_buffer() if b) > 0 and self.get_menu_stack()[:1] == [0]:
                break
        if self.halted:
            return False
        # Press a key to leave the splash screen immediately
        self.press_key(exit_splash_key)
        elapsed += 32.0
        while elapsed < timeout_ms and not self.halted:
            stack = self.get_menu_stack()
            if stack and stack[0] != 0:
                break
            self.run_ms(step_ms)
            elapsed += step_ms
        self.run_ms(20.0)
        return not self.halted and bool(self.get_menu_stack()) and self.get_menu_stack()[0] != 0

    def goto_sms_menu(self, timeout_ms: float = 200.0) -> bool:
        # From the VFO/root screen: GREEN -> main menu, DOWN x5 -> SMS, GREEN
        if not self.get_menu_stack() or self.get_menu_stack()[0] not in (2, 3):
            return False
        self.press_key("green")
        for _ in range(5):
            self.press_key("down")
        self.press_key("green")
        timeout = 0.0
        while timeout < timeout_ms and not self.halted:
            stack = self.get_menu_stack()
            if len(stack) >= 3 and stack[-1] == 32:  # MENU_SMS_MENU
                return True
            self.run_ms(5.0)
            timeout += 5.0
        return False

    # -----------------------------------------------------------------------
    # HR-C6000 receive burst injection
    # -----------------------------------------------------------------------
    def _hrc_inject_rx_burst(self, rx_data_type: int, payload: bytes,
                             sync_class: int = 2, crc_valid: bool = True,
                             sync_type: int = 0, color_code: int = 1,
                             rpi: int = 0, timecode: Optional[int] = None) -> None:
        """Present one received data burst to the HR-C6000 register interface."""
        if len(payload) > 27:
            raise ValueError("burst payload too long")
        self.hrc_page2[:len(payload)] = payload
        reg51 = ((rx_data_type & 0x0F) << 4) | (sync_class & 0x03)
        if not crc_valid:
            reg51 |= 0x04
        if rpi:
            reg51 |= 0x08
        self.hrc_page4[0x51] = reg51
        self.hrc_page4[0x5F] = (self.hrc_page4[0x5F] & ~0x03) | (sync_type & 0x03)
        tc = self.hrc_timecode if timecode is None else (timecode & 1)
        self.hrc_page4[0x52] = ((color_code & 0x0F) << 4) | ((tc & 1) << 2)
        self.hrc_page4[0x82] |= 0x08  # SYS_INT_RECEIVED_DATA
        self._trigger_portc_pin(PIN_C6000_SYS)

    def inject_rx_data_bursts(self, bursts: List[Tuple[int, bytes]],
                              gap_ms: float = 1.0, timeout_ms: float = 50.0,
                              sync_type: int = 0, color_code: int = 1) -> bool:
        """Feed [(dataTypeNibble, payload), ...] through the HR-C6000 SYS IRQ.

        dataTypeNibble must be 6 (data header), 7 (rate 1/2) or 8 (rate 3/4).
        Returns True if every burst was consumed by the firmware interrupt.
        """
        for dt, payload in bursts:
            self._hrc_inject_rx_burst(dt, payload, sync_type=sync_type, color_code=color_code)
            waited = 0.0
            while (self.hrc_page4[0x82] & 0x08) and waited < timeout_ms and not self.halted:
                self.run_ms(gap_ms)
                waited += gap_ms
            if self.hrc_page4[0x82] & 0x08:
                return False
        return True

    def inject_rx_sms(self, text: str, src: int, dst: Optional[int] = None,
                      group: bool = False, request_ack: bool = False,
                      ip_id: int = 0x1234, tms_seq: int = 0x55,
                      gap_ms: float = 1.0) -> bool:
        """Build a cleartext SMS and inject its header+rate 1/2 bursts."""
        if dst is None:
            dst = self.read_symbol("trxDMRID") & 0xFFFFFF
        frames = sms_util.build_tx_bursts(text, src, dst, group, request_ack, ip_id, tms_seq)
        bursts = [((dt >> 4) & 0x0F, payload) for dt, payload in frames if dt in (0x60, 0x70, 0x80)]
        return self.inject_rx_data_bursts(bursts, gap_ms=gap_ms)

    # -----------------------------------------------------------------------
    # Synchronous firmware function call / APRS helpers
    # -----------------------------------------------------------------------
    def call_function(self, addr: int, args: Sequence[int] = (), max_insns: int = 2_000_000) -> int:
        """Call a firmware function in thread context and return R0.

        Examples: call_function(symbols['SAI_RX_Callback'], (0,0,0,0)).
        Interrupts are masked while the called code runs; hooks inside it work.
        """
        # A Unicorn slice can end in the middle of an exception handler (often
        # PendSV).  Finish any active exception before entering a function.
        guard = 0
        while self.active_exceptions and (not self.halted) and (guard < 1000):
            self.run_slices(1)
            guard += 1
        uc = self.uc
        reg_names = [
            "UC_ARM_REG_R0", "UC_ARM_REG_R1", "UC_ARM_REG_R2", "UC_ARM_REG_R3",
            "UC_ARM_REG_R4", "UC_ARM_REG_R5", "UC_ARM_REG_R6", "UC_ARM_REG_R7",
            "UC_ARM_REG_R8", "UC_ARM_REG_R9", "UC_ARM_REG_R10", "UC_ARM_REG_R11",
            "UC_ARM_REG_R12", "UC_ARM_REG_LR", "UC_ARM_REG_PC", "UC_ARM_REG_XPSR",
            "UC_ARM_REG_MSP", "UC_ARM_REG_PSP", "UC_ARM_REG_CONTROL",
            "UC_ARM_REG_PRIMASK", "UC_ARM_REG_BASEPRI", "UC_ARM_REG_IPSR",
        ]
        saved = {n: uc.reg_read(getattr(arm_const, n)) for n in reg_names}
        was_halted = self.halted
        try:
            for i, v in enumerate(args[:4]):
                uc.reg_write(getattr(arm_const, f"UC_ARM_REG_R{i}"), v & 0xFFFFFFFF)
            uc.reg_write(arm_const.UC_ARM_REG_LR, (TRAMPOLINE_ADDR | 1))
            uc.reg_write(arm_const.UC_ARM_REG_PRIMASK, 1)
            uc.reg_write(arm_const.UC_ARM_REG_BASEPRI, 0)
            uc.reg_write(arm_const.UC_ARM_REG_IPSR, 0)
            uc.reg_write(arm_const.UC_ARM_REG_XPSR, 0x01000000)
            uc.reg_write(arm_const.UC_ARM_REG_PC, (addr & ~1) | 1)
            uc.emu_start((addr & ~1) | 1, 0, count=max_insns)
            self._last_call_pc = uc.reg_read(arm_const.UC_ARM_REG_PC)
            return uc.reg_read(arm_const.UC_ARM_REG_R0)
        finally:
            for n, v in saved.items():
                uc.reg_write(getattr(arm_const, n), v)
            self.halted = was_halted

    def inject_aprs_audio(self, samples: Sequence[int], slot: Optional[int] = None) -> None:
        """Feed 8 kHz PCM samples to the firmware I2S APRS RX callback (10 ms chunks)."""
        cb_sym = self.symbols.get("SAI_RX_Callback")
        if cb_sym is None:
            raise RuntimeError("firmware has no SAI_RX_Callback symbol")
        cb = cb_sym & ~1
        pos = 0
        while pos < len(samples):
            chunk = list(samples[pos:pos + 80])
            pos += 80
            if len(chunk) < 80:
                chunk.extend([0] * (80 - len(chunk)))
            if self.i2s_rx_addr is None or self.i2s_rx_len <= 0:
                raise RuntimeError("firmware APRS I2S capture is not armed")
            data = aprs_util.i2s_stereo_bytes(chunk, slot=slot)
            n = min(len(data), self.i2s_rx_len)
            self._write_mem(self.i2s_rx_addr, data[:n])
            self.call_function(cb, (0, 0, 0, 0))

    def inject_aprs_frame(self, frame: bytes, twist_db: float = 0.0, noise: float = 0.0,
                          slot: Optional[int] = None) -> None:
        """Encode an AX.25 frame as Bell 202 AFSK and feed it to the firmware decoder."""
        levels = aprs_util.encode_nrzi_levels(frame)
        samples = aprs_util.synth_afsk(levels, twist_db=twist_db, noise=noise)
        self.inject_aprs_audio(samples, slot=slot)

    def get_aprs_rx_diag(self) -> Dict[str, int]:
        """Read the firmware APRS RX diagnostic counters."""
        addr = self.symbols.get("aprsRxDiagData")
        if addr is None:
            raise RuntimeError("firmware has no aprsRxDiagData symbol")
        raw = bytes(self.uc.mem_read(addr, 28 * 4))
        names = ("callbacks", "peak", "peak0", "peak1", "lastPeak0", "lastPeak1",
                 "bits", "flags", "crcErrors", "framesOk", "reqFails",
                 "saiRcsr", "saiRcr3", "saiRfr", "dmaErq", "dmaCsr", "dmaCiter",
                 "hrcI2s", "hrcAudio", "hrcMisc",
                 "dmaCr", "dmaErr", "dmaEs", "dmaHrs", "dmaMuxCfg",
                 "dmaAttr", "dmaNbytes", "simScgc")
        return dict(zip(names, struct.unpack("<28I", raw)))

    def decode_aprs_tx_frame(self) -> bytes:
        """Decode the last APRS frame prepared in firmware txBits (with FCS)."""
        count = self.read_symbol("aprsTxBitCount", 2)
        addr = self.symbols["txBits"]
        data = bytes(self.uc.mem_read(addr, (count + 7) // 8))
        levels = [(data[i >> 3] >> (i & 7)) & 1 for i in range(count)]
        return aprs_util.decode_nrzi_levels(levels)

    # -----------------------------------------------------------------------
    # Public state / UI helpers
    # -----------------------------------------------------------------------
    def read_cstring(self, addr: int, maxlen: int = 64) -> str:
        data = bytes(self.uc.mem_read(addr, maxlen))
        end = data.find(b"\0")
        if end >= 0:
            data = data[:end]
        return data.decode("latin-1", "replace")

    def read_symbol(self, name: str, size: int = 4, signed: bool = False) -> int:
        addr = self.symbols[name]
        return int.from_bytes(self.uc.mem_read(addr, size), "little", signed=signed)

    def write_symbol(self, name: str, value: int, size: int = 4):
        addr = self.symbols[name]
        self.uc.mem_write(addr, (value & ((1 << (size * 8)) - 1)).to_bytes(size, "little"))

    def get_menu_number(self) -> int:
        # menuDataGlobal: currentItemIndex,startIndex,endIndex,lightTimer,currentMenuList,
        # controlData{currentMenuNumber, stackPosition, stack[16]}
        addr = self.symbols["menuDataGlobal"]
        data = bytes(self.uc.mem_read(addr, 28 + 16 * 4))
        stack_pos = int.from_bytes(data[24:28], "little", signed=True)
        if 0 <= stack_pos < 16:
            return int.from_bytes(data[28 + stack_pos * 4:32 + stack_pos * 4], "little", signed=True)
        return -1

    def get_menu_stack(self) -> List[int]:
        addr = self.symbols["menuDataGlobal"]
        data = bytes(self.uc.mem_read(addr, 28 + 16 * 4))
        stack_pos = int.from_bytes(data[24:28], "little", signed=True)
        if not (0 <= stack_pos < 16):
            return []
        return [int.from_bytes(data[28 + i * 4:32 + i * 4], "little", signed=True)
                for i in range(stack_pos + 1)]

    def get_message_box_message(self) -> str:
        addr = self.symbols["uiDataGlobal"] + 180  # offsetof(MessageBox.message), sizeof(uiDataGlobal_t)=272
        return self.read_cstring(addr, 51)

    def get_sms_records(self) -> List[dict]:
        return sms_util.parse_sms_records(self.spi_flash)

    def get_aprs_records(self) -> List[dict]:
        return aprs_util.parse_aprs_records(self.spi_flash)

    def get_quicktexts(self) -> List[dict]:
        return sms_util.parse_quicktext_records(self.spi_flash)

    def get_aprs_rx_history(self) -> List[dict]:
        """Return the firmware's decoded APRS monitor history (newest first)."""
        count = self.call_function(self.symbols["aprsRxHistoryCount"] & ~1, ())
        out = []
        get = self.symbols["aprsRxHistoryGet"] & ~1
        for i in range(min(count, 8)):
            ptr = self.call_function(get, (i,))
            if not ptr:
                continue
            raw = bytes(self.uc.mem_read(ptr, 160))
            out.append({
                "src": raw[0:10].split(b"\0", 1)[0].decode("latin-1", "replace"),
                "dst": raw[10:20].split(b"\0", 1)[0].decode("latin-1", "replace"),
                "line": raw[20:148].split(b"\0", 1)[0].decode("latin-1", "replace"),
                "lat_e6": struct.unpack_from("<i", raw, 148)[0],
                "lon_e6": struct.unpack_from("<i", raw, 152)[0],
                "flags": raw[156],
            })
        return out

    def get_screen_buffer(self) -> bytes:
        return bytes(self.uc.mem_read(self.addr_screenBuf, 1024))

    def screenshot_ascii(self, width: int = 64) -> str:
        data = self.get_screen_buffer()
        # downsample by 2 in each direction for readable terminal output
        lines = []
        for y in range(0, SCREEN_H, 2):
            row = []
            for x in range(0, SCREEN_W, 2):
                bits = 0
                for dy in range(2):
                    for dx in range(2):
                        px = x + dx
                        py = y + dy
                        b = data[(py >> 3) * 128 + px]
                        if (b >> (py & 7)) & 1:
                            bits += 1
                row.append("#" if bits >= 2 else (":" if bits else " "))
            lines.append("".join(row))
        return "\n".join(lines)

    def save_screenshot(self, path: str, scale: int = 4):
        if Image is None:
            raise RuntimeError("Pillow not installed; cannot save PNG")
        data = self.get_screen_buffer()
        img = Image.new("1", (SCREEN_W, SCREEN_H), 1)
        px = img.load()
        for y in range(SCREEN_H):
            page = y >> 3
            bit = 1 << (y & 7)
            base = page * 128
            for x in range(SCREEN_W):
                if data[base + x] & bit:
                    px[x, y] = 0
        if scale != 1:
            img = img.resize((SCREEN_W * scale, SCREEN_H * scale), Image.NEAREST)
        img.save(path)

    # -----------------------------------------------------------------------
    # Key / button injection
    # -----------------------------------------------------------------------
    KEYS = {
        "1": 0x00001, "2": 0x00002, "3": 0x00004, "green": 0x00008, "right": 0x00010,
        "4": 0x00020, "5": 0x00040, "6": 0x00080, "up": 0x00100, "left": 0x00200,
        "7": 0x00400, "8": 0x00800, "9": 0x01000, "down": 0x02000,
        "star": 0x08000, "0": 0x10000, "hash": 0x20000, "red": 0x40000,
    }

    def key_scancode(self, key: str) -> int:
        k = str(key).lower()
        if k not in self.KEYS:
            raise KeyError(f"unknown key {key!r}")
        return self.KEYS[k]

    def set_key(self, key: Optional[str]):
        self.keyboard_scancode = 0 if key is None else self.key_scancode(key)

    def set_button(self, name: str, pressed: bool):
        """name: ptt, orange, sk1, sk2"""
        name = name.lower()
        pin_map = {
            "ptt": PIN_PTT,
            "orange": PIN_ORANGE,
            "sk1": PIN_SK1,
            "sk2": PIN_SK2,
        }
        port, pin = pin_map[name]
        if pressed:
            self.gpio_ext_in[port] &= ~(1 << pin)
        else:
            self.gpio_ext_in[port] |= (1 << pin)

    def set_power_switch(self, on: bool):
        port, pin = PIN_POWER_SWITCH
        if on:
            self.gpio_ext_in[port] &= ~(1 << pin)
        else:
            self.gpio_ext_in[port] |= (1 << pin)

    # -----------------------------------------------------------------------
    # Virtual time / HR-C6000 external events
    # -----------------------------------------------------------------------
    def _trigger_portc_pin(self, pin: int):
        self.port_isfr[2] |= (1 << pin)
        self.nvic_pending |= (1 << EXC_PORTC_IRQ)
        self.nvic_pending &= (1 << 240) - 1

    def _hrc_trigger_timeslot(self):
        # update hardware timecode/CC register 0x52
        self.hrc_timecode ^= 1
        cc = (self.hrc_page4[0x1F] >> 4) & 0xF
        if cc == 0:
            cc = 1
        self.hrc_page4[0x52] = ((cc & 0xF) << 4) | (self.hrc_timecode << 2)
        # if a transmit was armed for this timeslot, capture it
        if self.hrc_page4[0x41] & 0x80:
            data_type = self.hrc_page4[0x50]
            payload = bytes(self.hrc_page2[:27])
            burst = {
                "time_ms": self.virtual_time_us // 1000,
                "data_type": data_type,
                "payload": payload,
                "color_code": cc,
                "slot_state": self.read_symbol("slot_state", 4, signed=True) if self.symbols.get("slot_state") else None,
            }
            self.tx_bursts.append(burst)
            if len(self.tx_bursts) > self.max_bursts:
                self.tx_bursts.pop(0)
            self.tx_slots_transmitted += 1
            # consume transmit command bit; firmware re-arms when needed
            self.hrc_page4[0x41] &= ~0x80
            # transmit interrupt pin C16
            self._trigger_portc_pin(PIN_C6000_RF_TX)
        # timeslot interrupt pin C18
        self._trigger_portc_pin(PIN_C6000_TS)

    def _advance_virtual_time(self):
        """Called once after every normal execution slice (100us)."""
        self.slice_count += 1
        self.virtual_time_us += self.slice_time_us
        # PIT0 fires every 100us once enabled
        if self.pit_enabled:
            self.nvic_pending |= (1 << EXC_PIT0_IRQ)
            self.nvic_pending &= (1 << 240) - 1
        # SysTick fires every 1ms once enabled
        if self.slice_count % 10 == 0 and self.systick_running and self.systick_irq_enabled:
            self.systick_pending = True
        # FTM1 periodic overflow -> APRS AFSK bit timer interrupt
        if self.ftm1_running and self.ftm1_toie and self.virtual_time_us >= self.ftm1_next_us:
            self.nvic_pending |= (1 << EXC_FTM1_IRQ)
            self.nvic_pending &= (1 << 240) - 1
            self.ftm1_next_us += self.ftm1_period_us
            if self.ftm1_next_us < self.virtual_time_us - self.ftm1_period_us:
                self.ftm1_next_us = self.virtual_time_us + self.ftm1_period_us
        # External HR-C6000 timeslot pacing
        if self.virtual_time_us >= self.next_slot_time_us:
            self.next_slot_time_us += self.slot_period_us
            if self.next_slot_time_us <= self.virtual_time_us:
                self.next_slot_time_us = self.virtual_time_us + self.slot_period_us
            self._hrc_trigger_timeslot()

    # -----------------------------------------------------------------------
    # Main run loop
    # -----------------------------------------------------------------------
    def run_slices(self, max_slices: int = 1, stop_when=None):
        """Run the CPU for up to max_slices normal 100us slices."""
        uc = self.uc
        done = 0
        while done < max_slices and not self.halted:
            if stop_when is not None and stop_when(self):
                break
            self._dispatch_pending_exception()
            pc = uc.reg_read(arm_const.UC_ARM_REG_PC)
            try:
                uc.emu_start((pc & ~1) | 1, 0, count=self.SLICE_INSTRUCTIONS)
            except UcError as e:
                if not self._handle_uc_error(e):
                    break
                continue
            if self.stop_reason is not None or self.halted:
                break
            self._advance_virtual_time()
            self.stats["slices"] += 1
            done += 1
        return done

    def _handle_uc_error(self, e: UcError) -> bool:
        pc = self.uc.reg_read(arm_const.UC_ARM_REG_PC)
        if self._is_exc_return_pc(pc):
            self._exception_return((pc & ~1) | 1)
            return True
        self.stop_reason = f"uc_error_{e}_pc_{pc:#x}"
        if self.verbose:
            print(f"[run] {self.stop_reason}", flush=True)
        self.halted = True
        return False

    def run_ms(self, ms: int, stop_when=None):
        slices = int(round(ms * 10.0))
        return self.run_slices(slices, stop_when=stop_when)

    def run_until(self, predicate, max_ms: float = 1000.0, step_ms: float = 1.0):
        total = 0.0
        while total < max_ms and not self.halted:
            if predicate(self):
                return True
            if self.stop_reason is not None:
                return False
            n = int(round(step_ms * 10.0))
            if n <= 0:
                n = 1
            ran = self.run_slices(n)
            total += (ran * self.slice_time_us) / 1000.0
            if ran == 0:
                break
        return bool(predicate(self))

    # -----------------------------------------------------------------------
    # Debug / inspection
    # -----------------------------------------------------------------------
    def reset_cpu_state(self):
        uc = self.uc
        uc.reg_write(arm_const.UC_ARM_REG_MSP, self.reset_sp)
        uc.reg_write(arm_const.UC_ARM_REG_PSP, 0x20001000)
        uc.reg_write(arm_const.UC_ARM_REG_CONTROL, 0)
        uc.reg_write(arm_const.UC_ARM_REG_PRIMASK, 0)
        uc.reg_write(arm_const.UC_ARM_REG_BASEPRI, 0)
        uc.reg_write(arm_const.UC_ARM_REG_IPSR, 0)
        uc.reg_write(arm_const.UC_ARM_REG_XPSR, 0x01000000)
        uc.reg_write(arm_const.UC_ARM_REG_PC, self.reset_pc)
        self.active_exceptions.clear()
        self.halted = False
        self.stop_reason = None
        self.unhandled = None

    def cpu_summary(self) -> str:
        return (
            f"pc={self._reg('UC_ARM_REG_PC'):#x} sp={self._reg('UC_ARM_REG_SP'):#x} "
            f"lr={self._reg('UC_ARM_REG_LR'):#x} ipsr={self._reg('UC_ARM_REG_IPSR')} "
            f"primask={self._reg('UC_ARM_REG_PRIMASK'):#x} basepri={self._reg('UC_ARM_REG_BASEPRI'):#x} "
            f"control={self._reg('UC_ARM_REG_CONTROL'):#x} "
            f"time_ms={self.virtual_time_us//1000} slices={self.slice_count} "
            f"menu={self.get_menu_stack()} halted={self.halted} reason={self.stop_reason}"
        )


# ---------------------------------------------------------------------------
# Default fixtures
# ---------------------------------------------------------------------------
def make_default_spi_flash() -> bytearray:
    """Blank 1MB flash with calibration marker + benign calibration data."""
    flash = bytearray(b"\xff" * (1 << 20))
    # Calibration data at 0xF000: marker first 8 bytes, total 0xE0 bytes.
    cal = bytearray(0xE0)
    marker = bytes([0xA0, 0x0F, 0xC0, 0x12, 0xA0, 0x0F, 0xC0, 0x12])
    cal[0:8] = marker
    # Fill remaining calibration bytes with moderate values rather than zero
    # (some values are used as gains; zero would be legal but weird).
    for i in range(8, len(cal)):
        cal[i] = 0x10
    # Power settings table at offset: after four uint16 gains (8) + DACOsc (2) + QMod2 (1) = 11? Actually packed struct likely alignment; don't need exact.
    flash[0x0F000:0x0F000 + len(cal)] = cal
    # Also place a copy in variant location 0x8F000 just in case
    flash[0x8F000:0x8F000 + len(cal)] = cal
    return flash


def make_default_eeprom(
    dmr_id: int = 1234567,
    callsign: str = "TEST",
    initial_menu: int = 2,  # UI_VFO_MODE
    audio_prompt_mode: int = 1,  # beep
    override_tg: int = 0,
    analog_vfo: bool = False,
    aprs_call: Optional[str] = None,
    aprs_ssid: int = 7,
    aprs_comment: str = "OpenGD77 APRS",
    aprs_lat_e6: int = 0,
    aprs_lon_e6: int = 0,
    aprs_pos_valid: bool = False,
    aprs_path_mode: int = 2,
    aprs_bg_rx: bool = False,
    aprs_auto_beacon: bool = False,
    aprs_baud300: bool = False,
    aprs_auto_ack: bool = True,
    aprs_interval_min: int = 10,
) -> bytearray:
    """Create a minimal but valid EEPROM with settings and VFO channels."""
    eeprom = bytearray(b"\xff" * 65536)
    # Callsign at 0xE0 (8 bytes) and DMR ID BCD at 0xE8 (stored byte-swapped LE)
    cs = callsign.encode("ascii")[:8]
    eeprom[0xE0:0xE0 + len(cs)] = cs
    bcd_id = int_to_bcd(dmr_id & 0xFFFFFF)
    # codeplugGetUserDMRID reads a LE uint32 and byteSwap32()s it before
    # bcd2int(), so the EEPROM bytes are the big-endian BCD digits.
    eeprom[0xE8:0xEC] = bcd_id.to_bytes(4, "big")

    write_settings(eeprom, initial_menu=initial_menu, audio_prompt_mode=audio_prompt_mode,
                   override_tg=override_tg,
                   aprs_call=(aprs_call if aprs_call is not None else callsign),
                   aprs_ssid=aprs_ssid, aprs_comment=aprs_comment,
                   aprs_lat_e6=aprs_lat_e6, aprs_lon_e6=aprs_lon_e6,
                   aprs_pos_valid=aprs_pos_valid, aprs_path_mode=aprs_path_mode,
                   aprs_bg_rx=aprs_bg_rx, aprs_auto_beacon=aprs_auto_beacon,
                   aprs_baud300=aprs_baud300, aprs_auto_ack=aprs_auto_ack,
                   aprs_interval_min=aprs_interval_min)

    # VFO A and B channels at 0x7590 and +56
    if analog_vfo:
        vfo_a = make_channel_struct(
            name="APRS", rx_freq=14480000, tx_freq=14480000, digital=False,
            contact=1, rx_group=1, color_code=1, tx_color=1, flags4=0)
    else:
        vfo_a = make_channel_struct(
            name="VFO A", rx_freq=43850000, tx_freq=43850000, digital=True,
            contact=1, rx_group=1, color_code=1, tx_color=1, flags4=0)
    vfo_b = make_channel_struct(
        name="VFO B", rx_freq=14550000, tx_freq=14550000, digital=True,
        contact=1, rx_group=1, color_code=1, tx_color=1, flags4=0)
    eeprom[0x7590:0x7590 + 56] = vfo_a
    eeprom[0x7590 + 56:0x7590 + 112] = vfo_b
    # No regular channels / zones / DTMF contacts in this minimal fixture
    eeprom[0x3780:0x3790] = b"\x00" * 16     # channel in-use header bank 0
    eeprom[0x8010:0x8030] = b"\x00" * 32     # zone in-use packed data
    eeprom[0x02F88:0x02F88 + 32] = b"\xff" * 32
    return eeprom

def make_contact_record(name: str, number: int, call_type: int, reserve1: int = 0x01) -> bytes:
    """Build 24-byte codeplug contact record (name[16], tgNumber[4], callType, callRxTone, ringStyle, reserve1)."""
    rec = bytearray(b"\xff" * 24)
    nb = name.encode("ascii")[:15]
    rec[0:len(nb)] = nb
    # codeplugContactCache uses bcd2int(byteSwap32(tgNumber)) where tgNumber is
    # read little-endian from flash. Set bytes to big-endian BCD so swapped value
    # is little-endian BCD? Let's derive: uint32 field from flash LE bytes b0..b3
    # yields value = b0 | b1<<8 | b2<<16 | b3<<24. byteSwap32(value) turns bytes
    # into b3 | b2<<8 | b1<<16 | b0<<24. bcd2int(byteSwap32) reads BCD digits
    # from least significant nibble upward, i.e. b3 low nibble first. For
    # number 1234568 BCD is 0x01234568; we want byteSwap32(value) = 0x01234568.
    # value = byteSwap32(0x01234568) = 0x68452301; store LE -> 01 23 45 68.
    bcd = int_to_bcd(number & 0xFFFFFF)
    # target swapped value = bcd padded to 32 bits
    val = swap32(bcd)
    rec[16:20] = val.to_bytes(4, "little")
    rec[20] = call_type
    rec[21] = 0xFF  # callRxTone none?
    rec[22] = 0xFF  # ringStyle?
    rec[23] = reserve1
    return bytes(rec)


def make_channel_struct(name: str, rx_freq: int, tx_freq: int, digital: bool = True,
                        contact: int = 1, rx_group: int = 1, color_code: int = 1,
                        tx_color: int = 1, flags4: int = 0) -> bytes:
    """Build 56-byte struct_codeplugChannel_t memory layout as stored in EEPROM."""
    # Offsets (packed? C struct alignment: name[16] offset0; rxFreq uint32 offset16; txFreq 20;
    # chMode 24; libreDMR_Power25; txRefFreq26; tot27; totRekey28; admitCriteria29;
    # rssiThreshold30; scanList31; rxTone uint16 32; txTone 34; voiceEmphasis36;
    # txSignaling37; unmuteRule38; rxSignaling39; artsInterval40; encrypt41;
    # rxColor42; rxGroupList43; txColor44; emgSystem45; contact uint16 46;
    # flag1 48; flag2 49; flag3 50; flag4 51; VFOoffsetFreq uint16 52;
    # VFOflag5 54; sql55. Total 56.
    buf = bytearray(56)
    nb = name.encode("ascii")[:15]
    buf[0:len(nb)] = nb
    buf[len(nb):16] = b"\x00" * (16 - len(nb))
    def put_bcd_u32(off, val):
        bcd = int_to_bcd(val)
        buf[off:off + 4] = bcd.to_bytes(4, "little")
    put_bcd_u32(16, rx_freq)
    put_bcd_u32(20, tx_freq)
    buf[24] = 1 if digital else 0
    buf[25] = 0  # libreDMR_Power 0 = master
    buf[26] = 0
    buf[27] = 0
    buf[28] = 0
    buf[29] = 0
    buf[30] = 0
    buf[31] = 0
    # tones: 0xffff = none
    buf[32:34] = (0xFFFF).to_bytes(2, "little")
    buf[34:36] = (0xFFFF).to_bytes(2, "little")
    buf[36] = 0
    buf[37] = 0
    buf[38] = 0
    buf[39] = 0
    buf[40] = 0
    buf[41] = 0
    buf[42] = color_code & 0xFF
    buf[43] = rx_group & 0xFF
    buf[44] = tx_color & 0xFF
    buf[45] = 0
    buf[46:48] = (contact & 0xFFFF).to_bytes(2, "little")
    buf[48] = 0
    buf[49] = 0
    buf[50] = 0
    buf[51] = flags4 & 0xFF
    buf[52:54] = (0).to_bytes(2, "little")
    buf[54] = 0
    buf[55] = 0
    return bytes(buf)


def write_settings(eeprom: bytearray, initial_menu: int = 2,
                   audio_prompt_mode: int = 1, override_tg: int = 0,
                   sms_ack_wait: int = 0, sms_in_filter: int = 0,
                   tx_freq_limited: int = 0, bitfield_options: int = 0x0000,
                   aprs_call: str = "TEST", aprs_ssid: int = 7,
                   aprs_comment: str = "OpenGD77 APRS",
                   aprs_lat_e6: int = 0, aprs_lon_e6: int = 0,
                   aprs_pos_valid: bool = False, aprs_path_mode: int = 2,
                   aprs_bg_rx: bool = False, aprs_auto_beacon: bool = False,
                   aprs_baud300: bool = False, aprs_auto_ack: bool = True,
                   aprs_interval_min: int = 10) -> None:
    """Write a valid settingsStruct_t at EEPROM 0x6000.

    Offsets verified against the firmware headers with arm-none-eabi-gcc:
    sizeof(settingsStruct_t) == 140 (0x8c), with the packed APRS block at 0x54.
    """
    s = bytearray(140)
    def w32(off, v): s[off:off+4] = (v & 0xFFFFFFFF).to_bytes(4, "little")
    def w16(off, v): s[off:off+2] = (v & 0xFFFF).to_bytes(2, "little")
    def w8(off, v): s[off] = v & 0xFF
    w32(0, 0x475C)                       # magicNumber
    w32(4, override_tg)                  # overrideTG
    w32(8, 0); w32(12, 0)                # vfoScanLow[2]
    w32(16, 0); w32(20, 0)               # vfoScanHigh[2]
    w16(24, 0)                           # currentChannelIndexInZone
    w16(26, 0)                           # currentChannelIndexInAllZone
    w16(28, 0); w16(30, 0); w16(32, 0)   # currentIndexInTRxGroupList[3]
    w16(34, 0)                           # currentZone
    w16(36, 5)                           # keypadTimerLong
    w16(38, 3)                           # keypadTimerRepeat
    w16(40, 4100)                        # userPower
    w16(42, bitfield_options)            # bitfieldOptions
    w8(44, 4)                            # txPowerLevel
    w8(45, 2)                            # txTimeoutBeepX5Secs
    w8(46, 4)                            # beepVolumeDivider
    w8(47, 0x03)                         # beepOptions
    w8(48, 11)                           # micGainDMR
    w8(49, 17)                           # micGainFM
    w8(50, 0)                            # backlightMode
    w8(51, 0)                            # backLightTimeout
    w8(52, 0x12)                         # displayContrast
    w8(53, 100)                          # displayBacklightPercentage
    w8(54, 0)                            # displayBacklightPercentageOff
    w8(55, initial_menu)                 # initialMenuNumber
    w8(56, 0)                            # extendedInfosOnScreen
    w8(57, tx_freq_limited)              # txFreqLimited
    w8(58, 0)                            # scanModePause
    w8(59, 5)                            # scanDelay
    w8(60, 0)                            # scanStepTime
    w8(61, 10); w8(62, 10); w8(63, 10)   # squelchDefaults[3]
    w8(64, 0)                            # currentVFONumber
    w16(66, 0)                           # tsManualOverride
    w8(68, 0)                            # dmrDestinationFilter
    w8(69, 10)                           # dmrCaptureTimeout
    w8(70, 3)                            # dmrCcTsFilter
    w8(71, 1)                            # analogFilterLevel
    w8(72, 0)                            # languageIndex
    w8(73, 0)                            # hotspotType
    w8(74, 1)                            # privateCalls
    w8(75, 0)                            # contactDisplayPriority
    w8(76, 0)                            # splitContact
    w8(77, 20)                           # voxThreshold
    w8(78, 4)                            # voxTailUnits
    w8(79, audio_prompt_mode)            # audioPromptMode
    w8(80, 0)                            # temperatureCalibration
    w8(81, 1)                            # ecoLevel
    w8(82, sms_ack_wait)                 # smsAckWait
    w8(83, sms_in_filter)                # smsInFilter
    # APRS block at offset 0x54 (packed):
    # callsign[7], comment[33], latE6, lonE6, ssid, pathMode, symbol, flags, interval
    call = (aprs_call or "").upper().encode("ascii")[:6]
    s[84:84 + len(call)] = call
    s[84 + len(call)] = 0
    com = aprs_comment.encode("ascii", "replace")[:32]
    s[91:91 + len(com)] = com
    s[91 + len(com)] = 0
    def w32s(off, v): s[off:off + 4] = (int(v) & 0xFFFFFFFF).to_bytes(4, "little")
    w32s(124, aprs_lat_e6)
    w32s(128, aprs_lon_e6)
    s[132] = aprs_ssid & 0x0F
    s[133] = aprs_path_mode & 0x03
    s[134] = ord('>')
    flags = 0
    if aprs_pos_valid: flags |= 0x01
    if aprs_baud300: flags |= 0x02
    if aprs_auto_beacon: flags |= 0x04
    if aprs_bg_rx: flags |= 0x08
    if aprs_auto_ack: flags |= 0x10
    s[135] = flags
    s[136:138] = (max(1, min(60, aprs_interval_min)) & 0xFFFF).to_bytes(2, "little")
    eeprom[0x6000:0x6000 + 140] = s

def put_quicktext(flash: bytearray, slot: int, title: str, text: str) -> None:
    """Write a packed smsQuickTextRecord_t into SPI flash quick-text area."""
    if not (0 <= slot < 10):
        raise ValueError("quick text slot out of range")
    rec = bytearray(b"\xff" * 256)
    rec[0:4] = (0x31544D51).to_bytes(4, "little")  # SMS_QT_MAGIC "QMT1"
    tb = title.encode("ascii", "replace")[:16]
    rec[4:4 + len(tb)] = tb
    rec[4 + len(tb)] = 0
    tb2 = text.encode("ascii", "replace")[:64]
    rec[21:21 + len(tb2)] = tb2
    rec[21 + len(tb2)] = 0
    addr = 0x92000 + slot * 256
    flash[addr:addr + 256] = rec


def make_full_spi_flash(dmr_id: int = 1234567, pc_dest: int = 1234568,
                        quicktext: Optional[Tuple[int, str, str]] = None) -> bytearray:
    flash = make_default_spi_flash()
    # Contact 1 = private call destination with name "PC TEST" (call type PC=1)
    rec = make_contact_record("PC TEST", pc_dest, 1)
    flash[0x87620:0x87620 + 24] = rec
    # RX group list in-use/count cache: blank 0xFF would make every RX group
    # appear valid and its 0xFF-filled contact list would shadown the channel's
    # direct contact. Mark all RX groups unused.
    flash[0x8D620:0x8D620 + 76] = b"\x00" * 76
    if quicktext is not None:
        put_quicktext(flash, quicktext[0], quicktext[1], quicktext[2])
    return flash


def main():
    ap = argparse.ArgumentParser(description="GD-77 OpenGD77 firmware emulator")
    ap.add_argument("--firmware-bin", default="firmware/build/bin/firmware.bin")
    ap.add_argument("--firmware-axf", default="firmware/build/bin/firmware.axf")
    ap.add_argument("--eeprom", default="", help="optional 64 KiB raw EEPROM image")
    ap.add_argument("--spi-flash", default="", help="optional 1 MiB raw SPI flash image")
    ap.add_argument("--mode", choices=("vfo", "splash"), default="vfo",
                    help="vfo: auto-dismiss splash with RED; splash: leave splash visible")
    ap.add_argument("--boot-ms", type=float, default=1000.0,
                    help="timeout for reaching the splash/UI")
    ap.add_argument("--slot-period-ms", type=float, default=30.0,
                    help="simulated DMR timeslot period in ms (30 = realistic, smaller = faster tests)")
    ap.add_argument("--dmr-id", type=int, default=1234567)
    ap.add_argument("--pc-id", type=int, default=1234568)
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--screenshot", default="", help="write final UC1701 screen to PNG")
    ap.add_argument("--no-ascii", action="store_true", help="do not print ASCII screen")
    args = ap.parse_args()

    if args.eeprom:
        with open(args.eeprom, "rb") as f:
            eeprom = bytearray(f.read())
    else:
        eeprom = make_default_eeprom(dmr_id=args.dmr_id)
    if args.spi_flash:
        with open(args.spi_flash, "rb") as f:
            spi_flash = bytearray(f.read())
    else:
        spi_flash = make_full_spi_flash(pc_dest=args.pc_id,
                                        quicktext=(0, "Test", "Hello from GD77"))

    emu = GD77Emulator(args.firmware_bin, args.firmware_axf,
                       eeprom=eeprom, spi_flash=spi_flash,
                       slot_period_ms=args.slot_period_ms, verbose=args.verbose)
    t0 = time.time()
    if args.mode == "vfo":
        ok = emu.boot_to_ui(timeout_ms=args.boot_ms)
        if not ok:
            print(f"boot_to_ui failed: {emu.cpu_summary()}", file=sys.stderr)
    else:
        emu.run_until(lambda e: sum(1 for b in e.get_screen_buffer() if b) > 0,
                      max_ms=args.boot_ms)
    print(f"virtual={emu.virtual_time_us/1000.0:.1f}ms wall={time.time()-t0:.2f}s")
    print(emu.cpu_summary())
    recs = emu.get_sms_records()
    if recs:
        print("SMS records:", recs)
    if args.screenshot:
        emu.save_screenshot(args.screenshot)
        print("screenshot:", args.screenshot)
    if not args.no_ascii:
        print(emu.screenshot_ascii())


if __name__ == "__main__":
    main()
