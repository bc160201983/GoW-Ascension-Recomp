"""Xbox button icons (2026-12-10): the game's button pictures (cross, circle, triangle, L1, R1) drawn as Xbox
buttons. A small texture pack in launcher/button-icons/xbox (<16 hex>.png, the game's texture hashes), handed to
the game in LD_TEX_PACK. Builds that read several pack folders at once (LD_TEX_PACK="<dir>|<dir>", the first wins)
log MULTI_MARK: the icons' folder goes in front of an HD texture pack's. Kept apart from app/texpack.py (the HD
pack), which release packages leave out.
Keyboard key icons (2026-12-10, GitHub issues #11 / #21): the keys the player bound, drawn (app/icon_draw.py) into
CONFIG_DIR/button-icons/keyboard-<id> and handed to the game in LD_TEX_PACK_ALT. Builds that read it log ALT_MARK;
they show those pictures after keyboard use and the controller ones after controller use (rewritten in place, so
each keyboard picture has the size of its controller twin: the xbox/ or playstation/ folder, one of which is then
always in LD_TEX_PACK)."""

import ctypes
import hashlib
import json
import mmap
import shutil
import sys
from pathlib import Path

from .config import CONFIG_DIR
from .i18n import tr

XBOX_ICONS = Path(__file__).resolve().parent.parent / 'button-icons' / 'xbox'
PS_ICONS = XBOX_ICONS.parent / 'playstation'
KEYBOARD_DIR = CONFIG_DIR / 'button-icons'
MULTI_MARK = b'folder(s); memory for decoded files'
ALT_MARK = b'second pictures (shown after keyboard use)'
ALT2_MARK = b'third pictures (auto controller icons)'
DRAW_VERSION = '5'   # bump when app/icon_draw.py's keyboard pictures change
_cache = {}


def exe_reads_icons(exe, mark=MULTI_MARK):
    """Whether this build has `mark` (MULTI_MARK: reads several texture-pack folders; ALT_MARK: keyboard
    pictures). Kept in CONFIG_DIR/button-icons-support.json while the executable is the same; False when it
    cannot be read."""
    path = Path(exe)
    try:
        st = path.stat()
    except OSError:
        return False
    key = f'{path.resolve()}|{st.st_size}|{int(st.st_mtime)}' + ('' if mark == MULTI_MARK else '|' + mark[:12].decode())
    if key in _cache:
        return _cache[key]
    cache = CONFIG_DIR / 'button-icons-support.json'
    try:
        data = json.loads(cache.read_text(encoding='utf-8'))
        if isinstance(data.get(key), bool):
            _cache[key] = data[key]
            return data[key]
    except (OSError, ValueError, AttributeError):
        data = {}
    try:
        with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            found = m.find(mark) >= 0
    except (OSError, ValueError):
        return False
    _cache[key] = found
    try:
        prefix = f'{path.resolve()}|{st.st_size}|{int(st.st_mtime)}'
        data = {k: v for k, v in (data if isinstance(data, dict) else {}).items()
                if not k.startswith(str(path.resolve()) + '|') or k.startswith(prefix)}
        data[key] = found
        CONFIG_DIR.mkdir(parents=True, exist_ok=True)
        cache.write_text(json.dumps(data), encoding='utf-8')
    except OSError:
        pass
    return found


def keyboard_icons(keymap):
    """The folder of keyboard pictures for this key map, drawn once (CONFIG_DIR/button-icons/keyboard-<id>);
    older ones are deleted. None when they cannot be drawn (no Pillow)."""
    ident = hashlib.sha1((DRAW_VERSION + json.dumps(keymap, sort_keys=True)).encode()).hexdigest()[:12]
    folder = KEYBOARD_DIR / f'keyboard-{ident}'
    if (folder / 'done').is_file():
        return folder
    try:
        from . import icon_draw
        icons = icon_draw.keyboard_set(keymap)
        tmp = KEYBOARD_DIR / f'keyboard-{ident}.tmp'
        shutil.rmtree(tmp, ignore_errors=True)
        tmp.mkdir(parents=True)
        for h, im in icons.items():
            im.save(tmp / f'{h}.png')
        (tmp / 'done').write_text('', encoding='utf-8')
        shutil.rmtree(folder, ignore_errors=True)
        tmp.rename(folder)
    except Exception:   # noqa: BLE001 - no Pillow / no font / disk: play with controller icons only
        return None
    for old in KEYBOARD_DIR.glob('keyboard-*'):
        if old != folder:
            shutil.rmtree(old, ignore_errors=True)
    return folder


