#!/usr/bin/env python3
"""Interactive GD-77 radio simulator GUI for OPENGD77-reborn.

The simulator renders a photorealistic GD-77 front panel backed by the real
firmware running in the Unicorn-based MK22F emulator.  Every key, side button,
LED and the 128x64 LCD is live and clickable.
"""
from __future__ import annotations

import argparse
import queue
import sys
import tempfile
import threading
import time
import tkinter as tk
from pathlib import Path
from typing import Dict, Optional

from PIL import Image, ImageTk

try:
    from . import gd77_art as art
    from . import gd77_emulator as emu_mod
except Exception:
    import gd77_art as art
    import gd77_emulator as emu_mod


MENU_NAMES = {
    0: "Splash",
    1: "Power off",
    2: "VFO",
    3: "Channel",
    4: "Main menu",
    5: "Contacts",
    6: "Zone list",
    7: "Radio info",
    8: "Firmware info",
    9: "Number entry",
    10: "TX screen",
    11: "RSSI",
    12: "Last heard",
    13: "Options",
    14: "Display",
    15: "Sound",
    16: "Credits",
    17: "Channel details",
    18: "Hotspot",
    19: "CPS",
    20: "Channel quick menu",
    21: "VFO quick menu",
    22: "Lock screen",
    23: "Contact list",
    24: "DTMF contacts",
    25: "Contact quicklist",
    26: "Contact list submenu",
    27: "Contact details",
    28: "New contact",
    29: "Language",
    30: "Private call",
    31: "Message box",
    32: "SMS",
    33: "SMS compose",
    34: "SMS inbox",
    35: "SMS sent",
    36: "SMS message",
    37: "SMS quick text",
    38: "SMS quick text edit",
    39: "SMS options",
    40: "APRS",
    41: "APRS beacon",
    42: "APRS compose",
    43: "APRS inbox",
    44: "APRS sent",
    45: "APRS message",
    46: "APRS monitor",
    47: "APRS settings",
    48: "APRS text editor",
    49: "APRS coordinate editor",
}

# Keyboard shortcuts matching the physical GD-77 keys.
KEY_BINDINGS = {
    "Up": "up",
    "Down": "down",
    "Left": "left",
    "Right": "right",
    "Return": "green",
    "KP_Enter": "green",
    "Escape": "red",
    "BackSpace": "red",
    "g": "green",
    "G": "green",
    "r": "red",
    "R": "red",
}

SIDE_BINDINGS = {
    "F1": "sk1",
    "F2": "sk2",
    "F3": "orange",
    "space": "ptt",
}

CHAR_KEYS = {
    "0": "0", "1": "1", "2": "2", "3": "3", "4": "4",
    "5": "5", "6": "6", "7": "7", "8": "8", "9": "9",
    "*": "star", "#": "hash",
}


