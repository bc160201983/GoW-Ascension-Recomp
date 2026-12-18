"""HD texture packs (2026-11-24): a folder of <16 lowercase hex>.dds (BC7) or .png files that the game reads
instead of the disc's own textures (LD_TEX_PACK). A pack can stay where it is (another drive, or a network
folder shared from another PC) or be copied or extracted into the game folder (gamedata\\texpacks\\<name>).
Only newer builds of the game read packs: they hold a sentence that only that code logs (SUPPORT_MARK)."""

import json
import mmap
import os
import re
import shutil
import time
import zipfile
from pathlib import Path, PurePosixPath

from .config import CONFIG_DIR, ROOT
from .i18n import tr

PACK_FILE = re.compile(r'^[0-9a-f]{16}\.(dds|png)$')
SUPPORT_MARK = b'of the files are .dds'
PACKS_DIR = ROOT / 'gamedata' / 'texpacks'
MARKER = '.copied-by-launcher'          # in a folder the launcher filled: only such a folder is ever deleted
PACK_MB = '8192'                        # LD_TEX_PACK_MB: the memory the game keeps textures of the pack in
PRELOAD = '0'                           # LD_TEX_PACK_PRELOAD=0: each texture is read the first time it is used
SPARE = 256 << 20                       # free space kept over what a copy needs
BLOCK = 8 << 20


class Stopped(Exception):
    """The copy or extraction was stopped (Cancel, or the launcher closing)."""


def scan(folder):
    """(files, bytes) of the pack files directly in `folder`; (0, 0) when it cannot be read."""
    n = size = 0
    try:
        with os.scandir(folder) as it:
            for e in it:
                if PACK_FILE.match(e.name):
                    try:
                        if e.is_file():
                            n += 1
                            size += e.stat().st_size
                    except OSError:
                        pass
    except OSError:
        return 0, 0
    return n, size


def find_pack(folder):
    """(folder, files, bytes): `folder` when it holds pack files, else its only subfolder that does (a pack
    copied or extracted with its own folder around it); files is 0 when there is none."""
    folder = Path(folder)
    n, size = scan(folder)
    if n:
        return folder, n, size
    found = []
    try:
        with os.scandir(folder) as it:
            subs = [Path(e.path) for e in it if e.is_dir()]
    except OSError:
        subs = []
    for sub in subs:
        sn, ss = scan(sub)
        if sn:
            found.append((sub, sn, ss))
    if len(found) == 1:
        return found[0]
    return folder, 0, 0


_support_cache = {}


def exe_supported(exe):
    """Whether this build of the game reads texture packs (SUPPORT_MARK is in the executable). Kept in
    CONFIG_DIR/texpack-support.json while the executable is the same; False when it cannot be read."""
    path = Path(exe)
    try:
        st = path.stat()
    except OSError:
        return False
    key = f'{path.resolve()}|{st.st_size}|{int(st.st_mtime)}'
    if key in _support_cache:
        return _support_cache[key]
    cache = CONFIG_DIR / 'texpack-support.json'
    try:
        data = json.loads(cache.read_text(encoding='utf-8'))
        if isinstance(data.get(key), bool):
            _support_cache[key] = data[key]
            return data[key]
    except (OSError, ValueError, AttributeError):
        data = {}
    try:
        with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            found = m.find(SUPPORT_MARK) >= 0
    except (OSError, ValueError):
        return False
    _support_cache[key] = found
    try:
        data = data if isinstance(data, dict) else {}
        data = {k: v for k, v in data.items() if not k.startswith(str(path.resolve()) + '|')}
        data[key] = found
        CONFIG_DIR.mkdir(parents=True, exist_ok=True)
        cache.write_text(json.dumps(data), encoding='utf-8')
    except OSError:
        pass
    return found


def state(s, exe):
    """What the game gets for the pack: 'off' (not ticked or none chosen), 'missing' (the folder is gone, e.g.
    a network folder that is not connected), 'unsupported' (this build cannot read packs) or 'on'."""
    folder = str(s.get('texpack_dir') or '')
    if str(s.get('texpack_on', '0')) != '1' or not folder:
        return 'off'
    if not Path(folder).is_dir():
        return 'missing'
    if not exe_supported(exe):
        return 'unsupported'
    return 'on'


