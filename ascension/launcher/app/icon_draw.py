"""Button icon pictures for the game's texture pack (2026-12-10), drawn with Pillow. Our own drawings, named by
the game's texture hashes (LD_TEX_DUMP) of the pictures they replace:
  - xbox_set():     Xbox buttons + an Xbox-style controller for the pause menu's Controls screen (fixed files,
                    launcher/button-icons/xbox, made by launcher/button-icons/draw_xbox.py);
  - ps_set():       PlayStation-style buttons (fixed files, launcher/button-icons/playstation): the controller set
                    when Xbox icons are off but keyboard icons are on (the game swaps pictures it holds, so the
                    controller look needs files of its own too);
  - keyboard_set(): the keys the player bound (PS3_KEYMAP), made by the launcher before each start.
Every keyboard picture has the same size as its controller twin: the game rewrites the texture in place when the
player switches between keyboard and controller (LD_TEX_PACK_ALT)."""

from PIL import Image, ImageDraw, ImageFilter, ImageFont

FONT = 'C:/Windows/Fonts/arialbd.ttf'
S = 256          # drawn at 256 (x4 of the game's 64), saved at half: 128x128 or 128x64
WHITE = (240, 240, 240, 255)
GREEN, RED, YELLOW, BLUE = (96, 200, 60, 255), (225, 60, 50, 255), (245, 200, 40, 255), (60, 140, 235, 255)
PINK = (225, 110, 175, 255)

# hash -> PS3 control (PS3_KEYMAP names; 'ls'/'rs'/'dpad' = four directions, 'picture' = the big pad picture)
HASHES = {
    'fda7bb060fbbecb0': 'cross', 'e1cfa86343d629a9': 'circle', '627ac6611f0e46bf': 'triangle',
    'ef1b4bc15856d74e': 'square', '8418b115edf819d1': 'l1', 'd158e3459838689a': 'r1',
    'f47ddaa109c3e542': 'l2', 'f138c25b6398fffe': 'r2', '85349eb4f693d5ea': 'l3', 'c9b8acb4c23fc127': 'r3',
    'a0b0c459cbaf2d00': 'ls', '8803c6b44f0c569f': 'rs', 'bc7c07f13540e14b': 'select', 'd70967be85dc2bee': 'start',
    '208d0372941b143e': 'dpad', '0aa9f5ce8e5f7597': 'picture',
}


def font(size):
    return ImageFont.truetype(FONT, max(6, int(size)))


def centered(d, box, text, f, fill):
    b = d.textbbox((0, 0), text, font=f)
    w, h = b[2] - b[0], b[3] - b[1]
    d.text(((box[0] + box[2] - w) / 2 - b[0], (box[1] + box[3] - h) / 2 - b[1]), text, font=f, fill=fill)


def fitted(d, text, max_w, max_h, start):
    """The biggest font (from start down) that fits text in max_w x max_h."""
    size = start
    while size > 8:
        f = font(size)
        b = d.textbbox((0, 0), text, font=f)
        if b[2] - b[0] <= max_w and b[3] - b[1] <= max_h:
            return f
        size -= 2
    return font(8)


def shadow(im, shape, box, radius=0):
    sh = Image.new('RGBA', im.size, (0, 0, 0, 0))
    sd = ImageDraw.Draw(sh)
    b = (box[0] + 4, box[1] + 6, box[2] + 4, box[3] + 6)
    if shape == 'ellipse':
        sd.ellipse(b, fill=(0, 0, 0, 150))
    else:
        sd.rounded_rectangle(b, radius=radius, fill=(0, 0, 0, 150))
    im.alpha_composite(sh.filter(ImageFilter.GaussianBlur(6)))


# ---- controller buttons ----------------------------------------------------------------------------------------

def disc_base():
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    shadow(im, 'ellipse', (8, 8, S - 8, S - 8))
    d = ImageDraw.Draw(im)
    for i in range(60):          # dark disc, lighter in the middle
        c = int(70 - 45 * i / 60)
        d.ellipse((8 + i * 0.6, 8 + i * 0.6, S - 8 - i * 0.6, S - 8 - i * 0.6), fill=(c, c, c + 3, 255))
    d.ellipse((8, 8, S - 8, S - 8), outline=(110, 110, 115, 255), width=5)
    return im, d


def disc(text, col, size=0.58):
    im, d = disc_base()
    centered(d, (0, 0, S, S), text, font(S * size), col)
    return im.resize((128, 128), Image.LANCZOS)


def ps_symbol(kind):
    """A PlayStation face button: the shape drawn as lines (generic shapes, our own drawing)."""
    im, d = disc_base()
    c, w = S // 2, 13
    if kind == 'cross':
        d.line((c - 46, c - 46, c + 46, c + 46), fill=BLUE, width=w)
        d.line((c - 46, c + 46, c + 46, c - 46), fill=BLUE, width=w)
    elif kind == 'circle':
        d.ellipse((c - 50, c - 50, c + 50, c + 50), outline=RED, width=w)
    elif kind == 'square':
        d.rectangle((c - 46, c - 46, c + 46, c + 46), outline=PINK, width=w)
    else:
        d.polygon([(c, c - 56), (c + 52, c + 38), (c - 52, c + 38)], outline=GREEN, width=w)
    return im.resize((128, 128), Image.LANCZOS)