class EmulatorWorker:
    """Runs the emulator in a background thread and processes UI input."""

    def __init__(self, emu: emu_mod.GD77Emulator):
        self.emu = emu
        self.lock = threading.Lock()
        self.actions: "queue.Queue[tuple]" = queue.Queue()
        self.running = True
        self._button_down_at: Dict[str, int] = {}
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def stop(self):
        self.running = False

    def queue_key(self, key: str):
        self.actions.put(("key", key))

    def queue_button(self, button: str, pressed: bool):
        self.actions.put(("button", button, pressed))

    def snapshot(self):
        with self.lock:
            emu = self.emu
            red = green = 0
            addr = emu.symbols.get("LEDsState")
            if addr is not None:
                try:
                    leds = bytes(emu.uc.mem_read(addr, 2))
                    red, green = leds[0] & 1, leds[1] & 1
                except Exception:
                    pass
            tx = False
            try:
                tx = bool(emu.read_symbol("trxTransmissionEnabled", 1) or
                          emu.read_symbol("aprsTxActive", 1))
            except Exception:
                pass
            return {
                "screen": emu.get_screen_buffer(),
                "menu": emu.get_menu_stack(),
                "time_ms": emu.virtual_time_us / 1000.0,
                "halted": emu.halted,
                "reason": emu.stop_reason,
                "tx": tx,
                "red_led": bool(red or tx),
                "green_led": bool(green),
                "records": len(emu.get_sms_records()),
                "aprs_records": len(emu.get_aprs_records()),
            }

    def _run(self):
        while self.running:
            processed = False
            try:
                action = self.actions.get_nowait()
            except queue.Empty:
                action = None
            if action is not None:
                processed = True
                kind = action[0]
                with self.lock:
                    emu = self.emu
                    if not emu.halted:
                        if kind == "key":
                            emu.press_key(action[1])
                        elif kind == "button":
                            button, pressed = action[1], action[2]
                            if pressed:
                                self._button_down_at[button] = emu.virtual_time_us
                                emu.set_button(button, True)
                            else:
                                down_at = self._button_down_at.pop(button, None)
                                if down_at is not None:
                                    held_ms = (emu.virtual_time_us - down_at) / 1000.0
                                    if held_ms < 40.0:
                                        emu.run_ms(40.0 - held_ms)
                                emu.set_button(button, False)
                                emu.run_ms(8.0)
            with self.lock:
                if not self.emu.halted:
                    self.emu.run_slices(8)
            if processed:
                # Keep the GUI responsive while giving firmware time to scan
                # the pressed key before the next queued action.
                time.sleep(0.0005)
            else:
                time.sleep(0.001)