last_state = 'off'     # what the last environment() call decided (PLAY's "Game running" line reads it; review fix
                       # 2026-11-24: launch() no longer looks at a network folder again on the window's thread)


def environment(s, env, exe, status=lambda m: None):
    """The pack's three switches into `env` (in memory only: the settings' extra_env is not changed). A line
    typed in extra_env (Advanced) still wins. Returns state()."""
    global last_state
    st = last_state = state(s, exe)
    folder = str(s.get('texpack_dir') or '')
    if st == 'on':
        env.setdefault('LD_TEX_PACK', folder)
        env.setdefault('LD_TEX_PACK_MB', PACK_MB)
        env.setdefault('LD_TEX_PACK_PRELOAD', PRELOAD)
        status(tr('HD texture pack on: {folder}', folder=folder))
    elif st == 'missing':
        status(tr('Warning: the HD texture pack folder was not found ({folder}); the game starts without it.',
                  folder=folder))
    elif st == 'unsupported':
        status(tr('This version of the game cannot read HD texture packs: the pack is ignored.'))
    return st


def ours(folder):
    """A folder the launcher copied or extracted a pack into (inside PACKS_DIR, with MARKER)."""
    try:
        p = Path(folder).resolve()
        p.relative_to(PACKS_DIR.resolve())
    except (OSError, ValueError):
        return False
    return p != PACKS_DIR.resolve() and (p / MARKER).is_file()


def dest_for(name):
    """PACKS_DIR\\<name>, the name kept to plain ASCII characters (the game opens the pack with the ANSI file
    calls). A folder of that name the launcher did not fill (no MARKER) and that is not empty is never mixed
    into: <name>-2, <name>-3, ... instead (review fix 2026-11-24: Remove could otherwise delete pack files the
    player had put there)."""
    clean = re.sub(r'[^\w.\- ]+', '_', str(name), flags=re.ASCII).strip(' .') or 'pack'
    dest, i = PACKS_DIR / clean, 2
    while dest.exists() and not ours(dest):
        try:
            if dest.is_dir() and not any(dest.iterdir()):
                break               # an empty folder: nothing of the player's in it
        except OSError:
            pass
        dest, i = PACKS_DIR / f'{clean}-{i}', i + 1
    return dest


def _free(folder):
    p = Path(folder)
    while not p.exists() and p.parent != p:
        p = p.parent
    return shutil.disk_usage(p).free


def _gb(n):
    from .game import gigabytes
    return gigabytes(n)


def _plan(items, dest):
    """items: [(name, size)] -> (to write [(name, size)], bytes to write, bytes of stale .part files)."""
    todo, need, stale = [], 0, 0
    for name, size in items:
        try:
            if (dest / name).stat().st_size == size:
                continue
        except OSError:
            pass
        todo.append((name, size))
        need += size
        try:
            stale += (dest / (name + '.part')).stat().st_size
        except OSError:
            pass
    return todo, need, stale


def _check_space(dest, need, stale):
    free = _free(dest) + stale
    if free < need + SPARE:
        raise OSError(tr('not enough free space on that drive: {need} GB needed, {free} GB free',
                         need=_gb(need + SPARE), free=_gb(free)))


def folder_items(src):
    out = []
    with os.scandir(src) as it:
        for e in it:
            if PACK_FILE.match(e.name) and e.is_file():
                out.append((e.name, e.stat().st_size))
    return sorted(out)


def zip_items(zip_path):
    """[(file name, size)] of the pack files in a .zip (at any depth; they are extracted side by side)."""
    out = {}
    with zipfile.ZipFile(zip_path) as z:
        for info in z.infolist():
            if info.is_dir():
                continue
            name = PurePosixPath(info.filename.replace('\\', '/')).name
            if PACK_FILE.match(name):
                out[name] = info.file_size
    return sorted(out.items())


def copy_check(src, dest):
    """(files to copy, bytes) once there is room for them; raises OSError with the reason otherwise."""
    todo, need, stale = _plan(folder_items(src), dest)
    _check_space(dest, need, stale)
    return len(todo), need


