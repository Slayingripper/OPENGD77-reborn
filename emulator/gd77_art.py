"""Rendering helpers for the GD-77 radio simulator GUI.

The artwork is generated procedurally with Pillow so the repository stays
lightweight and the simulator shell can scale cleanly on any desktop.  The
layout reproduces the Radioddity GD-77 front panel: top antenna and volume
knob, status LEDs, brand plate, twin speaker slots, recessed 128x64 LCD, the
two navigation rows and the 4x3 numeric keypad, plus the side PTT/SK1/SK2
keys.
"""
from __future__ import annotations

import random
from typing import Dict, Iterable, Optional, Sequence, Tuple

from PIL import Image, ImageDraw, ImageFilter, ImageFont

CANVAS_W = 660
CANVAS_H = 920

SCREEN_X = 202
SCREEN_Y = 348
SCREEN_W = 256
SCREEN_H = 128

BODY_BOX = (130, 100, 530, 895)
BEZEL_BOX = (184, 330, 476, 494)

# Key rectangles (x, y, w, h) in final canvas coordinates.
KEY_RECTS: Dict[str, Tuple[int, int, int, int]] = {
    # navigation rows
    "green": (166, 512, 100, 54),
    "up": (280, 512, 100, 54),
    "red": (394, 512, 100, 54),
    "left": (166, 580, 100, 54),
    "down": (280, 580, 100, 54),
    "right": (394, 580, 100, 54),
    # 4x3 keypad
    "1": (166, 649, 73, 59),
    "2": (251, 649, 73, 59),
    "3": (336, 649, 73, 59),
    "star": (421, 649, 73, 59),
    "4": (166, 722, 73, 59),
    "5": (251, 722, 73, 59),
    "6": (336, 722, 73, 59),
    "0": (421, 722, 73, 59),
    "7": (166, 795, 73, 59),
    "8": (251, 795, 73, 59),
    "9": (336, 795, 73, 59),
    "hash": (421, 795, 73, 59),
}

SIDE_RECTS: Dict[str, Tuple[int, int, int, int]] = {
    "ptt": (106, 292, 26, 148),
    "sk1": (106, 458, 26, 44),
    "sk2": (106, 514, 26, 44),
    "orange": (352, 83, 38, 20),
}

KEY_SUBLABELS = {
    "1": ".,?",
    "2": "ABC",
    "3": "DEF",
    "4": "GHI",
    "5": "JKL",
    "6": "MNO",
    "7": "PQRS",
    "8": "TUV",
    "9": "WXYZ",
    "0": "_",
}

FONT_CANDIDATES_BOLD = (
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
    "C:/Windows/Fonts/arialbd.ttf",
)
FONT_CANDIDATES_REGULAR = (
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
    "C:/Windows/Fonts/arial.ttf",
)

_LED_STATE_KEYS = ("green", "red")


def _font(size: int, bold: bool = True) -> ImageFont.ImageFont:
    candidates = FONT_CANDIDATES_BOLD if bold else FONT_CANDIDATES_REGULAR
    for path in candidates:
        try:
            return ImageFont.truetype(path, size)
        except Exception:
            continue
    return ImageFont.load_default()


def _rgb(hex_colour: str) -> Tuple[int, int, int]:
    hex_colour = hex_colour.lstrip("#")
    return tuple(int(hex_colour[i:i + 2], 16) for i in (0, 2, 4))  # type: ignore[return-value]


def _mix(a: Tuple[int, int, int], b: Tuple[int, int, int], t: float) -> Tuple[int, int, int]:
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))  # type: ignore[return-value]


def _vertical_gradient(size: Tuple[int, int], top: Tuple[int, int, int],
                       bottom: Tuple[int, int, int]) -> Image.Image:
    w, h = size
    img = Image.new("RGB", (1, max(1, h)))
    px = img.load()
    for y in range(h):
        px[0, y] = _mix(top, bottom, y / max(1, h - 1))
    return img.resize((w, h))


def _paste_gradient_round_rect(canvas: Image.Image, box: Sequence[int], radius: int,
                               top: Tuple[int, int, int], bottom: Tuple[int, int, int],
                               outline: Optional[Tuple[int, int, int]] = None,
                               outline_width: int = 0) -> None:
    x0, y0, x1, y1 = [int(v) for v in box]
    w, h = max(1, x1 - x0), max(1, y1 - y0)
    grad = _vertical_gradient((w, h), top, bottom)
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, w - 1, h - 1), radius=radius, fill=255)
    canvas.paste(grad, (x0, y0), mask)
    if outline is not None and outline_width > 0:
        ImageDraw.Draw(canvas).rounded_rectangle((x0, y0, x1 - 1, y1 - 1),
                                                 radius=radius, outline=outline,
                                                 width=outline_width)