class GD77Gui:
    def __init__(self, emu: emu_mod.GD77Emulator):
        self.emu = emu
        self.worker = EmulatorWorker(emu)
        self.last_screen: Optional[bytes] = None
        self.last_leds = (False, False)
        self.lcd_photo: Optional[ImageTk.PhotoImage] = None
        self.shell_photo: Optional[ImageTk.PhotoImage] = None
        self.key_photos: Dict[str, tuple] = {}
        self.key_items: Dict[str, int] = {}
        self.key_pressed: Dict[str, bool] = {}
        self.key_release_timers: Dict[str, str] = {}
        self.side_photos: Dict[str, tuple] = {}
        self.side_items: Dict[str, int] = {}
        self.side_pressed: Dict[str, bool] = {}
        self.held_keyboard: set = set()

        self.root = tk.Tk()
        self.root.title("OPENGD77-reborn · GD-77 Simulator")
        self.root.configure(bg="#0f1218")
        self.root.resizable(False, False)
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)

        self._build_ui()
        self.root.bind("<KeyPress>", self._on_key_press)
        self.root.bind("<KeyRelease>", self._on_key_release)
        self.root.bind("<ButtonRelease-1>", self._on_global_release)
        self.root.after(30, self._update_ui)

    # ------------------------------------------------------------------ UI
    def _build_ui(self):
        root = self.root
        shell, key_images, side_images, self.led_images = art.build_radio_shell()
        self.key_images = key_images
        self.side_images = side_images
        self.led_photos = {k: ImageTk.PhotoImage(v) for k, v in self.led_images.items()}

        canvas_bg = tk.Frame(root, bg="#0f1218", padx=0, pady=0)
        canvas_bg.pack()
        self.canvas = tk.Canvas(canvas_bg, width=art.CANVAS_W, height=art.CANVAS_H,
                                bg="#0f1218", highlightthickness=0, bd=0)
        self.canvas.pack()

        self.shell_photo = ImageTk.PhotoImage(shell)
        self.canvas.create_image(0, 0, anchor="nw", image=self.shell_photo)

        # status LEDs
        self.led_green_item = self.canvas.create_image(262, 99, anchor="center",
                                                       image=self.led_photos["green_off"])
        self.led_red_item = self.canvas.create_image(304, 99, anchor="center",
                                                     image=self.led_photos["red_off"])

        # LCD live image
        lcd0 = art.render_lcd(bytes(1024))
        self.lcd_photo = ImageTk.PhotoImage(lcd0)
        self.lcd_item = self.canvas.create_image(art.SCREEN_X, art.SCREEN_Y, anchor="nw",
                                                 image=self.lcd_photo)

        # backlight glow around LCD
        self.canvas.create_rectangle(art.SCREEN_X - 2, art.SCREEN_Y - 2,
                                     art.SCREEN_X + art.SCREEN_W + 1,
                                     art.SCREEN_Y + art.SCREEN_H + 1,
                                     outline="#5e8ba6", width=1)

        # physical keys
        for name, (x, y, w, h) in art.KEY_RECTS.items():
            normal, pressed = key_images[name]
            n_photo = ImageTk.PhotoImage(normal)
            p_photo = ImageTk.PhotoImage(pressed)
            self.key_photos[name] = (n_photo, p_photo)
            item = self.canvas.create_image(x - 4, y - 4, anchor="nw", image=n_photo,
                                            tags=("key", f"key_{name}"))
            self.key_items[name] = item
            self.key_pressed[name] = False
            self.canvas.tag_bind(item, "<ButtonPress-1>",
                                 lambda ev, k=name: self._mouse_key_down(k))
            self.canvas.tag_bind(item, "<ButtonRelease-1>",
                                 lambda ev, k=name: self._mouse_key_up(k))

        # side buttons
        for name, (x, y, w, h) in art.SIDE_RECTS.items():
            normal, pressed = side_images[name]
            n_photo = ImageTk.PhotoImage(normal)
            p_photo = ImageTk.PhotoImage(pressed)
            self.side_photos[name] = (n_photo, p_photo)
            item = self.canvas.create_image(x - 6, y - 6, anchor="nw", image=n_photo,
                                            tags=("side", f"side_{name}"))
            self.side_items[name] = item
            self.side_pressed[name] = False
            self.canvas.tag_bind(item, "<ButtonPress-1>",
                                 lambda ev, k=name: self._side_down(k))
            self.canvas.tag_bind(item, "<ButtonRelease-1>",
                                 lambda ev, k=name: self._side_up(k))

        # mouse wheel over the radio acts like the channel/frequency knob
        self.canvas.bind("<Button-4>", lambda ev: self._wheel_key("up"))
        self.canvas.bind("<Button-5>", lambda ev: self._wheel_key("down"))
        self.canvas.bind("<MouseWheel>",
                         lambda ev: self._wheel_key("up" if ev.delta > 0 else "down"))

        # slim status / controls strip
        bar = tk.Frame(root, bg="#0f1218", padx=10, pady=6)
        bar.pack(fill="x")
        self.status_var = tk.StringVar(value="Booting radio…")
        self.status_label = tk.Label(bar, textvariable=self.status_var, bg="#0f1218",
                                     fg="#8b97a8", font=("TkFixedFont", 9), anchor="w")
        self.status_label.pack(side="left", fill="x", expand=True)
        tk.Button(bar, text="Save screen", bg="#252a33", fg="#e7ecf3",
                  activebackground="#3a4250", activeforeground="#ffffff",
                  relief="flat", padx=8, pady=3, command=self.save_screenshot).pack(side="right", padx=(6, 0))
        tk.Button(bar, text="Quit", bg="#252a33", fg="#e7ecf3",
                  activebackground="#3a4250", activeforeground="#ffffff",
                  relief="flat", padx=8, pady=3, command=self.on_close).pack(side="right")

        hint = tk.Label(root, text="Click keys or use keyboard: arrows · Enter=Green · Esc=Red · digits · F1=SK1 · F2=SK2 · F3=Orange · Space=PTT · wheel=UP/DOWN",
                        bg="#0f1218", fg="#566172", font=("TkDefaultFont", 8))
        hint.pack(fill="x", pady=(0, 5))

    # --------------------------------------------------------------- visuals
    def _set_key_visual(self, name: str, pressed: bool):
        if name not in self.key_photos:
            return
        self.key_pressed[name] = pressed
        photo = self.key_photos[name][1 if pressed else 0]
        self.canvas.itemconfigure(self.key_items[name], image=photo)
        x, y, w, h = art.KEY_RECTS[name]
        self.canvas.coords(self.key_items[name], x - 4, y - (3 if pressed else 4))

    def _flash_key(self, name: str, duration_ms: int = 130):
        self._set_key_visual(name, True)
        old = self.key_release_timers.pop(name, None)
        if old is not None:
            try:
                self.root.after_cancel(old)
            except Exception:
                pass
        self.key_release_timers[name] = self.root.after(
            duration_ms, lambda k=name: self._release_key_visual(k))

    def _release_key_visual(self, name: str):
        self.key_release_timers.pop(name, None)
        self._set_key_visual(name, False)

    def _mouse_key_down(self, name: str):
        self._set_key_visual(name, True)
        self.worker.queue_key(name)

    def _mouse_key_up(self, name: str):
        if not self.key_pressed.get(name, False):
            return
        # Keep the visual press briefly so a fast click is visible.
        old = self.key_release_timers.pop(name, None)
        if old is not None:
            try:
                self.root.after_cancel(old)
            except Exception:
                pass
        self.key_release_timers[name] = self.root.after(
            90, lambda k=name: self._release_key_visual(k))

    def _set_side_visual(self, name: str, pressed: bool):
        if name not in self.side_photos:
            return
        self.side_pressed[name] = pressed
        photo = self.side_photos[name][1 if pressed else 0]
        self.canvas.itemconfigure(self.side_items[name], image=photo)
        x, y, w, h = art.SIDE_RECTS[name]
        dx = 2 if (pressed and name != "orange") else 0
        dy = 1 if (pressed and name == "orange") else 0
        self.canvas.coords(self.side_items[name], x - 6 + dx, y - 6 + dy)

    def _side_down(self, name: str):
        if self.side_pressed.get(name, False):
            return
        self._set_side_visual(name, True)
        self.worker.queue_button(name, True)

    def _side_up(self, name: str):
        if not self.side_pressed.get(name, False):
            return
        self._set_side_visual(name, False)
        self.worker.queue_button(name, False)

    def _on_global_release(self, event):
        for name, pressed in list(self.side_pressed.items()):
            if pressed:
                self._side_up(name)

    # --------------------------------------------------------------- events
    def _tap_key(self, key: str):
        self._flash_key(key)
        self.worker.queue_key(key)

    def _wheel_key(self, key: str):
        self._tap_key(key)
        return "break"

    def _on_key_press(self, event):
        keysym = event.keysym
        char = event.char
        if keysym in ("space", "F1", "F2", "F3"):
            side = SIDE_BINDINGS[keysym]
            if keysym not in self.held_keyboard:
                self.held_keyboard.add(keysym)
                self._side_down(side)
            return "break"
        if keysym in KEY_BINDINGS:
            key = KEY_BINDINGS[keysym]
            if keysym not in self.held_keyboard:
                self.held_keyboard.add(keysym)
                self._tap_key(key)
            return "break"
        if len(char) == 1 and char in CHAR_KEYS:
            if char not in self.held_keyboard:
                self.held_keyboard.add(char)
                self._tap_key(CHAR_KEYS[char])
            return "break"
        return None

    def _on_key_release(self, event):
        keysym = event.keysym
        if keysym in ("space", "F1", "F2", "F3"):
            self.held_keyboard.discard(keysym)
            self._side_up(SIDE_BINDINGS[keysym])
            return "break"
        self.held_keyboard.discard(keysym)
        char = event.char
        if len(char) == 1:
            self.held_keyboard.discard(char)
        return None

    def save_screenshot(self):
        path = Path(tempfile.gettempdir()) / f"gd77_simulator_{int(time.time())}.png"
        snap = self.worker.snapshot()
        try:
            img = art.compose_preview(snap["screen"], red_led=snap["red_led"],
                                      green_led=snap["green_led"])
            img.save(path)
            self.status_var.set(f"Saved: {path}")
        except Exception as exc:
            self.status_var.set(f"Screenshot failed: {exc}")

    # ---------------------------------------------------------------- update
    def _update_ui(self):
        if not self.root.winfo_exists():
            return
        snap = self.worker.snapshot()
        if snap["screen"] != self.last_screen:
            self.last_screen = snap["screen"]
            lcd = art.render_lcd(snap["screen"])
            self.lcd_photo = ImageTk.PhotoImage(lcd)
            self.canvas.itemconfigure(self.lcd_item, image=self.lcd_photo)

        leds = (snap["red_led"], snap["green_led"])
        if leds != self.last_leds:
            self.last_leds = leds
            self.canvas.itemconfigure(self.led_red_item,
                                      image=self.led_photos["red_on" if leds[0] else "red_off"])
            self.canvas.itemconfigure(self.led_green_item,
                                      image=self.led_photos["green_on" if leds[1] else "green_off"])

        menu = snap["menu"]
        if menu:
            names = [MENU_NAMES.get(m, f"Menu {m}") for m in menu]
            menu_text = " > ".join(names)
        else:
            menu_text = "…"
        status = (f"{menu_text}   t={snap['time_ms'] / 1000.0:5.1f}s   "
                  f"SMS={snap['records']}   APRS={snap['aprs_records']}")
        if snap["tx"]:
            status += "   TX"
        if snap["halted"]:
            status += f"   HALTED: {snap['reason']}"
        self.status_var.set(status)
        self.root.after(35, self._update_ui)

    def on_close(self):
        self.worker.stop()
        try:
            self.root.destroy()
        except Exception:
            pass

    def run(self):
        self.root.mainloop()