def zip_check(zip_path, dest):
    items = zip_items(zip_path)
    if not items:
        raise OSError(tr('no texture files in {path}: a texture pack holds files named like 0123456789abcdef.dds '
                         'or .png', path=zip_path))
    todo, need, stale = _plan(items, dest)
    _check_space(dest, need, stale)
    return len(todo), need


def _report(progress, last, done_f, total_f, done_b, total_b, force=False):
    now = time.monotonic()
    if force or now - last[0] >= 0.25:
        last[0] = now
        progress(done_f, total_f, done_b, total_b)


def _write(src_open, dest, name, size, stop, tick):
    """One file: written as NAME.part, renamed once complete (a stopped copy never leaves a short NAME)."""
    tmp = dest / (name + '.part')
    try:
        with src_open() as src, open(tmp, 'wb') as out:
            while True:
                if stop is not None and stop.is_set():
                    raise Stopped()
                block = src.read(BLOCK)
                if not block:
                    break
                out.write(block)
                tick(len(block))
        if tmp.stat().st_size != size:
            raise OSError(tr('{name} came out {got} bytes instead of {want}', name=name,
                             got=tmp.stat().st_size, want=size))
        os.replace(tmp, dest / name)
    except BaseException:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def _fill(items, dest, opener, progress, stop):
    dest.mkdir(parents=True, exist_ok=True)
    (dest / MARKER).write_text('Copied or extracted here by the launcher; Remove on the Graphics page may '
                               'delete this folder.\n', encoding='utf-8')
    todo, need, _stale = _plan(items, dest)
    total_f = len(items)
    done_f = total_f - len(todo)
    done_b = [0]
    last = [0.0]

    def tick(n):
        done_b[0] += n
        _report(progress, last, done_f, total_f, done_b[0], need)
    _report(progress, last, done_f, total_f, 0, need, force=True)
    for name, size in todo:
        _write(lambda name=name: opener(name), dest, name, size, stop, tick)
        done_f += 1
    _report(progress, last, done_f, total_f, done_b[0], need, force=True)
    return dest


def copy_pack(src, dest, progress=lambda *a: None, stop=None):
    """Copies the pack files of `src` into `dest`. Files already there with the same size are skipped, so a
    stopped copy goes on where it stopped. progress(files done, files, bytes done, bytes to write)."""
    src = Path(src)
    copy_check(src, dest)
    return _fill(folder_items(src), dest, lambda name: open(src / name, 'rb'), progress, stop)


def extract_zip(zip_path, dest, progress=lambda *a: None, stop=None):
    """Extracts the pack files of a .zip into `dest` (side by side, whatever folders the zip has them in)."""
    zip_check(zip_path, dest)
    with zipfile.ZipFile(zip_path) as z:
        members = {}
        for info in z.infolist():
            name = PurePosixPath(info.filename.replace('\\', '/')).name
            if not info.is_dir() and PACK_FILE.match(name):
                members[name] = info
        items = sorted((n, i.file_size) for n, i in members.items())
        _fill(items, dest, lambda name: z.open(members[name]), progress, stop)
    if not scan(dest)[0]:
        raise OSError(tr('no texture files in {path}: a texture pack holds files named like 0123456789abcdef.dds '
                         'or .png', path=zip_path))
    return dest


def delete_copied(folder):
    """Deletes a pack the launcher copied (ours() only): its pack files, unfinished .part files and MARKER;
    the folder too once it is empty. Anything else in it is left. Returns the files deleted."""
    folder = Path(folder)
    if not ours(folder):
        raise OSError(tr('{folder} was not copied by the launcher: it is not deleted', folder=folder))
    n = 0
    with os.scandir(folder) as it:
        names = [e.name for e in it if e.is_file()]
    for name in names:
        if PACK_FILE.match(name) or (name.endswith('.part') and PACK_FILE.match(name[:-5])):
            (folder / name).unlink()
            n += 1
    try:
        (folder / MARKER).unlink()
        folder.rmdir()
    except OSError:
        pass
    return n
