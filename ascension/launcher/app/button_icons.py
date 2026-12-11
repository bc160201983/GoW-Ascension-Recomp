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

import json
import mmap
from pathlib import Path

from .config import CONFIG_DIR
from .i18n import tr

import hashlib
import shutil

XBOX_ICONS = Path(__file__).resolve().parent.parent / 'button-icons' / 'xbox'
PS_ICONS = XBOX_ICONS.parent / 'playstation'
KEYBOARD_DIR = CONFIG_DIR / 'button-icons'
MULTI_MARK = b'folder(s); memory for decoded files'
ALT_MARK = b'second pictures (shown after keyboard use)'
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
        data = {k: v for k, v in (data if isinstance(data, dict) else {}).items()
                if not k.startswith(str(path.resolve()) + '|')}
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


def environment(s, env, exe, status=lambda m: None):
    """Puts the icons' folder in front of LD_TEX_PACK in `env` (in memory only) when Xbox icons are ticked, and
    the keyboard pictures in LD_TEX_PACK_ALT when keyboard icons are ticked."""
    xbox = str(s.get('xbox_icons', '0')) == '1' and XBOX_ICONS.is_dir()
    keys = str(s.get('keyboard_icons', '1')) == '1' and XBOX_ICONS.is_dir()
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