def main():
    here = Path(__file__).resolve().parent
    root = here.parent
    ap = argparse.ArgumentParser(description="OPENGD77-reborn GD-77 radio simulator")
    ap.add_argument("--firmware-bin", default=str(root / "firmware/build/bin/firmware.bin"))
    ap.add_argument("--firmware-axf", default=str(root / "firmware/build/bin/firmware.axf"))
    ap.add_argument("--eeprom", default="", help="optional 64 KiB raw EEPROM image")
    ap.add_argument("--spi-flash", default="", help="optional 1 MiB raw SPI flash image")
    ap.add_argument("--mode", choices=("vfo", "splash"), default="vfo",
                    help="vfo: boot to VFO and dismiss splash automatically; splash: stop at splash")
    ap.add_argument("--dmr-id", type=int, default=1234567)
    ap.add_argument("--pc-id", type=int, default=1234568)
    ap.add_argument("--slot-period-ms", type=float, default=30.0)
    ap.add_argument("--instructions", type=int, default=None,
                    help="optional per-slice instruction budget (default emulator value)")
    args = ap.parse_args()

    if not Path(args.firmware_bin).exists() or not Path(args.firmware_axf).exists():
        print("Firmware artifacts not found; build RADIO=GD77 first.", file=sys.stderr)
        sys.exit(2)
    if args.eeprom:
        with open(args.eeprom, "rb") as f:
            eeprom = bytearray(f.read())
    else:
        eeprom = emu_mod.make_default_eeprom(dmr_id=args.dmr_id, analog_vfo=True,
                                             aprs_call="N0CALL", aprs_ssid=7)
    if args.spi_flash:
        with open(args.spi_flash, "rb") as f:
            spi_flash = bytearray(f.read())
    else:
        spi_flash = emu_mod.make_full_spi_flash(pc_dest=args.pc_id,
                                                quicktext=(0, "Test", "Hello from GD77"))
    emu = emu_mod.GD77Emulator(args.firmware_bin, args.firmware_axf, eeprom=eeprom,
                               spi_flash=spi_flash, slot_period_ms=args.slot_period_ms)
    if args.instructions:
        emu.SLICE_INSTRUCTIONS = max(50, args.instructions)
    if args.mode == "vfo":
        if not emu.boot_to_ui(timeout_ms=1000.0):
            print(f"Warning: didn't reach VFO: {emu.cpu_summary()}", file=sys.stderr)
    else:
        emu.run_until(lambda e: sum(1 for b in e.get_screen_buffer() if b) > 0, max_ms=1000.0)
    gui = GD77Gui(emu)
    gui.run()


if __name__ == "__main__":
    main()