def detect_controller_style():
    """Fallback launch-time controller detection for older builds without runtime ALT2 switching.
    Returns 'ps' if a Sony HID controller is attached (or no pad), 'xbox' if a Microsoft/XInput pad is attached."""
    if sys.platform != 'win32':
        return 'ps'
    try:
        user32 = ctypes.windll.user32

        class _RAWINPUTDEVICELIST(ctypes.Structure):
            _fields_ = [('hDevice', ctypes.c_void_p), ('dwType', ctypes.c_uint32)]

        class _RID_DEVICE_INFO_HID(ctypes.Structure):
            _fields_ = [('dwVendorId', ctypes.c_uint32), ('dwProductId', ctypes.c_uint32),
                        ('dwVersionNumber', ctypes.c_uint32), ('usUsagePage', ctypes.c_uint16),
                        ('usUsage', ctypes.c_uint16)]

        class _RID_DEVICE_INFO_UNION(ctypes.Union):
            _fields_ = [('hid', _RID_DEVICE_INFO_HID), ('_pad', ctypes.c_byte * 32)]

        class _RID_DEVICE_INFO(ctypes.Structure):
            _fields_ = [('cbSize', ctypes.c_uint32), ('dwType', ctypes.c_uint32), ('u', _RID_DEVICE_INFO_UNION)]

        count = ctypes.c_uint32(0)
        sz = ctypes.sizeof(_RAWINPUTDEVICELIST)
        if user32.GetRawInputDeviceList(None, ctypes.byref(count), sz) == 0 and count.value > 0:
            buf = (_RAWINPUTDEVICELIST * count.value)()
            got = user32.GetRawInputDeviceList(buf, ctypes.byref(count), sz)
            if got != 0xFFFFFFFF:
                found_ps = found_xbox = False
                for i in range(got):
                    if buf[i].dwType != 2:   # RIM_TYPEHID
                        continue
                    info = _RID_DEVICE_INFO()
                    info.cbSize = ctypes.sizeof(info)
                    isz = ctypes.c_uint32(info.cbSize)
                    if user32.GetRawInputDeviceInfoW(buf[i].hDevice, 0x2000000B, ctypes.byref(info), ctypes.byref(isz)) != 0xFFFFFFFF:
                        hid = info.u.hid
                        if hid.usUsagePage == 1 and hid.usUsage in (4, 5):
                            if hid.dwVendorId == 0x054C:
                                found_ps = True
                            elif hid.dwVendorId == 0x045E:
                                found_xbox = True
                if found_ps and not found_xbox:
                    return 'ps'
                if found_xbox and not found_ps:
                    return 'xbox'
                if found_ps:
                    return 'ps'
    except Exception:   # noqa: BLE001
        pass
    for dll in ('xinput1_4.dll', 'xinput9_1_0.dll'):
        try:
            xi = ctypes.windll.LoadLibrary(dll)
            buf = (ctypes.c_byte * 16)()
            for port in range(4):
                if xi.XInputGetState(port, buf) == 0:
                    return 'xbox'
            break
        except OSError:
            continue
    return 'ps'


def environment(s, env, exe, status=lambda m: None):
    """Configures button icon texture packs in `env` (in memory only):
    - xbox_icons == 'auto': live 3-way switching (PlayStation / Xbox / Keyboard) on builds with ALT2_MARK,
      or launch-time HID/XInput controller detection on older builds.
    - xbox_icons == '1': Xbox icons (+ optional keyboard icons in LD_TEX_PACK_ALT).
    - xbox_icons == '0': PlayStation icons (+ optional keyboard icons in LD_TEX_PACK_ALT)."""
    mode = str(s.get('xbox_icons', 'auto'))
    if mode not in ('auto', '0', '1'):
        mode = 'auto'
    keys = str(s.get('keyboard_icons', '1')) == '1' and XBOX_ICONS.is_dir()
    auto_live = (mode == 'auto' and XBOX_ICONS.is_dir() and PS_ICONS.is_dir()
                 and exe_reads_icons(exe) and exe_reads_icons(exe, ALT2_MARK))
    if auto_live:
        env.setdefault('PS3_BTN_PAD_STYLE', 'auto')
        kb = keyboard_icons(s.get('keymap') or {}) if (keys and exe_reads_icons(exe, ALT_MARK)) else None
        if kb:
            env['LD_TEX_PACK_ALT'] = str(kb)
        env['LD_TEX_PACK_ALT2'] = str(XBOX_ICONS)
        pack = env.get('LD_TEX_PACK', '')
        env['LD_TEX_PACK'] = str(PS_ICONS) + ('|' + pack if pack else '')
        return
    xbox = ((mode == '1') or (mode == 'auto' and detect_controller_style() == 'xbox')) and XBOX_ICONS.is_dir()
    env.setdefault('PS3_BTN_PAD_STYLE', 'xbox' if xbox else 'ps')
    if not (xbox or keys):
        return
    if not exe_reads_icons(exe):
        if xbox:
            status(tr('This version of the game cannot show Xbox button icons.'))
        return
    kb = None
    if keys and exe_reads_icons(exe, ALT_MARK):
        kb = keyboard_icons(s.get('keymap') or {})
    pad = XBOX_ICONS if xbox else PS_ICONS if kb and PS_ICONS.is_dir() else None
    if kb and pad:
        env['LD_TEX_PACK_ALT'] = str(kb)
    if pad:
        pack = env.get('LD_TEX_PACK', '')
        env['LD_TEX_PACK'] = str(pad) + ('|' + pack if pack else '')   # first folder wins: the icons