def stick(letter):
    """A thumbstick seen from above: a ring and a dished cap, the side's letter on it."""
    im, d = disc_base()
    d.ellipse((46, 46, S - 46, S - 46), fill=(30, 30, 33, 255), outline=(125, 125, 130, 255), width=6)
    d.ellipse((70, 70, S - 70, S - 70), outline=(70, 70, 75, 255), width=4)
    centered(d, (0, 0, S, S), letter, font(S * 0.34), WHITE)
    return im.resize((128, 128), Image.LANCZOS)


def dpad():
    """A d-pad on the dark disc with its UP arm lit, like the game's: the game turns this picture to point at
    each direction (the Controls screen's d-pad rows)."""
    im, d = disc_base()
    c = S // 2
    d.rounded_rectangle((c - 26, c - 82, c + 26, c + 82), radius=10, fill=(120, 120, 125, 255))
    d.rounded_rectangle((c - 82, c - 26, c + 82, c + 26), radius=10, fill=(120, 120, 125, 255))
    d.rounded_rectangle((c - 26, c - 82, c + 26, c - 22), radius=10, fill=(245, 245, 245, 255))   # up, lit
    for dx, dy in ((0, -1), (0, 1), (-1, 0), (1, 0)):
        tip = (c + dx * 72, c + dy * 72)
        base = (c + dx * 46, c + dy * 46)
        px, py = -dy * 16, dx * 16
        d.polygon([tip, (base[0] + px, base[1] + py), (base[0] - px, base[1] - py)], fill=(45, 45, 48, 255))
    return im.resize((128, 128), Image.LANCZOS)


def key_dpad():
    """The keyboard twin of dpad(): four keys in a plus, the top one lit with an arrow. No letters: the game
    turns the picture for each direction."""
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    u, c = 74, S // 2
    boxes = [(c - u / 2, c - u * 1.5 - 4, c + u / 2, c - u / 2 - 4), (c - u * 1.5 - 4, c - u / 2, c - u / 2 - 4, c + u / 2),
             (c + u / 2 + 4, c - u / 2, c + u * 1.5 + 4, c + u / 2), (c - u / 2, c + u / 2 + 4, c + u / 2, c + u * 1.5 + 4)]
    for i, b in enumerate(boxes):
        b = tuple(int(v) for v in b)
        shadow(im, 'rect', b, 12)
        d = ImageDraw.Draw(im)
        r = 12
        if i == 0:
            keycap(d, b, 'Up', 40)
        else:
            d.rounded_rectangle((b[0], b[1] + 6, b[2], b[3]), radius=r, fill=(40, 40, 43, 255))
            d.rounded_rectangle((b[0], b[1], b[2], b[3] - 8), radius=r, fill=(88, 88, 92, 255), outline=(120, 120, 124, 255), width=2)
    return im.resize((128, 128), Image.LANCZOS)


def bumper(text):
    """Bumper / trigger bar, same place in the 64x64 texture as the game's L1/L2 bar."""
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    box = (10, 52, S - 10, S - 52)
    shadow(im, 'rect', box, 34)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle(box, radius=34, fill=(38, 38, 42, 255), outline=(120, 120, 125, 255), width=5)
    d.rounded_rectangle((18, 58, S - 18, 110), radius=26, fill=(62, 62, 66, 255))
    centered(d, (0, 0, S, S), text, font(S * 0.40), WHITE)
    return im.resize((128, 128), Image.LANCZOS)


def small_button(kind):
    """64x32 textures (Select bar, Start arrow): a wide dark bar like the game's, with a symbol."""
    W, H = S, S // 2
    im = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    box = (8, 14, W - 8, H - 14)
    shadow(im, 'rect', box, 40)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle(box, radius=40, fill=(38, 38, 42, 255), outline=(120, 120, 125, 255), width=5)
    d.rounded_rectangle((16, 20, W - 16, 52), radius=20, fill=(62, 62, 66, 255))
    cx, cy = W // 2, H // 2
    if kind == 'view':           # two overlapping windows
        d.rectangle((cx - 40, cy - 32, cx + 14, cy + 8), outline=WHITE, width=9)
        d.rectangle((cx - 14, cy - 8, cx + 40, cy + 32), fill=(45, 45, 48, 255), outline=WHITE, width=9)
    elif kind == 'menu':         # three lines
        for k in (-24, 0, 24):
            d.rounded_rectangle((cx - 40, cy + k - 6, cx + 40, cy + k + 6), radius=5, fill=WHITE)
    elif kind == 'select':       # PS: a small flat bar
        d.rounded_rectangle((cx - 44, cy - 10, cx + 44, cy + 10), radius=6, fill=WHITE)
    else:                        # PS start: an arrow pointing right
        d.polygon([(cx - 36, cy - 30), (cx + 40, cy), (cx - 36, cy + 30)], fill=WHITE)
    return im.resize((128, 64), Image.LANCZOS)