def _s(v: float, ss: int) -> int:
    return int(round(v * ss))


def _scaled_box(box: Sequence[int], ss: int) -> Tuple[int, int, int, int]:
    x, y, w, h = box
    return (_s(x, ss), _s(y, ss), _s(x + w, ss), _s(y + h, ss))


def _draw_centered_text(draw: ImageDraw.ImageDraw, box: Tuple[int, int, int, int],
                        text: str, font: ImageFont.ImageFont,
                        fill: Tuple[int, int, int], dy: int = 0) -> None:
    x0, y0, x1, y1 = box
    bbox = draw.textbbox((0, 0), text, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    x = (x0 + x1 - tw) // 2 - bbox[0]
    y = (y0 + y1 - th) // 2 - bbox[1] + dy
    draw.text((x, y), text, font=font, fill=fill)


def _draw_handset(draw: ImageDraw.ImageDraw, box: Tuple[int, int, int, int],
                  colour: Tuple[int, int, int], ss: int) -> None:
    """Draw a compact vintage telephone handset icon."""
    x0, y0, x1, y1 = box
    cx, cy = (x0 + x1) // 2, (y0 + y1) // 2
    r = int(min(x1 - x0, y1 - y0) * 0.26)
    # diagonal handle with rounded ends
    a = (cx - r, cy - r)
    b = (cx + r, cy + r)
    w = max(4, int(r * 0.62))
    draw.line((a, b), fill=colour, width=w)
    for p in (a, b):
        draw.ellipse((p[0] - w // 2, p[1] - w // 2, p[0] + w // 2, p[1] + w // 2), fill=colour)
    # earpiece / mouthpiece bars
    e = max(4, int(r * 0.55))
    draw.rounded_rectangle((cx - r - e, cy - r - e // 2, cx - r + e, cy - r + e), radius=e // 2, fill=colour)
    draw.rounded_rectangle((cx + r - e, cy + r - e, cx + r + e, cy + r + e // 2), radius=e // 2, fill=colour)


def _draw_padlock(draw: ImageDraw.ImageDraw, box: Tuple[int, int, int, int],
                  colour: Tuple[int, int, int], ss: int) -> None:
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    body_h = int(h * 0.55)
    body_box = (x0 + int(w * 0.16), y0 + h - body_h, x1 - int(w * 0.16), y1)
    draw.rounded_rectangle(body_box, radius=max(2, w // 10), fill=colour)
    sh = int(w * 0.42)
    sx0 = x0 + (w - sh) // 2
    sy0 = y0
    sy1 = body_box[1] + 2
    draw.arc((sx0, sy0, sx0 + sh, sy1), start=180, end=360, fill=colour, width=max(2, w // 9))


def _draw_return_arrow(draw: ImageDraw.ImageDraw, box: Tuple[int, int, int, int],
                       colour: Tuple[int, int, int], ss: int) -> None:
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    lw = max(2, int(h * 0.2))
    mid_y = y0 + h // 2
    draw.line((x0 + int(w * 0.2), mid_y, x1 - int(w * 0.28), mid_y), fill=colour, width=lw)
    draw.line((x0 + int(w * 0.2), mid_y, x0 + int(w * 0.42), y0 + int(h * 0.15)), fill=colour, width=lw)
    draw.line((x0 + int(w * 0.2), mid_y, x0 + int(w * 0.42), y1 - int(h * 0.15)), fill=colour, width=lw)


def _draw_arrow(draw: ImageDraw.ImageDraw, box: Tuple[int, int, int, int],
                direction: str, colour: Tuple[int, int, int], ss: int) -> None:
    x0, y0, x1, y1 = box
    cx, cy = (x0 + x1) // 2, (y0 + y1) // 2
    s = int(min(x1 - x0, y1 - y0) * 0.22)
    if direction == "up":
        pts = [(cx, cy - s), (cx - s, cy + s), (cx + s, cy + s)]
    elif direction == "down":
        pts = [(cx, cy + s), (cx - s, cy - s), (cx + s, cy - s)]
    elif direction == "left":
        pts = [(cx - s, cy), (cx + s, cy - s), (cx + s, cy + s)]
    else:
        pts = [(cx + s, cy), (cx - s, cy - s), (cx - s, cy + s)]
    draw.polygon(pts, fill=colour)


def _draw_key_icon(image: Image.Image, name: str, box: Tuple[int, int, int, int],
                   ss: int) -> None:
    draw = ImageDraw.Draw(image)
    x0, y0, x1, y1 = box
    white = (245, 248, 250)
    w, h = x1 - x0, y1 - y0
    if name == "green":
        _draw_handset(draw, (x0 + w // 5, y0 + h // 6, x1 - w // 5, y1 - h // 6), white, ss)
    elif name == "red":
        _draw_handset(draw, (x0 + w // 5, y0 + h // 6, x1 - w // 5, y1 - h // 6), white, ss)
    elif name in ("up", "down", "left", "right"):
        _draw_arrow(draw, (x0 + w // 4, y0 + h // 4, x1 - w // 4, y1 - h // 4), name, white, ss)
    elif name == "star":
        f_big = _font(_s(25, ss), True)
        _draw_centered_text(draw, (x0, y0 - _s(6, ss), x1, y1 - _s(9, ss)), "*", f_big, white)
        _draw_padlock(draw, (x0 + w // 2 - _s(7, ss), y1 - _s(20, ss),
                             x0 + w // 2 + _s(7, ss), y1 - _s(8, ss)), white, ss)
    elif name == "hash":
        f_big = _font(_s(23, ss), True)
        _draw_centered_text(draw, (x0, y0 - _s(6, ss), x1, y1 - _s(9, ss)), "#", f_big, white)
        _draw_return_arrow(draw, (x0 + w // 2 - _s(12, ss), y1 - _s(19, ss),
                                  x0 + w // 2 + _s(12, ss), y1 - _s(7, ss)), white, ss)
    elif name in KEY_SUBLABELS:
        f_num = _font(_s(23, ss), True)
        _draw_centered_text(draw, (x0, y0 - _s(5, ss), x1, y0 + _s(31, ss)), name, f_num, white)
        sub = KEY_SUBLABELS[name]
        f_sub = _font(_s(8, ss), True)
        _draw_centered_text(draw, (x0, y0 + _s(32, ss), x1, y1 - _s(6, ss)), sub, f_sub,
                            (220, 226, 232))


def render_key_image(name: str, pressed: bool = False, ss: int = 2) -> Image.Image:
    """Render one physical key with transparent margins around the rounded cap."""
    x, y, w, h = KEY_RECTS[name]
    pad = 4
    img = Image.new("RGBA", (_s(w + pad * 2, ss), _s(h + pad * 2, ss)), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    box = (_s(pad, ss), _s(pad, ss), _s(pad + w, ss), _s(pad + h, ss))
    radius = _s(9, ss)

    if name == "green":
        top, bottom = ((24, 128, 55), (10, 82, 33))
        if pressed:
            top, bottom = ((16, 98, 40), (8, 62, 25))
        outline = (72, 215, 112)
    elif name == "red":
        top, bottom = ((205, 52, 47), (126, 24, 24))
        if pressed:
            top, bottom = ((160, 38, 35), (95, 17, 17))
        outline = (255, 116, 104)
    else:
        top, bottom = ((58, 61, 67), (31, 33, 38))
        if pressed:
            top, bottom = ((41, 43, 48), (22, 24, 28))
        outline = (104, 109, 119)

    # subtle outer edge shadow + cap gradient
    draw.rounded_rectangle((box[0], box[1] + _s(2, ss), box[2], box[3] + _s(2, ss)),
                           radius=radius, fill=(7, 8, 10, 170))
    _paste_gradient_round_rect(img, box, radius, top, bottom, outline=outline, outline_width=max(1, _s(1, ss)))
    draw = ImageDraw.Draw(img)
    # top highlight and lower shade
    if not pressed:
        draw.line((box[0] + radius, box[1] + _s(2, ss), box[2] - radius, box[1] + _s(2, ss)),
                  fill=(255, 255, 255, 70), width=max(1, _s(1, ss)))
    else:
        draw.line((box[0] + radius, box[1] + _s(2, ss), box[2] - radius, box[1] + _s(2, ss)),
                  fill=(0, 0, 0, 90), width=max(1, _s(2, ss)))
    draw.rounded_rectangle((box[0] + _s(2, ss), box[1] + _s(2, ss), box[2] - _s(2, ss), box[3] - _s(2, ss)),
                           radius=max(1, radius - _s(2, ss)), outline=(0, 0, 0, 80),
                           width=max(1, _s(1, ss)))
    _draw_key_icon(img, name, box, ss)
    return img.resize((w + pad * 2, h + pad * 2), Image.LANCZOS)


def render_side_image(name: str, pressed: bool = False, ss: int = 2) -> Image.Image:
    x, y, w, h = SIDE_RECTS[name]
    pad = 6
    img = Image.new("RGBA", (_s(w + pad * 2, ss), _s(h + pad * 2, ss)), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    box = (_s(pad, ss), _s(pad, ss), _s(pad + w, ss), _s(pad + h, ss))
    radius = _s(7, ss)
    if name == "orange":
        top, bottom = ((255, 178, 38), (196, 112, 13))
        outline = (255, 218, 128)
    elif name == "sk2":
        top, bottom = ((54, 111, 224), (27, 66, 160))
        outline = (132, 176, 255)
    else:
        top, bottom = ((62, 65, 72), (25, 27, 31))
        outline = (105, 110, 120)
    if pressed:
        top = tuple(max(0, c - 35) for c in top)
        bottom = tuple(max(0, c - 25) for c in bottom)
    draw.rounded_rectangle((box[0], box[1] + _s(2, ss), box[2], box[3] + _s(2, ss)),
                           radius=radius, fill=(5, 6, 8, 170))
    _paste_gradient_round_rect(img, box, radius, top, bottom, outline=outline, outline_width=max(1, _s(1, ss)))
    draw = ImageDraw.Draw(img)
    if name == "ptt":
        # horizontal moulded grip ribs
        for yy in range(20, h - 16, 14):
            draw.line((box[0] + _s(5, ss), box[1] + _s(yy, ss),
                       box[2] - _s(5, ss), box[1] + _s(yy, ss)),
                      fill=(0, 0, 0, 70), width=max(1, _s(1, ss)))
    label = {"ptt": "PTT", "sk1": "SK1", "sk2": "SK2", "orange": ""}[name]
    if label:
        f = _font(_s(7, ss), True)
        tmp = Image.new("RGBA", (_s(36, ss), _s(12, ss)), (0, 0, 0, 0))
        d2 = ImageDraw.Draw(tmp)
        d2.text((0, 0), label, font=f, fill=(225, 231, 240, 210))
        if name == "ptt":
            tmp = tmp.rotate(90, expand=True)
        else:
            tmp = tmp.rotate(90, expand=True)
        tw, th = tmp.size
        img.alpha_composite(tmp, ((img.width - tw) // 2, (img.height - th) // 2))
    return img.resize((w + pad * 2, h + pad * 2), Image.LANCZOS)


def render_led_image(colour: str, on: bool) -> Image.Image:
    size = 36
    ss = 3
    img = Image.new("RGBA", (size * ss, size * ss), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    base = {"green": (42, 224, 98), "red": (255, 74, 45)}[colour]
    dim = (30, 32, 34)
    if on:
        # glow halo
        glow = Image.new("RGBA", img.size, (0, 0, 0, 0))
        gd = ImageDraw.Draw(glow)
        gd.ellipse(((size // 2 - 13) * ss, (size // 2 - 13) * ss,
                    (size // 2 + 13) * ss, (size // 2 + 13) * ss),
                   fill=(*base, 150))
        glow = glow.filter(ImageFilter.GaussianBlur(5 * ss))
        img.alpha_composite(glow)
        draw = ImageDraw.Draw(img)
        fill = _mix(base, (255, 255, 255), 0.35)
    else:
        fill = dim
    draw.ellipse(((size // 2 - 5) * ss, (size // 2 - 5) * ss,
                  (size // 2 + 5) * ss, (size // 2 + 5) * ss),
                 fill=(*fill, 255), outline=(65, 68, 72, 255), width=ss)
    draw.ellipse(((size // 2 - 3) * ss, (size // 2 - 3) * ss,
                  (size // 2 - 1) * ss, (size // 2 - 1) * ss),
                 fill=(255, 255, 255, 120 if on else 35))
    return img.resize((size, size), Image.LANCZOS)


def _draw_speaker_grille(canvas: Image.Image, box: Sequence[int], ss: int) -> None:
    x0, y0, x1, y1 = [int(v) for v in box]
    radius = _s(18, ss)
    # recessed shadow
    ImageDraw.Draw(canvas).rounded_rectangle((x0, y0, x1, y1), radius=radius, fill=(77, 81, 88, 255))
    inner = (x0 + _s(3, ss), y0 + _s(3, ss), x1 - _s(3, ss), y1 - _s(3, ss))
    _paste_gradient_round_rect(canvas, inner, radius - _s(3, ss),
                               (30, 32, 36), (10, 11, 13),
                               outline=(4, 5, 6, 255), outline_width=_s(2, ss))
    draw = ImageDraw.Draw(canvas)
    # mesh ribs
    for yy in range(inner[1] + _s(8, ss), inner[3] - _s(4, ss), _s(5, ss)):
        draw.line((inner[0] + _s(12, ss), yy, inner[2] - _s(12, ss), yy),
                  fill=(42, 45, 50, 255), width=max(1, _s(1, ss)))
    for xx in range(inner[0] + _s(16, ss), inner[2] - _s(8, ss), _s(12, ss)):
        draw.line((xx, inner[1] + _s(6, ss), xx, inner[3] - _s(6, ss)),
                  fill=(27, 29, 33, 255), width=max(1, _s(1, ss)))
    # highlight along top inner lip
    draw.arc((inner[0] + _s(2, ss), inner[1] + _s(1, ss),
              inner[2] - _s(2, ss), inner[3] - _s(2, ss)),
             start=200, end=340, fill=(90, 94, 102, 255), width=max(1, _s(2, ss)))


def _draw_antenna(canvas: Image.Image, ss: int) -> None:
    # antenna shaft
    shaft = _s(426, ss), _s(20, ss), _s(480, ss), _s(112, ss)
    _paste_gradient_round_rect(canvas, shaft, _s(22, ss),
                               (76, 79, 84), (20, 21, 24),
                               outline=(104, 108, 114, 255), outline_width=_s(2, ss))
    draw = ImageDraw.Draw(canvas)
    # specular stripe
    draw.rounded_rectangle((_s(438, ss), _s(30, ss), _s(448, ss), _s(108, ss)),
                           radius=_s(5, ss), fill=(116, 120, 127, 255))
    draw.rounded_rectangle((_s(463, ss), _s(34, ss), _s(470, ss), _s(104, ss)),
                           radius=_s(3, ss), fill=(44, 46, 50, 255))
    # base collar
    collar = (_s(418, ss), _s(90, ss), _s(488, ss), _s(124, ss))
    _paste_gradient_round_rect(canvas, collar, _s(11, ss),
                               (92, 95, 101), (29, 31, 35),
                               outline=(122, 126, 133, 255), outline_width=_s(2, ss))
    for xx in range(426, 480, 8):
        draw.line((_s(xx, ss), _s(96, ss), _s(xx, ss), _s(118, ss)),
                  fill=(29, 31, 35, 255), width=max(1, _s(1, ss)))


def _draw_knob(canvas: Image.Image, ss: int) -> None:
    # base skirt
    skirt = (_s(165, ss), _s(63, ss), _s(250, ss), _s(116, ss))
    _paste_gradient_round_rect(canvas, skirt, _s(20, ss),
                               (64, 67, 72), (20, 21, 24),
                               outline=(105, 109, 116, 255), outline_width=_s(2, ss))
    # green illuminated ring peeking under the knob
    ring = Image.new("RGBA", canvas.size, (0, 0, 0, 0))
    rd = ImageDraw.Draw(ring)
    rd.ellipse((_s(174, ss), _s(84, ss), _s(241, ss), _s(115, ss)),
               fill=(44, 235, 110, 160))
    ring = ring.filter(ImageFilter.GaussianBlur(_s(4, ss)))
    canvas.alpha_composite(ring)
    draw = ImageDraw.Draw(canvas)
    draw.ellipse((_s(177, ss), _s(88, ss), _s(238, ss), _s(111, ss)),
                 fill=(22, 178, 78, 255))
    # knob cap
    knob = (_s(171, ss), _s(35, ss), _s(244, ss), _s(98, ss))
    _paste_gradient_round_rect(canvas, knob, _s(16, ss),
                               (82, 85, 91), (24, 25, 28),
                               outline=(126, 130, 137, 255), outline_width=_s(2, ss))
    # knurled ribs
    for xx in range(178, 242, 8):
        draw.line((_s(xx, ss), _s(46, ss), _s(xx, ss), _s(88, ss)),
                  fill=(31, 33, 36, 255), width=max(2, _s(2, ss)))
        draw.line((_s(xx + 3, ss), _s(44, ss), _s(xx + 3, ss), _s(86, ss)),
                  fill=(106, 110, 118, 170), width=max(1, _s(1, ss)))
    # top ellipse highlight
    draw.ellipse((_s(176, ss), _s(33, ss), _s(239, ss), _s(51, ss)),
                 fill=(58, 61, 66, 255), outline=(110, 114, 121, 255), width=_s(1, ss))
    draw.ellipse((_s(186, ss), _s(36, ss), _s(221, ss), _s(44, ss)),
                 fill=(86, 90, 97, 255))


def _draw_side_label(canvas: Image.Image, text: str, x: int, y: int, ss: int) -> None:
    draw = ImageDraw.Draw(canvas)
    f = _font(_s(8, ss), True)
    bbox = draw.textbbox((0, 0), text, font=f)
    tw = bbox[2] - bbox[0]
    draw.text((_s(x, ss) - tw, _s(y, ss)), text, font=f, fill=(104, 112, 128, 255))


def build_radio_shell() -> Tuple[Image.Image, Dict[str, Tuple[Image.Image, Image.Image]],
                                 Dict[str, Tuple[Image.Image, Image.Image]],
                                 Dict[str, Image.Image]]:
    """Return the static radio shell plus key/side/LED sprite sets."""
    ss = 2
    W, H = CANVAS_W * ss, CANVAS_H * ss
    canvas = Image.new("RGBA", (W, H), (14, 17, 23, 255))

    # studio backdrop: soft vertical gradient + subtle vignette
    bg = _vertical_gradient((W, H), (28, 33, 43), (10, 12, 17)).convert("RGBA")
    canvas.alpha_composite(bg)
    noise = Image.effect_noise((W, H), 16).convert("L")
    noise_rgba = Image.merge("RGBA", (noise, noise, noise, Image.new("L", (W, H), 12)))
    canvas = Image.alpha_composite(canvas, noise_rgba)
    transp = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    td = ImageDraw.Draw(transp)
    td.ellipse((_s(40, ss), _s(120, ss), _s(620, ss), _s(1200, ss)), fill=(0, 0, 0, 95))
    td.ellipse((_s(80, ss), _s(260, ss), _s(650, ss), _s(1250, ss)), fill=(0, 0, 0, 70))
    transp = transp.filter(ImageFilter.GaussianBlur(_s(36, ss)))
    canvas = Image.alpha_composite(canvas, transp)

    _draw_antenna(canvas, ss)

    # body drop shadow
    shadow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    sd = ImageDraw.Draw(shadow)
    bx0, by0, bx1, by1 = _scaled_box((BODY_BOX[0], BODY_BOX[1], BODY_BOX[2] - BODY_BOX[0],
                                      BODY_BOX[3] - BODY_BOX[1]), ss)
    sd.rounded_rectangle((bx0 - _s(10, ss), by0 + _s(10, ss), bx1 + _s(10, ss), by1 + _s(18, ss)),
                         radius=_s(46, ss), fill=(0, 0, 0, 160))
    shadow = shadow.filter(ImageFilter.GaussianBlur(_s(16, ss)))
    canvas = Image.alpha_composite(canvas, shadow)

    # rubber side grips (drawn behind main shell)
    for gx0, gx1 in ((114, 150), (510, 546)):
        grip = (_s(gx0, ss), _s(214, ss), _s(gx1, ss), _s(832, ss))
        _paste_gradient_round_rect(canvas, grip, _s(16, ss),
                                   (43, 45, 50), (17, 18, 21),
                                   outline=(72, 76, 83, 255), outline_width=_s(2, ss))
        gd = ImageDraw.Draw(canvas)
        for yy in range(240, 812, 18):
            gd.line((_s(gx0 + 5, ss), _s(yy, ss), _s(gx1 - 5, ss), _s(yy, ss)),
                    fill=(22, 23, 26, 255), width=max(1, _s(2, ss)))
            gd.line((_s(gx0 + 5, ss), _s(yy + 3, ss), _s(gx1 - 5, ss), _s(yy + 3, ss)),
                    fill=(64, 68, 75, 120), width=max(1, _s(1, ss)))

    # main body
    body = (bx0, by0, bx1, by1)
    _paste_gradient_round_rect(canvas, body, _s(42, ss),
                               (66, 69, 76), (28, 30, 34),
                               outline=(120, 124, 132, 255), outline_width=_s(3, ss))
    draw = ImageDraw.Draw(canvas)
    # face plate
    face = (_s(151, ss), _s(117, ss), _s(509, ss), _s(878, ss))
    _paste_gradient_round_rect(canvas, face, _s(28, ss),
                               (52, 55, 61), (33, 35, 39),
                               outline=(86, 90, 98, 255), outline_width=_s(2, ss))
    draw = ImageDraw.Draw(canvas)
    # brand plate
    brand_box = (_s(165, ss), _s(126, ss), _s(495, ss), _s(169, ss))
    _paste_gradient_round_rect(canvas, brand_box, _s(7, ss),
                               (10, 11, 13), (3, 4, 5),
                               outline=(118, 122, 130, 255), outline_width=_s(2, ss))
    draw = ImageDraw.Draw(canvas)
    f_brand = _font(_s(25, ss), True)
    f_brand2 = _font(_s(15, ss), True)
    part1, part2 = "OPENGD77", " REBORN"
    b1 = draw.textbbox((0, 0), part1, font=f_brand)
    b2 = draw.textbbox((0, 0), part2, font=f_brand2)
    w1 = b1[2] - b1[0]
    w2 = b2[2] - b2[0]
    total = w1 + w2
    tx = _s(330, ss) - total // 2
    ty = (brand_box[1] + brand_box[3]) // 2
    draw.text((tx, ty - (b1[3] - b1[1]) // 2 - b1[1] - _s(1, ss)), part1, font=f_brand,
              fill=(238, 242, 247, 255))
    draw.text((tx + w1, ty - (b2[3] - b2[1]) // 2 - b2[1] + _s(2, ss)), part2, font=f_brand2,
              fill=(255, 102, 42, 255))

    # speaker grilles
    _draw_speaker_grille(canvas, (_s(178, ss), _s(188, ss), _s(482, ss), _s(235, ss)), ss)
    _draw_speaker_grille(canvas, (_s(178, ss), _s(250, ss), _s(482, ss), _s(297, ss)), ss)

    # LCD bezel and glass
    bezel = (_s(BEZEL_BOX[0], ss), _s(BEZEL_BOX[1], ss),
             _s(BEZEL_BOX[2], ss), _s(BEZEL_BOX[3], ss))
    _paste_gradient_round_rect(canvas, bezel, _s(17, ss),
                               (34, 36, 41), (10, 11, 13),
                               outline=(108, 112, 120, 255), outline_width=_s(2, ss))
    draw = ImageDraw.Draw(canvas)
    scr_box = (_s(SCREEN_X, ss), _s(SCREEN_Y, ss),
               _s(SCREEN_X + SCREEN_W, ss), _s(SCREEN_Y + SCREEN_H, ss))
    _paste_gradient_round_rect(canvas, scr_box, _s(5, ss),
                               (24, 48, 66), (13, 30, 44),
                               outline=(5, 8, 11, 255), outline_width=_s(2, ss))
    # soft backlight spill around the screen
    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.rounded_rectangle((scr_box[0] - _s(6, ss), scr_box[1] - _s(6, ss),
                          scr_box[2] + _s(6, ss), scr_box[3] + _s(6, ss)),
                         radius=_s(9, ss), fill=(128, 194, 235, 80))
    glow = glow.filter(ImageFilter.GaussianBlur(_s(8, ss)))
    canvas = Image.alpha_composite(canvas, glow)

    # key wells and side button recesses
    draw = ImageDraw.Draw(canvas)
    for name, (x, y, w, h) in KEY_RECTS.items():
        draw.rounded_rectangle((_s(x - 3, ss), _s(y - 3, ss),
                                _s(x + w + 3, ss), _s(y + h + 3, ss)),
                               radius=_s(11, ss), fill=(16, 17, 20, 255),
                               outline=(78, 82, 90, 255), width=_s(1, ss))
    for name, (x, y, w, h) in SIDE_RECTS.items():
        if name == "orange":
            draw.rounded_rectangle((_s(x - 2, ss), _s(y - 2, ss),
                                    _s(x + w + 2, ss), _s(y + h + 2, ss)),
                                   radius=_s(8, ss), fill=(20, 21, 24, 255))
        else:
            draw.rounded_rectangle((_s(x - 2, ss), _s(y - 2, ss),
                                    _s(x + w + 3, ss), _s(y + h + 2, ss)),
                                   radius=_s(8, ss), fill=(17, 18, 21, 255))

    # top LEDs recess
    for lx in (262, 304):
        draw.ellipse((_s(lx - 9, ss), _s(90, ss), _s(lx + 9, ss), _s(108, ss)),
                     fill=(12, 13, 15, 255), outline=(98, 102, 110, 255), width=_s(1, ss))

    _draw_knob(canvas, ss)
    _draw_side_label(canvas, "PTT", 92, 354, ss)
    _draw_side_label(canvas, "SK1", 92, 470, ss)
    _draw_side_label(canvas, "SK2", 92, 526, ss)

    # fine plastic grain over body
    grain = Image.effect_noise((W, H), 9).convert("L")
    grain_col = Image.merge("RGBA", (grain, grain, grain, Image.new("L", (W, H), 9)))
    body_mask = Image.new("L", (W, H), 0)
    ImageDraw.Draw(body_mask).rounded_rectangle(body, radius=_s(42, ss), fill=255)
    grain_layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    grain_layer.paste(grain_col, (0, 0), body_mask)
    canvas = Image.alpha_composite(canvas, grain_layer)

    shell = canvas.resize((CANVAS_W, CANVAS_H), Image.LANCZOS).convert("RGB")

    key_images: Dict[str, Tuple[Image.Image, Image.Image]] = {}
    for name in KEY_RECTS:
        key_images[name] = (render_key_image(name, pressed=False, ss=2),
                            render_key_image(name, pressed=True, ss=2))

    side_images: Dict[str, Tuple[Image.Image, Image.Image]] = {}
    for name in SIDE_RECTS:
        side_images[name] = (render_side_image(name, pressed=False, ss=2),
                             render_side_image(name, pressed=True, ss=2))

    led_images = {
        "green_off": render_led_image("green", False),
        "green_on": render_led_image("green", True),
        "red_off": render_led_image("red", False),
        "red_on": render_led_image("red", True),
    }
    return shell, key_images, side_images, led_images


def render_lcd(screen_buf: bytes, width: int = SCREEN_W, height: int = SCREEN_H,
               invert: bool = False) -> Image.Image:
    """Render the firmware's 128x64 monochrome LCD buffer as a lit LCD panel."""
    bg_top = (202, 226, 242)
    bg_bottom = (176, 207, 230)
    fg = (10, 22, 32)
    panel = Image.new("RGB", (128, 64), bg_top)
    px = panel.load()
    for y in range(64):
        col = _mix(bg_top, bg_bottom, y / 63.0)
        for x in range(128):
            px[x, y] = col
    data = bytes(screen_buf)
    for y in range(64):
        page = y >> 3
        bit = 1 << (y & 7)
        base = page * 128
        for x in range(128):
            if base + x < len(data):
                on = bool(data[base + x] & bit)
                if invert:
                    on = not on
                if on:
                    px[x, y] = fg
    # subtle LCD pixel grid + glass sheen
    grid = Image.new("RGBA", (128, 64), (0, 0, 0, 0))
    gd = ImageDraw.Draw(grid)
    for y in range(0, 64, 2):
        gd.line((0, y, 127, y), fill=(0, 0, 0, 12))
    for x in range(0, 128, 2):
        gd.line((x, 0, x, 63), fill=(0, 0, 0, 9))
    gd.polygon([(0, 0), (70, 0), (24, 64), (0, 64)], fill=(255, 255, 255, 14))
    panel = Image.alpha_composite(panel.convert("RGBA"), grid).convert("RGB")
    if (width, height) != (128, 64):
        panel = panel.resize((width, height), Image.NEAREST)
    return panel


def compose_preview(screen_buf: bytes, red_led: bool = False, green_led: bool = True,
                    lcd_invert: bool = False) -> Image.Image:
    """Compose a complete static simulator image (used for docs/tests)."""
    shell, key_images, side_images, led_images = build_radio_shell()
    out = shell.copy().convert("RGBA")
    draw = ImageDraw.Draw(out)
    lcd = render_lcd(screen_buf, invert=lcd_invert)
    out.paste(lcd, (SCREEN_X, SCREEN_Y))
    # LEDs
    for colour, x, on in (("green", 262, green_led), ("red", 304, red_led)):
        led = led_images[f"{colour}_{'on' if on else 'off'}"]
        out.alpha_composite(led, (x - led.width // 2, 99 - led.height // 2))
    # keys
    for name, (x, y, w, h) in KEY_RECTS.items():
        normal = key_images[name][0].convert("RGBA")
        out.alpha_composite(normal, (x - 4, y - 4))
    for name, (x, y, w, h) in SIDE_RECTS.items():
        normal = side_images[name][0].convert("RGBA")
        out.alpha_composite(normal, (x - 6, y - 6))
    return out.convert("RGB")
