#!/usr/bin/env python3
"""Dev aid: pixel-exact mockups of the Notes app (see docs/notes-app.md).

Every screen is drawn at the device's logical 160x144 with the REAL LVGL fonts:
this parses ext/lvgl/src/font/lv_font_*.c and blits the 4bpp glyph bitmaps
using LVGL v8's own placement, advance, kerning and letter-space arithmetic.
Text widths, key sizes and how many lines fit are therefore what the firmware
will produce. The chrome (bars, cards, keys) comes from the geometry constants
below, which are the numbers the doc specifies. The bars are an approximation
of the theme's layout, so they may sit a pixel off.

    python3 tools/mockup_notes.py      # writes docs/notes-app/*.png

Each screen is saved at 2x (what the 320x288 panel actually shows: every UI
pixel is a 2x2 block on glass), plus one labelled contact sheet at 3x.
Does not touch firmware.
"""

import os
import re

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONT_DIR = os.path.join(ROOT, "ext", "lvgl", "src", "font")
OUT_DIR = os.path.join(ROOT, "docs", "notes-app")

W, H = 160, 144


# ----------------------------------------------------------------- fonts ----
class LvFont:
    """An lv_font_conv C file, rendered the way lv_draw_sw_letter does it."""

    def __init__(self, name):
        with open(os.path.join(FONT_DIR, name + ".c"), encoding="utf-8") as f:
            src = f.read()
        bm = re.search(r"glyph_bitmap\[\]\s*=\s*\{(.*?)\n\};", src, re.S).group(1)
        bm = re.sub(r"/\*.*?\*/", "", bm, flags=re.S)
        self.bmp = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)", bm))
        dsc = re.search(r"glyph_dsc\[\]\s*=\s*\{(.*?)\n\};", src, re.S).group(1)
        self.glyphs = [tuple(int(v) for v in m.groups()) for m in re.finditer(
            r"\.bitmap_index = (\d+), \.adv_w = (\d+), \.box_w = (\d+), "
            r"\.box_h = (\d+), \.ofs_x = (-?\d+), \.ofs_y = (-?\d+)", dsc)]
        lists = {}
        for m in re.finditer(r"static const uint16_t (unicode_list_\d+)\[\]\s*=\s*\{(.*?)\};",
                             src, re.S):
            lists[m.group(1)] = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)", m.group(2))]
        self.cmaps = []
        for m in re.finditer(r"\.range_start = (\d+), \.range_length = (\d+), "
                             r"\.glyph_id_start = (\d+),\s*\.unicode_list = (\w+)", src):
            lst = None if m.group(4) == "NULL" else lists[m.group(4)]
            self.cmaps.append((int(m.group(1)), int(m.group(2)), int(m.group(3)), lst))
        self.line_height = int(re.search(r"\.line_height = (\d+)", src).group(1))
        self.base_line = int(re.search(r"\.base_line = (\d+)", src).group(1))
        ks = re.search(r"\.kern_scale = (\d+)", src)
        self.kern_scale = int(ks.group(1)) if ks else 0
        rc = re.search(r"\.right_class_cnt\s*= (\d+)", src)
        self.rcnt = int(rc.group(1)) if rc else 0
        self.lmap = self._arr(src, "kern_left_class_mapping")
        self.rmap = self._arr(src, "kern_right_class_mapping")
        self.kvals = self._arr(src, "kern_class_values")

    @staticmethod
    def _arr(src, name):
        m = re.search(name + r"\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
        return [int(x) for x in re.findall(r"-?\d+", m.group(1))] if m else []

    def gid(self, cp):
        for start, length, gstart, lst in self.cmaps:
            off = cp - start
            if 0 <= off < length:
                if lst is None:
                    return gstart + off
                if off in lst:
                    return gstart + lst.index(off)
        return 0

    def _kern(self, ga, gb):
        if not self.kvals or not self.rcnt:
            return 0
        la = self.lmap[ga] if ga < len(self.lmap) else 0
        rb = self.rmap[gb] if gb < len(self.rmap) else 0
        if not la or not rb:
            return 0
        i = (la - 1) * self.rcnt + (rb - 1)
        return self.kvals[i] if i < len(self.kvals) else 0

    def _advances(self, text):
        ids = [self.gid(ord(c)) for c in text]
        out = []
        for i, g in enumerate(ids):
            kv = self._kern(g, ids[i + 1]) if i + 1 < len(ids) else 0
            out.append((g, (self.glyphs[g][1] + ((kv * self.kern_scale) >> 4) + 8) >> 4))
        return out

    def width(self, text, ls=0):
        """lv_txt_get_width: every advance plus letter_space, minus the last one."""
        adv = self._advances(text)
        return sum(a for _, a in adv) + ls * max(len(adv) - 1, 0)

    def glyph_box(self, ch):
        _, _, bw, bh, ox, oy = self.glyphs[self.gid(ord(ch))]
        return bw, bh, ox, oy

    def draw(self, img, x, y, text, color, clip=None, ls=0):
        """y = top of the line box, as an LVGL label places it. Returns the pen
        position after the last glyph (where a caret goes)."""
        px = img.load()
        cx0, cy0, cx1, cy1 = clip if clip else (0, 0, img.width - 1, img.height - 1)
        pen = x
        for n, (g, adv) in enumerate(self._advances(text)):
            bi, _, bw, bh, ox, oy = self.glyphs[g]
            gx = pen + ox
            gy = y + (self.line_height - self.base_line) - bh - oy
            for i in range(bw * bh):
                byte = self.bmp[bi + i // 2]
                a = (byte >> 4) if i % 2 == 0 else (byte & 0x0F)
                if not a:
                    continue
                X, Y = gx + i % bw, gy + i // bw
                if cx0 <= X <= cx1 and cy0 <= Y <= cy1:
                    px[X, Y] = blend(px[X, Y], color, a * 17)
            pen += adv + (ls if n < len(text) - 1 else 0)
        return pen


def blend(bg, fg, a):
    return tuple((f * a + b * (255 - a)) // 255 for f, b in zip(fg, bg))


F10 = LvFont("lv_font_nunito_medium_10")      # UI_FONT_10
F28 = LvFont("lv_font_nunito_28")             # UI_FONT_28 (Steps big number)

SYM_LEFT, SYM_RIGHT = "", ""
SYM_UP, SYM_DOWN = "", ""
SYM_NEW_LINE, SYM_DIR = "", ""


def bold10(img, x, y, text, color, clip=None):
    """The note title: faux bold with ZERO font data. The same UI_FONT_10 text
    is drawn twice, 1 px apart, both with letter_space 1 so the thickened
    strokes keep the regular face's gaps. On the device this is one label that
    draws itself a second time, 1 px right, from its draw event."""
    F10.draw(img, x, y, text, color, clip=clip, ls=1)
    return F10.draw(img, x + 1, y, text, color, clip=clip, ls=1)


def bold10_width(text):
    return F10.width(text, ls=1) + 1


# ---------------------------------------------------------------- colours ----
def hexc(v):
    return ((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF)


WHITE = hexc(0xFFFFFF)
BLACK = hexc(0x000000)
BAR_BG = hexc(0xE0E0E0)        # create_top_bar / create_bottom_bar
BAR_FG = hexc(0x202020)
GREY_TXT = hexc(0x909090)      # Steps "steps today" caption
CARD = hexc(0xF0F0F0)          # note card fill
HILITE = hexc(0xFFE45C)        # selected line / menu row: yellow highlighter
KB_BG = hexc(0xB0B0B0)         # keyboard tray (Peter: grey bg)
KEY = WHITE                    # Peter: white keys, black characters
KEY_SEL = hexc(0x1E88E5)       # Peter: blue key selection inside a tile
TXT = hexc(0x101010)


# ------------------------------------------------------------- primitives ----
def rect(img, x0, y0, x1, y1, fill):
    ImageDraw.Draw(img).rectangle((x0, y0, x1, y1), fill=fill)


def rrect(img, x0, y0, x1, y1, r, fill, ring=0):
    """Anti-aliased rounded rect (inclusive coords), like LVGL's radius draw.
    ring > 0 draws only an outline that many px thick."""
    S = 8
    w, h = x1 - x0 + 1, y1 - y0 + 1
    m = Image.new("L", (w * S, h * S), 0)
    d = ImageDraw.Draw(m)
    d.rounded_rectangle((0, 0, w * S - 1, h * S - 1), radius=r * S, fill=255)
    if ring:
        d.rounded_rectangle((ring * S, ring * S, (w - ring) * S - 1, (h - ring) * S - 1),
                            radius=max(r - ring, 0) * S, fill=0)
    m = m.resize((w, h), Image.BOX)
    img.paste(Image.new("RGB", (w, h), fill), (x0, y0), m)


def alpha_map(img, x, y, rows, color):
    px = img.load()
    for j, row in enumerate(rows):
        for i, c in enumerate(row):
            a = 0 if c in ". " else (int(c, 16) * 17 if c != "#" else 255)
            if a:
                px[x + i, y + j] = blend(px[x + i, y + j], color, a)


# Shift has no FontAwesome glyph in UI_FONT_10, so the firmware carries it as a
# tiny ALPHA_4BIT image (the page-dot technique). Hollow = off, solid = on.
SHIFT_OFF = ["...#...", "..#.#..", ".#...#.", "##...##", "..#.#..", "..#.#..", "..###.."]
SHIFT_ON = ["...#...", "..###..", ".#####.", "#######", "..###..", "..###..", "..###.."]

# Page dots, copied from ui_page_dot_on_map / _off_map in sd.h.
DOT_ON = ["0CFC0", "CFFFC", "FFFFF", "CFFFC", "0CFC0"]
DOT_OFF = ["0BDB0", "B808B", "D000D", "B808B", "0BDB0"]


# ----------------------------------------------------------------- chrome ----
# The bars' labels are aligned 5 px inside each bar's CONTENT area, and the
# default theme pads a bar by 13 px plus its 1 px border -- so on the device
# the text runs from x = 19 to x = 141 (122 px for left + right together).
BAR_TX0, BAR_TX1 = 19, 141


def top_bar(img, title="Pico Pal", status="7:52PM  50%"):
    rect(img, 0, 0, W - 1, 19, BAR_BG)
    rect(img, 0, 19, W - 1, 19, BLACK)
    sx = BAR_TX1 + 1 - F10.width(status)
    F10.draw(img, BAR_TX0, 4, title, BAR_FG, clip=(BAR_TX0, 0, sx - 7, 19))
    F10.draw(img, sx, 4, status, BAR_FG)


def bottom_bar(img, left="", right="", pages=0, page=0):
    rect(img, 0, 124, W - 1, H - 1, BAR_BG)
    rect(img, 0, 124, W - 1, 124, BLACK)
    if pages > 1:
        strip = (pages - 1) * 7 + 5
        x0 = (W - strip) // 2
        rect(img, x0, 124, x0 + strip - 1, 124, BAR_BG)   # the gap cut in the rule
        for p in range(pages):
            dots = DOT_ON if p == page else DOT_OFF
            col = BLACK if p == page else blend(WHITE, BLACK, 178)
            alpha_map(img, x0 + p * 7, 122, dots, col)
    F10.draw(img, BAR_TX0, 129, left, BAR_FG)
    F10.draw(img, BAR_TX1 + 1 - F10.width(right), 129, right, BAR_FG)


def picker_bar(img, sort="Date", on_plus=False, pages=0, page=0):
    # Start sorts, Select opens the item menu. Select does nothing on the +
    # cell, so its hint is hidden there. "Start: Sort Date" + "Select: Menu"
    # is 140 px against the bar's 122, so the sort hint doesn't name the mode
    # (Peter's pick). `sort` only changes the order the cards are drawn in.
    bottom_bar(img, "" if on_plus else "Select: Menu", "Start: Sort", pages, page)


def blank():
    return Image.new("RGB", (W, H), WHITE)


# ---------------------------------------------------------------- picker -----
LIST_Y = 22          # first row of the ROM list (ui_menu_list_create +7)
ROW = 11             # one list row = UI_FONT_10 line height
CARD_X0, CARD_X1 = 6, W - 7
CARD_H = 2 * ROW     # Peter's spec: every cell is two rows tall


def card_y(k):
    # 0.5 row pad, then cell(2) gap(1) cell(2) gap(1) cell(2), 0.5 row pad = 9 rows
    return LIST_Y + ROW // 2 + k * (CARD_H + ROW)


def card(img, k, selected):
    y = card_y(k)
    rrect(img, CARD_X0, y, CARD_X1, y + CARD_H - 1, 4, CARD)
    if selected:   # outline OUTSIDE the card (LVGL outline_pad 1, width 1)
        rrect(img, CARD_X0 - 2, y - 2, CARD_X1 + 2, y + CARD_H + 1, 6, BLACK, ring=1)
    return y


def note_card(img, k, title, date, selected=False):
    y = card(img, k, selected)
    F10.draw(img, CARD_X0 + 5, y + 1, title, TXT, clip=(CARD_X0 + 5, y, CARD_X1 - 5, y + CARD_H))
    F10.draw(img, CARD_X1 - 5 - F10.width(date), y + 11, date, GREY_TXT)


def folder_card(img, k, name, count, selected=False, archive=False):
    y = card(img, k, selected)
    x = F10.draw(img, CARD_X0 + 5, y + 1, SYM_DIR, GREY_TXT if archive else hexc(0xE0A000))
    F10.draw(img, x + 3, y + 1, name, GREY_TXT if archive else TXT)
    F10.draw(img, CARD_X1 - 5 - F10.width(count), y + 11, count, GREY_TXT)


def plus_card(img, selected=True, chooser=None):
    y = card(img, 0, selected)
    cx = (CARD_X0 + CARD_X1) // 2
    if chooser is None:
        bw, bh, ox, oy = F28.glyph_box("+")
        top = y + (CARD_H - bh) // 2
        F28.draw(img, cx - F28.width("+") // 2, top - (F28.line_height - F28.base_line - bh - oy),
                 "+", TXT)
        return
    F10.draw(img, cx - F10.width("+") // 2, y + 0, "+", TXT)
    for i, word in enumerate(("Note", "Folder")):
        wx = CARD_X0 + (CARD_X1 - CARD_X0) * (1 + 2 * i) // 4 - F10.width(word) // 2
        if i == chooser:
            rrect(img, wx - 4, y + 10, wx + F10.width(word) + 3, y + 20, 3, KEY_SEL)
            F10.draw(img, wx, y + 10, word, WHITE)
        else:
            F10.draw(img, wx, y + 10, word, TXT)


def screen_picker():
    img = blank()
    top_bar(img)
    plus_card(img, selected=True)
    note_card(img, 1, "Groceries", "@Sun Nov 29th 2026")
    folder_card(img, 2, "Life", "4 notes")
    picker_bar(img, on_plus=True, pages=4, page=0)
    return img


def screen_picker_new():
    img = blank()
    top_bar(img)
    plus_card(img, selected=True, chooser=0)
    note_card(img, 1, "Groceries", "@Sun Nov 29th 2026")
    folder_card(img, 2, "Life", "4 notes")
    picker_bar(img, on_plus=True, pages=4, page=0)
    return img


def screen_picker_page2():
    img = blank()
    top_bar(img)
    note_card(img, 0, "Starlight setlist", "@Fri Nov 27th 2026")
    note_card(img, 1, "Ideas for the cart app menu", "@Thu Nov 26th 2026", selected=True)
    note_card(img, 2, "Journal", "@Tue Oct 27th 2026")
    picker_bar(img, pages=4, page=1)
    return img


def screen_picker_name_sort():
    # Worst case for the bottom bar: the longer sort label beside Select: Menu.
    img = blank()
    top_bar(img)
    note_card(img, 0, "Gym routine", "@Mon Nov 2nd 2026")
    note_card(img, 1, "Ideas for the cart app menu", "@Thu Nov 26th 2026")
    note_card(img, 2, "Journal", "@Tue Oct 27th 2026", selected=True)
    picker_bar(img, sort="Name", pages=4, page=1)
    return img


def screen_folder():
    img = blank()
    top_bar(img, title="Life")
    plus_card(img, selected=False)
    note_card(img, 1, "Wedding speech", "@Sat Nov 14th 2026", selected=True)
    note_card(img, 2, "Gym routine", "@Mon Nov 2nd 2026")
    picker_bar(img, pages=2, page=0)
    return img


def screen_item_menu():
    img = blank()
    top_bar(img)
    rows = ["Archive", "Move to Folder ->", "Delete"]
    for i, text in enumerate(rows):
        y = LIST_Y + i * ROW
        if i == 0:
            # First row: highlight rounded on its TOP corners only, to the pane
            # radius (ui_list_row_edges in sd.h).
            tmp = Image.new("RGB", (W, ROW + 7), WHITE)
            rrect(tmp, 0, 0, W - 1, ROW + 6, 7, HILITE)
            img.paste(tmp.crop((0, 0, W, ROW)), (0, y))
        F10.draw(img, 13, y, text, TXT)
    bottom_bar(img, "A: Select", "B: Back")
    return img


# ---------------------------------------------------------------- editor -----
TEXT_X0, TEXT_X1 = 5, W - 6
TEXT_Y0 = LIST_Y        # the editor's first row: the same body as the picker (y 22)


def wrap(text, font, width):
    words, lines, cur = text.split(" "), [], ""
    for w in words:
        t = (cur + " " + w) if cur else w
        if font.width(t) <= width or not cur:
            cur = t
        else:
            lines.append(cur)
            cur = w
    lines.append(cur)
    return lines


def caret(img, x, y, h=9):
    rect(img, x, y + 1, x, y + h, BLACK)


def body_rows(body):
    return sum(len(wrap(p, F10, TEXT_X1 - TEXT_X0)) if p else 1 for p in body)


def draw_note(img, title, date, body, sel, y_bottom, scroll=0,
              title_placeholder=False, caret_line=None, date_field=None):
    """Title (bold 10 px) / right-aligned grey @date / wrapped body, from y=22
    down from y=22, skipping `scroll` px. sel: 0 = title, 1 = date, 2+ = body index + 2."""
    y = TEXT_Y0 - scroll
    clip = (0, TEXT_Y0, W - 1, y_bottom)
    # title
    if sel == 0:
        rect(img, 0, max(y, TEXT_Y0), W - 1, min(y + ROW - 1, y_bottom), HILITE)
    if y + ROW > TEXT_Y0:
        end = bold10(img, TEXT_X0, y, title, GREY_TXT if title_placeholder else TXT, clip=clip)
        if caret_line == 0:
            caret(img, TEXT_X0 if title_placeholder else end + 1, y)
    y += ROW
    # @ date
    if sel == 1:
        rect(img, 0, max(y, TEXT_Y0), W - 1, min(y + ROW - 1, y_bottom), HILITE)
    if y + ROW > TEXT_Y0:
        parts = date_field or [(date, False)]
        x = TEXT_X1 - F10.width("".join(p for p, _ in parts))
        for text, on in parts:
            if on:
                rrect(img, x - 1, y, x + F10.width(text), y + ROW - 1, 2, KEY_SEL)
            x = F10.draw(img, x, y, text, WHITE if on else GREY_TXT, clip=clip)
    y += ROW
    # body
    for i, para in enumerate(body):
        lines = wrap(para, F10, TEXT_X1 - TEXT_X0) if para else [""]
        h = ROW * len(lines)
        if sel == i + 2:
            rect(img, 0, max(y, TEXT_Y0), W - 1, min(y + h - 1, y_bottom), HILITE)
        for j, ln in enumerate(lines):
            if y + ROW > TEXT_Y0 and y <= y_bottom:
                end = F10.draw(img, TEXT_X0, y, ln, TXT, clip=clip)
                if caret_line == i + 2 and j == len(lines) - 1:
                    caret(img, end + 1, y)
            y += ROW


BODY = [
    "Milk, eggs, bread",
    "Coffee beans - the good ones from the market",
    "Batteries for the remote",
    "Birthday card for Sam",
    "Dish soap",
    "Rice",
    "Olive oil",
    "Paper towels",
]


def screen_editor():
    img = blank()
    top_bar(img)
    draw_note(img, "Groceries", "@Sun Nov 29th 2026", BODY, sel=3, y_bottom=123)
    bottom_bar(img, "A: Edit", "B: Back")
    return img


# -------------------------------------------------------------- keyboard -----
KEY_W, KEY_H, KEY_GAP = 11, 12, 1
TILE_W = 3 * KEY_W + 2 * KEY_GAP           # 35
TILE_GAP, KB_MARGIN = 4, 4                 # 4 + 4*35 + 3*4 + 4 = 160
KB_H = 61                                  # 3 pad, 12, 4, 38, 4 pad (2 px off the bezel)
KB_Y = H - KB_H                            # 83
NUM_Y = KB_Y + 3                           # number row
LET_Y = NUM_Y + KEY_H + 4                  # first letter row

NUM_TILES = [["1", "2", "3"], ["4", "5", "6"], ["7", "8", "9"], ["LEFT", "0", "RIGHT"]]
LET_TILES = [
    [["q", "w", "e"], ["a", "s", "d"], ["z", "x", "c"]],
    [["r", "t", "y"], ["f", "g", "h"], ["v", "b", "n"]],
    [["u", "i", "o"], ["j", "k", "l"], ["m", ",", "."]],
    [["p", "!", "?"], [":", "ENTER", "UP"], ["-", "SHIFT", "DOWN"]],
]
SYMS = {"LEFT": SYM_LEFT, "RIGHT": SYM_RIGHT, "UP": SYM_UP, "DOWN": SYM_DOWN,
        "ENTER": SYM_NEW_LINE}


def tile_x(c):
    return KB_MARGIN + c * (TILE_W + TILE_GAP)


def draw_key(img, x, y, label, shift, selected):
    rrect(img, x, y, x + KEY_W - 1, y + KEY_H - 1, 2, KEY_SEL if selected else KEY)
    col = WHITE if selected else TXT
    if label == "SHIFT":
        alpha_map(img, x + 2, y + 2, SHIFT_ON if shift else SHIFT_OFF, col)
        return
    text = SYMS.get(label, label.upper() if shift and label.isalpha() else label)
    w = F10.width(text)
    F10.draw(img, x + (KEY_W - w + 1) // 2, y + (KEY_H - F10.line_height) // 2, text, col)


def keyboard(img, tile=(1, 1), key=None, shift=False):
    """tile = (row, col): row 0 = numbers, row 1 = letters. key = (r, c) inside it."""
    rect(img, 0, KB_Y, W - 1, H - 1, KB_BG)
    for c, t in enumerate(NUM_TILES):
        for k, lab in enumerate(t):
            sel = key is not None and tile == (0, c) and key == (0, k)
            draw_key(img, tile_x(c) + k * (KEY_W + KEY_GAP), NUM_Y, lab, shift, sel)
    for c, t in enumerate(LET_TILES):
        for r, row in enumerate(t):
            for k, lab in enumerate(row):
                sel = key is not None and tile == (1, c) and key == (r, k)
                draw_key(img, tile_x(c) + k * (KEY_W + KEY_GAP),
                         LET_Y + r * (KEY_H + KEY_GAP), lab, shift, sel)
    tr, tc = tile
    x0 = tile_x(tc)
    if tr == 0:
        y0, y1 = NUM_Y, NUM_Y + KEY_H - 1
    else:
        y0, y1 = LET_Y, LET_Y + 3 * KEY_H + 2 * KEY_GAP - 1
    rrect(img, x0 - 2, y0 - 2, x0 + TILE_W + 1, y1 + 2, 4, BLACK, ring=1)


def screen_new_note():
    img = blank()
    top_bar(img)
    draw_note(img, "Title", "@Tue Dec 1st 2026", [""], sel=0, y_bottom=KB_Y - 1,
              title_placeholder=True, caret_line=0)
    keyboard(img, tile=(1, 1), shift=True)   # auto-capitals arm Shift on the title
    return img


TYPING = BODY[:-1] + ["Paper tow"]


def typing_scroll():
    # Scroll so the line being typed sits on the last text row above the tray.
    content = 2 * ROW + body_rows(TYPING) * ROW
    return max(0, content - (KB_Y - TEXT_Y0))


def screen_kb_tiles():
    img = blank()
    top_bar(img)
    draw_note(img, "Groceries", "@Sun Nov 29th 2026", TYPING, sel=len(TYPING) + 1,
              y_bottom=KB_Y - 1, scroll=typing_scroll(), caret_line=len(TYPING) + 1)
    keyboard(img, tile=(1, 1))
    return img


def screen_kb_key():
    img = blank()
    top_bar(img)
    draw_note(img, "Groceries", "@Sun Nov 29th 2026", TYPING, sel=len(TYPING) + 1,
              y_bottom=KB_Y - 1, scroll=typing_scroll(), caret_line=len(TYPING) + 1)
    keyboard(img, tile=(1, 1), key=(1, 1))
    return img


def screen_date():
    img = blank()
    top_bar(img)
    parts = [("@Sun ", False), ("Nov", True), (" 29th 2026", False)]
    draw_note(img, "Groceries", "@Sun Nov 29th 2026", BODY, sel=-1, y_bottom=123,
              date_field=parts)
    bottom_bar(img, "Start: Save", "B: Exit")
    return img


def screen_bold():
    img = blank()
    top_bar(img)
    y = 26
    for label, fn in (("regular", F10.draw), ("faux bold", bold10)):
        F10.draw(img, W - 5 - F10.width(label), y, label, GREY_TXT)
        fn(img, TEXT_X0, y, "Weekend plans", TXT)
        y += ROW + 6
    y += 4
    bold10(img, TEXT_X0, y, "Groceries", TXT)
    d = "@Sun Nov 29th 2026"
    F10.draw(img, TEXT_X1 - F10.width(d), y + ROW, d, GREY_TXT)
    F10.draw(img, TEXT_X0, y + 2 * ROW, "Milk, eggs, bread", TXT)
    bottom_bar(img, "", "")
    return img


# ------------------------------------------------------------------ output ---
SCREENS = [
    ("picker", "1  Picker, page 1 (+ selected)", screen_picker),
    ("picker-new", "2  A on + : Note | Folder", screen_picker_new),
    ("picker-page2", "3  Page 2, note selected", screen_picker_page2),
    ("picker-name-sort", "4  Name sort, menu hint shown", screen_picker_name_sort),
    ("folder", "5  Inside a folder: its name on top", screen_folder),
    ("item-menu", "6  Select on a note: item menu", screen_item_menu),
    ("editor", "7  Open note: line select", screen_editor),
    ("new-note", "8  New note: keyboard up, Shift on", screen_new_note),
    ("keyboard-tiles", "9  Typing: tile select (origin tile)", screen_kb_tiles),
    ("keyboard-key", "10  A on the tile: key select (G)", screen_kb_key),
    ("date-edit", "11  A on the @ line: date edit", screen_date),
    ("title-bold", "12  Title: regular vs faux bold", screen_bold),
]


def caption_font(px):
    for p in ("/System/Library/Fonts/Helvetica.ttc", "/System/Library/Fonts/Supplemental/Arial.ttf"):
        if os.path.exists(p):
            return ImageFont.truetype(p, px)
    return ImageFont.load_default()


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    for stale in ("title-sizes.png",):   # screens that were dropped
        p = os.path.join(OUT_DIR, stale)
        if os.path.exists(p):
            os.remove(p)
    S, cols, pad, cap = 3, 3, 24, 40
    rows = (len(SCREENS) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * (W * S + pad) + pad, rows * (H * S + pad + cap) + pad),
                      hexc(0x2B2B2B))
    d = ImageDraw.Draw(sheet)
    font = caption_font(20)
    for i, (name, label, fn) in enumerate(SCREENS):
        img = fn()
        img.resize((W * 2, H * 2), Image.NEAREST).save(os.path.join(OUT_DIR, name + ".png"))
        x = pad + (i % cols) * (W * S + pad)
        y = pad + (i // cols) * (H * S + pad + cap)
        sheet.paste(img.resize((W * S, H * S), Image.NEAREST), (x, y))
        d.text((x, y + H * S + 8), label, fill=(230, 230, 230), font=font)
    sheet.save(os.path.join(OUT_DIR, "mockups.png"))
    print("wrote", OUT_DIR)


if __name__ == "__main__":
    main()