# ---- the big pad picture (512x256) -----------------------------------------------------------------------------

def glow_body(mask, k):
    """The game's look: a black body with a soft orange halo (mask = the body, white on black)."""
    im = Image.new('RGBA', mask.size, (0, 0, 0, 0))
    halo = mask.filter(ImageFilter.MaxFilter(5)).filter(ImageFilter.GaussianBlur(7 * k))
    im.paste(Image.new('RGBA', mask.size, (240, 150, 70, 255)), (0, 0), halo.point(lambda v: min(255, int(v * 1.4))))
    edge = mask.filter(ImageFilter.MaxFilter(2 * k + 1))
    im.paste(Image.new('RGBA', mask.size, (150, 110, 80, 255)), (0, 0), edge)
    body = Image.new('RGBA', mask.size, (0, 0, 0, 255))
    g = ImageDraw.Draw(body)
    for y in range(mask.size[1]):                      # near black, a little lighter on top
        c = int(30 - 20 * y / mask.size[1])
        g.line((0, y, mask.size[0], y), fill=(c, c, c + 2, 255))
    im.paste(body, (0, 0), mask)
    return im


CONTROLLER_PNG = __import__('pathlib').Path(__file__).resolve().parent.parent / 'button-icons' / 'source' / 'xbox-one-cc0.png'


def xbox_controller():
    """The Controls screen's big pad picture (512x256, the DualShock 3's place): the Xbox One controller from
    OpenGameArt's "8th Gen Console Vector Gamepad Collection" by TheHoodieGuy02 (CC0, button-icons/source),
    darkened to the game's black pad look with its orange halo. Our own drawing if that file is missing."""
    if CONTROLLER_PNG.is_file():
        src = Image.open(CONTROLLER_PNG).convert('RGBA')
        src = src.crop(src.getbbox())
        h = 238
        w = round(src.width * h / src.height)
        pad = src.resize((w, h), Image.LANCZOS)
        r, g, b, a = pad.split()
        # grey body -> near black; coloured letters and white lines kept (only low-saturation mid greys darken)
        px = pad.load()
        for y in range(h):
            for x in range(w):
                pr, pg, pb, pa = px[x, y]
                if pa and max(pr, pg, pb) - min(pr, pg, pb) < 24 and 50 < pr < 140:
                    v = int(pr * 0.38)
                    px[x, y] = (v, v, v + 1, pa)
        out = Image.new('RGBA', (512, 256), (0, 0, 0, 0))
        mask = Image.new('L', (512, 256), 0)
        ox, oy = (512 - w) // 2, (256 - h) // 2
        mask.paste(a, (ox, oy))
        halo = mask.filter(ImageFilter.MaxFilter(5)).filter(ImageFilter.GaussianBlur(5))
        out.paste(Image.new('RGBA', (512, 256), (240, 150, 70, 255)), (0, 0), halo.point(lambda v: min(255, int(v * 1.4))))
        out.alpha_composite(pad, (ox, oy))
        return out
    return _xbox_controller_drawn()


def _xbox_controller_drawn():
    """Fallback: our own drawing of an Xbox-style controller."""
    k = 2
    W, H = 512 * k, 256 * k

    def P(*v):
        return tuple(int(a * k) for a in v)
    mask = Image.new('L', (W, H), 0)
    m = ImageDraw.Draw(mask)
    m.rounded_rectangle(P(122, 44, 390, 160), radius=56 * k, fill=255)          # top of the body
    m.ellipse(P(100, 50, 236, 186), fill=255)                                    # left shoulder
    m.ellipse(P(276, 50, 412, 186), fill=255)                                    # right shoulder
    m.rectangle(P(190, 120, 322, 196), fill=255)                                 # middle under the sticks
    m.chord(P(178, 150, 334, 226), 0, 180, fill=255)
    for side in (-1, 1):                                                         # grips: tilted ovals going down and out
        g = Image.new('L', P(96, 150), 0)
        ImageDraw.Draw(g).ellipse((0, 0) + P(96, 150), fill=255)
        g = g.rotate(-24 * side, resample=Image.BICUBIC, expand=True)
        x = 100 if side > 0 else 412 - g.size[0] / k
        mask.paste(255, (int(x * k), int(96 * k)), g)
    bumpers = Image.new('L', (W, H), 0)
    bd = ImageDraw.Draw(bumpers)
    bd.rounded_rectangle(P(116, 24, 216, 64), radius=16 * k, fill=255)
    bd.rounded_rectangle(P(296, 24, 396, 64), radius=16 * k, fill=255)
    full = Image.composite(Image.new('L', (W, H), 255), mask, bumpers)
    im = glow_body(full, k)
    d = ImageDraw.Draw(im)
    for x0 in (116, 296):                                                        # bumpers a shade lighter
        d.rounded_rectangle(P(x0 + 4, 26, x0 + 98, 50), radius=12 * k, fill=(34, 34, 37, 255))
    GREY, RIM = (128, 128, 132, 255), (95, 95, 100, 255)

    def thumb(cx, cy):
        d.ellipse(P(cx - 34, cy - 34, cx + 34, cy + 34), fill=(14, 14, 16, 255))
        d.ellipse(P(cx - 27, cy - 27, cx + 27, cy + 27), fill=GREY, outline=RIM, width=2 * k)
        d.ellipse(P(cx - 17, cy - 17, cx + 17, cy + 17), outline=(105, 105, 110, 255), width=2 * k)
    thumb(170, 100)                    # left stick, high (Xbox layout)
    thumb(300, 168)                    # right stick, low
    cx, cy = 212, 168                  # d-pad, low left
    d.ellipse(P(cx - 34, cy - 34, cx + 34, cy + 34), fill=(14, 14, 16, 255))
    d.rounded_rectangle(P(cx - 9, cy - 27, cx + 9, cy + 27), radius=3 * k, fill=GREY)
    d.rounded_rectangle(P(cx - 27, cy - 9, cx + 27, cy + 9), radius=3 * k, fill=GREY)
    d.ellipse(P(cx - 5, cy - 5, cx + 5, cy + 5), fill=(100, 100, 104, 255))
    bx, by = 342, 100                  # A B X Y
    d.ellipse(P(bx - 48, by - 48, bx + 48, by + 48), fill=(16, 16, 18, 255))
    for (dx, dy), (ch, col) in zip(((0, 26), (26, 0), (-26, 0), (0, -26)),
                                   (('A', GREEN), ('B', RED), ('X', BLUE), ('Y', YELLOW))):
        d.ellipse(P(bx + dx - 15, by + dy - 15, bx + dx + 15, by + dy + 15), fill=(52, 52, 56, 255),
                  outline=(75, 75, 80, 255), width=k)
        centered(d, P(bx + dx - 15, by + dy - 15, bx + dx + 15, by + dy + 15), ch, font(19 * k), col)
    d.ellipse(P(240, 58, 272, 90), fill=(70, 70, 74, 255), outline=(150, 150, 155, 255), width=2 * k)   # guide
    d.ellipse(P(248, 66, 264, 82), outline=(200, 200, 205, 255), width=2 * k)
    for x0, sym in ((218, 'view'), (282, 'menu')):                               # View / Menu
        d.ellipse(P(x0 - 10, 102, x0 + 10, 122), fill=(52, 52, 56, 255), outline=(85, 85, 90, 255), width=k)
        if sym == 'view':
            d.rectangle(P(x0 - 5, 107, x0 + 1, 113), outline=(210, 210, 215, 255), width=k)
            d.rectangle(P(x0 - 1, 111, x0 + 5, 117), fill=(52, 52, 56, 255), outline=(210, 210, 215, 255), width=k)
        else:
            for yy in (108, 112, 116):
                d.line(P(x0 - 5, yy, x0 + 5, yy), fill=(210, 210, 215, 255), width=k)
    return im.resize((512, 256), Image.LANCZOS)


def keyboard_picture(keymap):
    """The keyboard twin of the big pad picture (512x256): a keyboard and a mouse, the bound keys lit."""
    k = 2

    def P(*v):
        return tuple(int(a * k) for a in v)
    mask = Image.new('L', (512 * k, 256 * k), 0)
    m = ImageDraw.Draw(mask)
    m.rounded_rectangle(P(40, 48, 382, 222), radius=14 * k, fill=255)            # keyboard
    m.rounded_rectangle(P(404, 62, 476, 200), radius=36 * k, fill=255)           # mouse
    im = glow_body(mask, k)
    d = ImageDraw.Draw(im)
    bound = {key for keys in keymap.values() for key in keys[:2]}
    rows = [list('1234567890'), list('QWERTYUIOP'), list('ASDFGHJKL'), list('ZXCVBNM')]
    unit, gap = 26, 4
    y = 58
    for r, row in enumerate(rows):
        x = 54 + r * 10
        for ch in row:
            lit = ch in bound
            d.rounded_rectangle(P(x, y, x + unit, y + unit), radius=4 * k,
                                fill=(205, 140, 70, 255) if lit else (58, 58, 62, 255), outline=(90, 90, 95, 255), width=k)
            centered(d, P(x, y, x + unit, y + unit), ch, font(12 * k), (20, 20, 22, 255) if lit else (180, 180, 185, 255))
            x += unit + gap
        y += unit + gap
    d.rounded_rectangle(P(120, y, 300, y + unit), radius=4 * k,                 # space bar
                        fill=(205, 140, 70, 255) if 'Space' in bound else (58, 58, 62, 255), outline=(90, 90, 95, 255), width=k)
    d.line(P(440, 64, 440, 118), fill=(90, 90, 95, 255), width=2 * k)            # mouse buttons
    d.line(P(406, 118, 474, 118), fill=(90, 90, 95, 255), width=2 * k)
    if 'Mouse1' in bound:
        d.rounded_rectangle(P(410, 68, 437, 115), radius=10 * k, fill=(205, 140, 70, 255))
    if 'Mouse2' in bound:
        d.rounded_rectangle(P(443, 68, 470, 115), radius=10 * k, fill=(205, 140, 70, 255))
    return im.resize((512, 256), Image.LANCZOS)


# ---- keyboard keys ---------------------------------------------------------------------------------------------

SHORT = {'Space': 'SPACE', 'Enter': 'ENTER', 'Tab': 'TAB', 'Backspace': 'BKSP', 'Escape': 'ESC',
         'LShift': 'SHIFT', 'RShift': 'SHIFT', 'LCtrl': 'CTRL', 'RCtrl': 'CTRL', 'LAlt': 'ALT', 'RAlt': 'ALT',
         'Comma': ',', 'Period': '.', 'Slash': '/', 'Semicolon': ';', 'Quote': "'", 'LBracket': '[',
         'RBracket': ']', 'Minus': '-', 'Equals': '=', 'Grave': '`', 'Backslash': '\\', 'Insert': 'INS',
         'Delete': 'DEL', 'Home': 'HOME', 'End': 'END', 'PageUp': 'PGUP', 'PageDown': 'PGDN', 'CapsLock': 'CAPS',
         **{f'Num{i}': f'N{i}' for i in range(10)}}
ARROWS = {'Up': (0, -1), 'Down': (0, 1), 'Left': (-1, 0), 'Right': (1, 0)}
KEY_FACE, KEY_SIDE, KEY_TEXT = (226, 226, 222, 255), (150, 150, 146, 255), (30, 30, 32, 255)


def keycap(d, box, name, text_size):
    """One key: a light cap with a darker base, the key's name (or an arrow / mouse picture) on it."""
    x0, y0, x1, y1 = box
    r = max(6, (x1 - x0) // 7)
    d.rounded_rectangle((x0, y0 + 6, x1, y1), radius=r, fill=KEY_SIDE)
    d.rounded_rectangle((x0, y0, x1, y1 - 8), radius=r, fill=KEY_FACE, outline=(250, 250, 248, 255), width=2)
    face = (x0 + 6, y0 + 4, x1 - 6, y1 - 12)
    cx, cy = (face[0] + face[2]) / 2, (face[1] + face[3]) / 2
    if name in ARROWS:
        dx, dy = ARROWS[name]
        s = min(face[2] - face[0], face[3] - face[1]) * 0.30
        px, py = -dy * s, dx * s
        tip = (cx + dx * s, cy + dy * s)
        base = (cx - dx * s * 0.6, cy - dy * s * 0.6)
        d.polygon([tip, (base[0] + px, base[1] + py), (base[0] - px, base[1] - py)], fill=KEY_TEXT)
        return
    if name and name.startswith('Mouse'):
        mouse(d, face, name[5:])
        return
    text = SHORT.get(name, name or '–')
    f = fitted(d, text, (face[2] - face[0]) * 0.86, (face[3] - face[1]) * 0.62, text_size)
    centered(d, face, text, f, KEY_TEXT)


def mouse(d, box, button):
    """A mouse with the bound button dark: 1 left, 2 right, 3 middle, 4/5 a side button number."""
    x0, y0, x1, y1 = box
    w = (x1 - x0) * 0.46
    h = (y1 - y0) * 0.86
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    mb = (cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2)
    d.rounded_rectangle(mb, radius=w / 2, outline=KEY_TEXT, width=max(2, int(w / 14)))
    mid = mb[1] + h * 0.42
    d.line((mb[0], mid, mb[2], mid), fill=KEY_TEXT, width=max(2, int(w / 16)))
    d.line((cx, mb[1], cx, mid), fill=KEY_TEXT, width=max(2, int(w / 16)))
    if button == '1':
        d.rounded_rectangle((mb[0] + 3, mb[1] + 3, cx - 2, mid - 2), radius=w / 4, fill=KEY_TEXT)
    elif button == '2':
        d.rounded_rectangle((cx + 2, mb[1] + 3, mb[2] - 3, mid - 2), radius=w / 4, fill=KEY_TEXT)
    elif button == '3':
        d.rounded_rectangle((cx - w / 10, mb[1] + h * 0.12, cx + w / 10, mb[1] + h * 0.32), radius=w / 10, fill=KEY_TEXT)
    else:
        centered(d, (mb[0], mid, mb[2], mb[3]), button, font(h * 0.34), KEY_TEXT)


def key_icon(name, wide=False):
    """A 128x128 key (the round buttons, L3/R3) or a wide key in the L1/L2 bar's place (wide=True)."""
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    box = (12, 52, S - 12, S - 46) if wide else (22, 22, S - 22, S - 16)
    shadow(im, 'rect', box, 30)
    d = ImageDraw.Draw(im)
    keycap(d, box, name, 96 if not wide else 84)
    return im.resize((128, 128), Image.LANCZOS)


def key_bar(name):
    """A wide key for the 64x32 textures (Select bar, Start arrow): 128x64."""
    W, H = S, S // 2
    im = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    box = (10, 8, W - 10, H - 4)
    shadow(im, 'rect', box, 24)
    d = ImageDraw.Draw(im)
    keycap(d, box, name, 72)
    return im.resize((128, 64), Image.LANCZOS)


def key_cluster(up, down, left, right):
    """Four keys as on a keyboard (up on top, left / down / right below): sticks and the d-pad."""
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    u = 78
    boxes = {'up': (S / 2 - u / 2, 40, S / 2 + u / 2, 40 + u),
             'left': (S / 2 - u * 1.5 - 4, 40 + u + 6, S / 2 - u / 2 - 4, 40 + 2 * u + 6),
             'down': (S / 2 - u / 2, 40 + u + 6, S / 2 + u / 2, 40 + 2 * u + 6),
             'right': (S / 2 + u / 2 + 4, 40 + u + 6, S / 2 + u * 1.5 + 4, 40 + 2 * u + 6)}
    d = ImageDraw.Draw(im)
    for key, name in (('up', up), ('left', left), ('down', down), ('right', right)):
        b = tuple(int(v) for v in boxes[key])
        shadow(im, 'rect', b, 12)
        d = ImageDraw.Draw(im)
        keycap(d, b, name, 46)
    return im.resize((128, 128), Image.LANCZOS)


# ---- fight / QTE prompts (2026-12-10) --------------------------------------------------------------------------
# The game's gold button prompts (grab R1 over enemies, lit / unlit QTE buttons, gold L/R letters). Their clean
# backgrounds (the game's disc or plate with the PlayStation symbol wiped, 4x size) and the text boxes are in
# button-icons/source/fight (made by my-changes/fight-icons-20261210/draw_fight.py from the disc's textures);
# here only the new letter or key is drawn on, in the game's gold.

FIGHT_DIR = CONTROLLER_PNG.parent / 'fight'
SERIF = 'C:/Windows/Fonts/georgiab.ttf'
FK = 4
XBOX_NAMES = {'triangle': 'Y', 'circle': 'B', 'square': 'X', 'cross': 'A', 'r1': 'RB', 'l1': 'LB', 'l2': 'LT',
              'r2': 'RT', 'l3': 'LS', 'r3': 'RS'}
PS_NAMES = {'r1': 'R1', 'l1': 'L1', 'l2': 'L2', 'r2': 'R2', 'l3': 'L3', 'r3': 'R3'}


def _fight_meta():
    import json
    try:
        return json.loads((FIGHT_DIR / 'fight.json').read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return {}


def _fit_mask(size, text, font_path, box, slant=0.0):
    W, H = size
    x0, y0, x1, y1 = box
    fs = int(y1 - y0)
    d0 = ImageDraw.Draw(Image.new('L', (1, 1)))
    while fs > 8:
        f = ImageFont.truetype(font_path, fs)
        b = d0.textbbox((0, 0), text, font=f)
        if b[2] - b[0] <= (x1 - x0) and b[3] - b[1] <= (y1 - y0):
            break
        fs -= 2
    b = d0.textbbox((0, 0), text, font=f)
    mask = Image.new('L', size, 0)
    ImageDraw.Draw(mask).text(((x0 + x1 - (b[2] - b[0])) / 2 - b[0], (y0 + y1 - (b[3] - b[1])) / 2 - b[1]),
                              text, font=f, fill=255)
    if slant:
        mask = mask.transform(size, Image.AFFINE, (1, slant, -slant * H / 2, 0, 1, 0), Image.BICUBIC)
    return mask, fs


def _shape_mask(size, kind, box):
    """PlayStation shapes as outlines (the PS look of the QTE discs)."""
    mask = Image.new('L', size, 0)
    d = ImageDraw.Draw(mask)
    x0, y0, x1, y1 = box
    w = max(4, int((x1 - x0) * 0.16))
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    if kind == 'circle':
        d.ellipse(box, outline=255, width=w)
    elif kind == 'square':
        d.rectangle(box, outline=255, width=w)
    elif kind == 'triangle':
        d.polygon([(cx, y0), (x1, y1 - (y1 - y0) * 0.12), (x0, y1 - (y1 - y0) * 0.12)], outline=255, width=w)
    else:
        d.line((x0, y0, x1, y1), fill=255, width=w)
        d.line((x0, y1, x1, y0), fill=255, width=w)
    return mask, int(y1 - y0)


def _gold(mask, fs, dark=False, glow=False):
    size = mask.size
    W, H = size
    ow = max(2, fs // 14)
    outline = mask.filter(ImageFilter.MaxFilter(2 * ow + 1))
    layer = Image.new('RGBA', size, (0, 0, 0, 0))
    if glow:
        g = outline.filter(ImageFilter.MaxFilter(2 * ow + 1)).filter(ImageFilter.GaussianBlur(fs / 7))
        layer.paste(Image.new('RGBA', size, (255, 150, 20, 255)), (0, 0), g.point(lambda v: min(255, int(v * 1.6))))
    layer.paste(Image.new('RGBA', size, (105, 104, 102, 255) if dark else (25, 12, 4, 255)), (0, 0), outline)
    bb = mask.getbbox() or (0, 0, W, H)
    grad = Image.new('RGBA', size)
    gd = ImageDraw.Draw(grad)
    for y in range(H):
        t = min(1, max(0, (y - bb[1]) / max(1, bb[3] - bb[1])))
        if dark:
            c = (int(14 - 8 * t), int(14 - 8 * t), int(16 - 8 * t), 255)
        elif t < 0.5:
            c = (255, int(240 - 140 * t), int(110 - 160 * t), 255)
        else:
            c = (int(255 - 50 * (t - .5)), int(170 - 160 * (t - .5)), int(30 - 40 * (t - .5)), 255)
        gd.line((0, y, W, y), fill=c)
    layer.paste(grad, (0, 0), mask)
    return layer


def fight_icon(h, meta, text, font_path, shape=None):
    """One fight prompt: the clean background + `text` (or a PS `shape`) in gold; 2x the game's size."""
    kind = meta['kind']
    w2, h2 = meta['size']
    W, H = w2 * FK // 2, h2 * FK // 2
    if kind == 'bare':
        bg = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    else:
        bg = Image.open(FIGHT_DIR / f'{h}.png').convert('RGBA')
    if kind in ('lit', 'unlit'):
        r = 0.25 if len(text) == 1 or shape else (0.19 if len(text) <= 2 else 0.14)
        wide = 1.0 if (len(text) == 1 or shape) else 1.25
        box = (W * (0.5 - r * wide), H * (0.5 - r), W * (0.5 + r * wide), H * (0.5 + r))
    else:
        box = tuple(meta['box'])
    if shape:
        mask, fs = _shape_mask((W, H), shape, tuple(int(v) for v in box))
    else:
        mask, fs = _fit_mask((W, H), text, font_path, box, meta.get('slant', 0.0))
    bg.alpha_composite(_gold(mask, fs, dark=(kind == 'unlit'), glow=(kind == 'lit')))
    return bg.resize((w2, h2), Image.LANCZOS)


def fight_set(style, keymap=None):
    """style: 'xbox', 'ps' or 'keyboard' (keymap = the launcher's key map). {} when the backgrounds are missing."""
    out = {}
    for h, m in _fight_meta().items():
        c = m['control']
        shape = None
        if style == 'xbox':
            text, fp = XBOX_NAMES[c], SERIF
        elif style == 'ps':
            text, fp = PS_NAMES.get(c, ''), SERIF
            if c not in PS_NAMES:
                shape = c
        else:
            keys = (keymap or {}).get(c) or ['']
            k = keys[0]
            text = 'M' + k[5:] if k.startswith('Mouse') else SHORT.get(k, k.upper() if len(k) == 1 else k) or '?'
            fp = FONT
        try:
            out[h] = fight_icon(h, m, text, fp, shape)
        except OSError:
            continue
    return out


# The orange 'press a button' stones in the world (one texture, 4 cells: circle, cross, triangle, square). The
# clean stones come from button-icons/source/fight/<hash>.png (4x). The game draws the cells as stored (user's
# screenshot 2026-12-11: a turned B showed sideways), so circle/square letters are upright; user 2026-12-17: A and Y
# showed sideways, so the Xbox A/Y cells are stored turned like the game's own right-pointing triangle (keyboard: not yet).
STONES = '5a6cd2cf665201d0'
STONE_CELLS = ('circle', 'cross', 'triangle', 'square')


def stones(labels, font_path, shapes=False, turn_ay=False):
    """labels: 4 texts (or PS shape names when shapes=True), one per cell; 1024x256 (2x the game's size)."""
    bg = Image.open(FIGHT_DIR / f'{STONES}.png').convert('RGBA')
    W, H = bg.size
    cw = W // 4
    for i, t in enumerate(labels):
        cell = Image.new('L', (cw, H), 0)
        r = 0.21 if (shapes or len(t) == 1) else (0.15 if len(t) <= 2 else 0.11)
        box = (int(cw * (0.5 - r)), int(H * (0.5 - r)), int(cw * (0.5 + r)), int(H * (0.5 + r)))
        if shapes:
            m, fs = _shape_mask((cw, H), t, box)
        else:
            m, fs = _fit_mask((cw, H), t, font_path, box)
        if shapes or (turn_ay and STONE_CELLS[i] in ('cross', 'triangle')):
            m = m.rotate(-90)                               # the game turns the cross/triangle stones a quarter turn (its own
                                                            # triangle is stored pointing right), so store those letters turned too
        cell.paste(m, (0, 0))
        full = Image.new('L', (W, H), 0)
        full.paste(cell, (i * cw, 0))
        o = max(3, fs // 18)
        # carved: a light lip below-right, a dark groove, a darker core
        lip = full.transform(full.size, Image.AFFINE, (1, 0, -o, 0, 1, -o)).filter(ImageFilter.GaussianBlur(o / 2))
        bg.paste(Image.new('RGBA', (W, H), (255, 214, 150, 255)), (0, 0), lip.point(lambda v: v * 0.55))
        bg.paste(Image.new('RGBA', (W, H), (70, 30, 8, 255)), (0, 0), full.filter(ImageFilter.MaxFilter(3)))
        core = full.filter(ImageFilter.MinFilter(2 * (o // 2) + 1))
        bg.paste(Image.new('RGBA', (W, H), (34, 14, 4, 255)), (0, 0), core)
    return bg.resize((W // 2, H // 2), Image.LANCZOS)


def stones_set(style, keymap=None):
    try:
        if style == 'xbox':
            return {STONES: stones([XBOX_NAMES[c] for c in STONE_CELLS], SERIF, turn_ay=True)}
        if style == 'ps':
            return {STONES: stones(list(STONE_CELLS), SERIF, shapes=True)}
        labels = []
        for c in STONE_CELLS:
            k = ((keymap or {}).get(c) or [''])[0]
            labels.append('M' + k[5:] if k.startswith('Mouse') else SHORT.get(k, k.upper() if len(k) == 1 else k) or '?')
        return {STONES: stones(labels, FONT)}
    except OSError:
        return {}


# ---- the sets --------------------------------------------------------------------------------------------------

def xbox_set():
    return {
        'fda7bb060fbbecb0': disc('A', GREEN), 'e1cfa86343d629a9': disc('B', RED),
        '627ac6611f0e46bf': disc('Y', YELLOW), 'ef1b4bc15856d74e': disc('X', BLUE),
        '8418b115edf819d1': bumper('LB'), 'd158e3459838689a': bumper('RB'),
        'f47ddaa109c3e542': bumper('LT'), 'f138c25b6398fffe': bumper('RT'),
        '85349eb4f693d5ea': disc('LS', WHITE, 0.40), 'c9b8acb4c23fc127': disc('RS', WHITE, 0.40),
        'a0b0c459cbaf2d00': stick('L'), '8803c6b44f0c569f': stick('R'),
        'bc7c07f13540e14b': small_button('view'), 'd70967be85dc2bee': small_button('menu'),
        '208d0372941b143e': dpad(), '0aa9f5ce8e5f7597': xbox_controller(),
        **fight_set('xbox'), **stones_set('xbox'),
    }


def ps_set():
    return {
        'fda7bb060fbbecb0': ps_symbol('cross'), 'e1cfa86343d629a9': ps_symbol('circle'),
        '627ac6611f0e46bf': ps_symbol('triangle'), 'ef1b4bc15856d74e': ps_symbol('square'),
        '8418b115edf819d1': bumper('L1'), 'd158e3459838689a': bumper('R1'),
        'f47ddaa109c3e542': bumper('L2'), 'f138c25b6398fffe': bumper('R2'),
        '85349eb4f693d5ea': disc('L3', WHITE, 0.40), 'c9b8acb4c23fc127': disc('R3', WHITE, 0.40),
        'a0b0c459cbaf2d00': stick('L'), '8803c6b44f0c569f': stick('R'),
        'bc7c07f13540e14b': small_button('select'), 'd70967be85dc2bee': small_button('start'),
        '208d0372941b143e': dpad(),
        **fight_set('ps'), **stones_set('ps'),
    }


def keyboard_set(keymap, with_picture=True):
    """keymap: {control: [key, ...]} as the launcher saves it; the first key of each control is shown."""
    def first(c):
        keys = keymap.get(c) or []
        return keys[0] if keys else ''
    out = {}
    for h, c in HASHES.items():
        if c in ('ls', 'rs'):
            out[h] = key_cluster(first(c + '_up'), first(c + '_down'), first(c + '_left'), first(c + '_right'))
        elif c == 'dpad':
            out[h] = key_dpad()
        elif c in ('select', 'start'):
            out[h] = key_bar(first(c))
        elif c in ('l1', 'r1', 'l2', 'r2'):
            out[h] = key_icon(first(c), wide=True)
        elif c == 'picture':
            if with_picture:
                out[h] = keyboard_picture(keymap)
        else:
            out[h] = key_icon(first(c))
    out.update(fight_set('keyboard', keymap))
    out.update(stones_set('keyboard', keymap))
    return out
