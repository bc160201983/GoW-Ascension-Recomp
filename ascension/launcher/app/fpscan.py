"""Prebuild all shaders (FPDYN v2 + full VS + GPU driver warmup, 2026-12-17).

Extracts ALL RSX vertex programs ('V') and fragment programs ('F') directly from the
player's own game archives (USRDIR/*.PSARC + EBOOT.ELF + optional update TPPS*.PSARC),
writes fpdyn_programs_v2.bin (FPL2), then launches the game in LD_FP_PREBUILD_ONLY=1
mode (no window, no save, no guest) to:
  1. Compile all VS and lean FPDYN v2 PS to DXIL into RSX_SHADER_CACHE_DIR.
  2. Warm the GPU driver's shader cache once per unique VS and PS so brand-new
     unrecorded areas create real PSOs in ~0.5-1 ms with zero gameplay stalls.

CLI usage (standalone test without the launcher):
  python -I fpscan.py <USRDIR> <out_file> [extra_dir ...]
"""
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import os
import re
import struct
import threading
import zlib

FP_PAT = re.compile(rb'(?s)(?=(.{4})(\x00\x00[\xf8-\xff][\x00-\xff])(.{4})\x00\x00\x00\x00(\x00\x00[\x00-\x0f][\x00-\xff]))')
VP_PAT = re.compile(rb'(?s)(?=([\x00-\x02].)\x00\x00(.{4})(.{4})(\x00\x20\xff\xff)(\x00\x00[\x00-\x0f][\x00\x10\x20\x30\x40\x50\x60\x70\x80\x90\xa0\xb0\xc0\xd0\xe0\xf0]))')
EXTS = ('.WAD', '.AS')

LIST_NAME = 'fpdyn_programs_v2.bin'
PACK_NAME = 'fpdyn_pack_v2.bin'
WARM_NAME = 'fpdyn_warmed_v2.bin'
WARM_MAGIC = 0x32575046  # 'FPW2'

PROGRESS = re.compile(r'\[fpdyn-prebuild\] (\d+) of the list: compiled (\d+).* ([\d.]+)%')
DONE = re.compile(r'\[fpdyn-prebuild\] DONE: compiled (\d+).* there already (\d+), failed (\d+)')
WARM_PROGRESS = re.compile(r'\[fpdyn-prebuild\] warm: (\d+)/(\d+) \(ok (\d+), fail (\d+)\) ([\d.]+)%')
WARM_DONE = re.compile(r'\[fpdyn-prebuild\] WARM DONE: (?:already warmed for .*?\((\d+) VS, (\d+) PS|vs (\d+), ps (\d+), ok (\d+), fail (\d+))')
CHECK_LINE = re.compile(r'\[fpdyn-check\] (OK|STALE|MISSING)(?: reason=(\S+))?(?: vs=(\d+) ps=(\d+))?.*?gpu=(.*)$')

running = None   # active prebuild subprocess (game.game_running leaves it out for PLAY)
bg_wanted = False   # wanted priority: kept for a prebuild whose process has not started yet (still reading archives)


class _Psarc:
    """Read-only PSARC 1.4 (zlib)."""
    def __init__(self, path):
        self.f = f = open(path, 'rb')
        magic, _vmaj, _vmin, comp, toc_len, ent_size, n_ent, block, _flags = struct.unpack('>4sHH4sIIIII', f.read(32))
        if magic != b'PSAR' or comp != b'zlib':
            f.close()
            raise ValueError('not a zlib PSARC')
        toc = f.read(toc_len - 32)
        self.ents = []
        for i in range(n_ent):
            e = toc[i * ent_size:(i + 1) * ent_size]
            self.ents.append((struct.unpack('>I', e[16:20])[0], int.from_bytes(e[20:25], 'big'), int.from_bytes(e[25:30], 'big')))
        nb = 2 if block <= 0x10000 else (3 if block <= 0x1000000 else 4)
        tab = toc[n_ent * ent_size:]
        self.zs = [int.from_bytes(tab[i:i + nb], 'big') for i in range(0, len(tab) - nb + 1, nb)]
        self.block = block
        self.names = self.read(self.ents[0]).decode('latin1').split('\n')

    def read(self, ent):
        bi, usz, off = ent
        out = bytearray()
        self.f.seek(off)
        i = bi
        while len(out) < usz:
            z = self.zs[i] or self.block
            d = self.f.read(z)
            want = min(self.block, usz - len(out))
            if z == want or (len(d) == want and d[:1] != b'\x78'):
                out += d
            else:
                try:
                    out += zlib.decompress(d)
                except zlib.error:
                    out += d
            i += 1
        return bytes(out[:usz])

    def files(self):
        return list(zip(self.names, self.ents[1:]))

    def close(self):
        self.f.close()


def _fp_word(b, o):
    be = struct.unpack_from('>I', b, o)[0]
    return ((be << 16) | (be >> 16)) & 0xFFFFFFFF


def _fp_size(b, mx):
    off = 0
    while off + 16 <= mx:
        w0, w1, w2, w3 = _fp_word(b, off), _fp_word(b, off + 4), _fp_word(b, off + 8), _fp_word(b, off + 12)
        off += 16
        if (w1 & 3) == 2 or (w2 & 3) == 2 or (w3 & 3) == 2:
            if off + 16 <= mx:
                off += 16
        if w0 & 1:
            return off
    return 0


def _scan_blob(d):
    """Yield (kind 'V'|'F', ctrl, ucode_runtime_bytes) from one WAD/AS/ELF blob."""
    for m in FP_PAT.finditer(d):
        i = m.start()
        size = struct.unpack('>I', m.group(1))[0]
        off = struct.unpack('>I', m.group(4))[0]
        if size < 16 or size > 65536 or (size & 15) or off < 0x80 or off > 0x2000:
            continue
        u = d[i + off:i + off + size]
        if len(u) != size or _fp_size(u, size) != size:
            continue
        yield b'F', struct.unpack('>I', m.group(3))[0], u
    for m in VP_PAT.finditer(d):
        i = m.start()
        n = struct.unpack('>H', m.group(1))[0]
        if not 1 <= n <= 544:
            continue
        off = struct.unpack('>I', m.group(5))[0]
        if off < 0x20:
            continue
        nbytes = n * 16
        u = d[i + off:i + off + nbytes]
        if len(u) != nbytes:
            continue
        if not (u[nbytes - 1] & 1):
            continue
        bad = False
        for k in range(n - 1):
            if u[k * 16 + 15] & 1:
                bad = True
                break
        if bad:
            continue
        # Convert big-endian 32-bit words to little-endian runtime VP form
        le = struct.pack(f'<{n * 4}I', *struct.unpack(f'>{n * 4}I', u))
        yield b'V', 0, le


def _scan_one_file(path, stop):
    local_seen = set()
    out = []
    if stop is not None and stop.is_set():
        return out
    blobs = []
    if path.upper().endswith('.PSARC'):
        try:
            ps = _Psarc(path)
        except (OSError, ValueError):
            return out
        try:
            for n, e in ps.files():
                if stop is not None and stop.is_set():
                    return out
                if n.upper().endswith(EXTS):
                    blobs.append(ps.read(e))
        finally:
            ps.close()
    else:
        try:
            with open(path, 'rb') as f:
                blobs.append(f.read())
        except OSError:
            return out
    for d in blobs:
        if stop is not None and stop.is_set():
            return out
        for kind, ctrl, u in _scan_blob(d):
            h = kind + hashlib.sha1(u).digest()
            if h not in local_seen:
                local_seen.add(h)
                out.append((h, kind, ctrl, u))
    return out


def scan(usrdir, out_path, progress=None, stop=None, extra_dirs=()):
    """Extract all distinct VP + FP programs from usrdir (and optional update dirs) into FPL2 format.
    Returns (n_vs, n_ps, n_archives) or None if stopped."""
    files = []
    seen_paths = set()
    for folder in (usrdir, *extra_dirs):
        if not folder or not os.path.isdir(folder):
            continue
        try:
            entries = os.listdir(folder)
        except OSError:
            continue
        psarcs = sorted([x for x in entries if x.upper().endswith('.PSARC')],
                        key=lambda x: -os.path.getsize(os.path.join(folder, x)))
        for x in psarcs:
            p = os.path.join(folder, x)
            if p.lower() not in seen_paths:
                seen_paths.add(p.lower())
                files.append(p)
        eboot = os.path.join(folder, 'EBOOT.ELF')
        if os.path.isfile(eboot) and eboot.lower() not in seen_paths:
            seen_paths.add(eboot.lower())
            files.append(eboot)
    if not files:
        return 0, 0, 0

    total = len(files)
    if progress:
        progress(0, total, os.path.basename(files[0]))
    workers = max(1, min(6, (os.cpu_count() or 4) // 2 or 2))
    # Preserve archive order for deterministic output (largest/most-used archives first)
    results = [None] * total
    done = 0
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(_scan_one_file, p, stop): idx for idx, p in enumerate(files)}
        for fut in as_completed(futs):
            if stop is not None and stop.is_set():
                return None
            idx = futs[fut]
            results[idx] = fut.result()
            done += 1
            if progress:
                progress(done, total, os.path.basename(files[idx]))
    if stop is not None and stop.is_set():
        return None

    seen = set()
    vs_list, fp_list = [], []
    for items in results:
        if not items:
            continue
        for h, kind, ctrl, u in items:
            if h in seen:
                continue
            seen.add(h)
            if kind == b'V':
                vs_list.append((ctrl, u))
            else:
                fp_list.append((ctrl, u))

    tmp = out_path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(b'FPL2')
        for ctrl, u in vs_list:
            f.write(b'V' + struct.pack('<II', ctrl, len(u)) + u)
        for ctrl, u in fp_list:
            f.write(b'F' + struct.pack('<II', ctrl, len(u)) + u)
    os.replace(tmp, out_path)
    return len(vs_list), len(fp_list), total


def pack_file(game_exe):
    from pathlib import Path
    p = Path(game_exe).parent / 'shaders' / PACK_NAME
    return p if p.is_file() else None


def warm_info(cache_dir):
    """Read fpdyn_warmed_v2.bin -> dict(form, vendor, device, driver_ver, n_vs, n_ps) or None."""
    from pathlib import Path
    p = Path(cache_dir) / WARM_NAME
    try:
        data = p.read_bytes()
    except OSError:
        return None
    if len(data) < 40:
        return None
    magic, form, vendor, device, driver_ver, list_hash, n_vs, n_ps = struct.unpack_from('<IIIIQQII', data, 0)
    if magic != WARM_MAGIC or form != 2:
        return None
    return {'form': form, 'vendor': vendor, 'device': device, 'driver_ver': driver_ver,
            'list_hash': list_hash, 'n_vs': n_vs, 'n_ps': n_ps}


def status(cache_dir, game_exe):
    """('warmed', info_dict) | ('pack', mb) | (None, None)."""
    wi = warm_info(cache_dir)
    if wi and wi.get('n_ps', 0) > 0:
        return 'warmed', wi
    p = pack_file(game_exe)
    if p:
        return 'pack', p.stat().st_size // (1024 * 1024)
    return None, None


def _kill_with_launcher(proc):
    if os.name != 'nt':
        return None
    import ctypes
    from ctypes import wintypes as wt

    class _Basic(ctypes.Structure):
        _fields_ = [('a', ctypes.c_int64), ('b', ctypes.c_int64), ('LimitFlags', wt.DWORD), ('c', ctypes.c_size_t),
                    ('d', ctypes.c_size_t), ('e', wt.DWORD), ('f', ctypes.c_size_t), ('g', wt.DWORD), ('h', wt.DWORD)]

    class _Ext(ctypes.Structure):
        _fields_ = [('Basic', _Basic), ('io', ctypes.c_uint64 * 6), ('m', ctypes.c_size_t * 4)]
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateJobObjectW.restype = wt.HANDLE
    k32.SetInformationJobObject.argtypes = (wt.HANDLE, ctypes.c_int, ctypes.c_void_p, wt.DWORD)
    k32.AssignProcessToJobObject.argtypes = (wt.HANDLE, wt.HANDLE)
    job = k32.CreateJobObjectW(None, None)
    if not job:
        return None
    info = _Ext()
    info.Basic.LimitFlags = 0x2000   # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not k32.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info)) or \
            not k32.AssignProcessToJobObject(job, int(proc._handle)):
        k32.CloseHandle(job)
        return None
    return job


def _remove_temp_files(cache, pid):
    n = 0
    for root, _dirs, files in os.walk(str(cache)):
        for f in files:
            if '.tmp.%d.' % pid in f:
                try:
                    os.remove(os.path.join(root, f))
                    n += 1
                except OSError:
                    pass
    return n


def set_background(bg=True):
    """Lower running prebuilder to IDLE_PRIORITY_CLASS while the game plays, or restore BELOW_NORMAL."""
    global bg_wanted
    bg_wanted = bool(bg)
    p = running
    if p is None or os.name != 'nt' or p.poll() is not None:
        return False
    try:
        import ctypes
        from ctypes import wintypes as wt
        k32 = ctypes.WinDLL('kernel32', use_last_error=True)
        k32.SetPriorityClass.argtypes = (wt.HANDLE, wt.DWORD)
        k32.SetPriorityClass.restype = wt.BOOL
        cls = 0x00000040 if bg else 0x00004000   # IDLE_PRIORITY_CLASS vs BELOW_NORMAL_PRIORITY_CLASS
        return bool(k32.SetPriorityClass(int(p._handle), cls))
    except Exception:
        return False


def check_driver(cache_dir, game_exe, cwd):
    """Fast (<30 ms) check whether fpdyn_warmed_v2.bin matches the live GPU + driver.
    Returns ('ok'|'stale'|'missing'|None, info_dict)."""
    import subprocess
    from pathlib import Path
    if not game_exe or not Path(game_exe).is_file():
        return None, {}
    env = dict(os.environ)
    env['LD_FP_WARM_CHECK'] = '1'
    env['RSX_SHADER_CACHE_DIR'] = str(cache_dir)
    flags = 0x08000000 if os.name == 'nt' else 0   # CREATE_NO_WINDOW
    try:
        r = subprocess.run([str(game_exe)], cwd=str(cwd), env=env, stdout=subprocess.DEVNULL,
                           stderr=subprocess.PIPE, creationflags=flags, text=True, errors='replace', timeout=10)
    except Exception:
        return None, {}
    for line in r.stderr.splitlines():
        m = CHECK_LINE.search(line)
        if m:
            st = m.group(1).lower()
            info = {'reason': m.group(2) or '', 'vs': int(m.group(3) or 0), 'ps': int(m.group(4) or 0),
                    'gpu': (m.group(5) or '').strip()}
            return st, info
    if r.returncode == 0:
        return 'ok', {}
    if r.returncode == 10:
        return 'stale', {'reason': 'driver_changed'}
    if r.returncode == 11:
        return 'missing', {}
    return None, {}


def build_all(usrdir, cache_dir, game_exe, cwd, report, stop, extra_dirs=(), rewarm_only=False, background=False):
    """Extract all VP+FP shaders from the disc, compile DXIL, and warm the GPU driver locally."""
    import subprocess
    from pathlib import Path
    cache = Path(cache_dir)
    cache.mkdir(parents=True, exist_ok=True)
    lst = cache / LIST_NAME
    n_vs, n_ps = 0, 0
    if not (rewarm_only and lst.is_file()):
        def on_scan(d, n, _a):
            pct = int(5 * d / max(1, n))
            report('reading', {'done': d, 'total': n, 'overall': pct})
        r = scan(str(usrdir), str(lst), on_scan, stop, extra_dirs=extra_dirs)
        if r is None:
            return False, {'why': 'stopped'}
        n_vs, n_ps, _n_arc = r
    env = dict(os.environ)
    env['LD_FP_PREBUILD_ONLY'] = '1'
    env['LD_FP_PREBUILD'] = str(lst)
    env['RSX_SHADER_CACHE_DIR'] = str(cache)
    try:
        from . import game as _game
        sw = _game.runtime_switches(game_exe)
    except Exception:
        sw = ()
    for k in ('LD_FP_PREBUILD_FAST', 'LD_UBER_CACHE'):
        if k in sw:
            env.setdefault(k, '1')
    if not background and 'LD_FP_PREBUILD_PSOLIB' in sw:
        env.setdefault('LD_FP_PREBUILD_PSOLIB', '1')
    if background:
        env['LD_FP_PREBUILD_BG'] = '1'
        env['LD_FP_PREBUILD_THREADS'] = '2'
        env['LD_FP_WARM_THREADS'] = '1'
    prio_flag = 0x00000040 if background else 0x00004000   # IDLE vs BELOW_NORMAL
    flags = (0x08000000 | prio_flag) if os.name == 'nt' else 0
    p = subprocess.Popen([str(game_exe)], cwd=str(cwd), env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                         creationflags=flags, text=True, errors='replace')
    global running
    running = p
    job = _kill_with_launcher(p)   # noqa: F841
    if bg_wanted:   # Skip & Play was pressed while the archives were still being read
        set_background(True)

    def watch():
        stop.wait()
        if p.poll() is None:
            p.terminate()
    threading.Thread(target=watch, daemon=True).start()
    done = None
    warm = None
    for line in p.stderr:
        if stop.is_set():
            break
        m = PROGRESS.search(line)
        if m:
            pct = int(float(m.group(3)))
            ov = int(5 + pct * 0.40) if not rewarm_only else 5
            report('building', {'percent': pct, 'compiled': int(m.group(2)), 'overall': ov})
        m = DONE.search(line)
        if m:
            done = {'compiled': int(m.group(1)), 'there': int(m.group(2)), 'failed': int(m.group(3))}
        m = WARM_PROGRESS.search(line)
        if m:
            pct = int(float(m.group(5)))
            ov = pct if rewarm_only else int(45 + pct * 0.55)
            report('warming', {'percent': pct, 'done': int(m.group(1)), 'total': int(m.group(2)), 'overall': ov})
        m = WARM_DONE.search(line)
        if m:
            if m.group(1) is not None:
                warm = {'vs': int(m.group(1)), 'ps': int(m.group(2)), 'fail': 0}
            else:
                warm = {'vs': int(m.group(3)), 'ps': int(m.group(4)), 'fail': int(m.group(6))}
    p.wait()
    running = None
    if stop.is_set():
        _remove_temp_files(cache, p.pid)
        return False, {'why': 'stopped'}
    stop.set()
    if done is None:
        return False, {'why': 'code %s' % p.returncode}
    done['vs'] = warm['vs'] if warm else n_vs
    done['ps'] = warm['ps'] if warm else n_ps
    done['warm_fail'] = warm['fail'] if warm else 0
    return (p.returncode == 0), done


if __name__ == '__main__':
    import sys
    import time
    t0 = time.time()
    r = scan(sys.argv[1], sys.argv[2], lambda d, n, a: print('%d/%d %s' % (d, n, a), flush=True),
             extra_dirs=sys.argv[3:])
    if r:
        print('VP %d, FP %d, archives %d, %.1f s' % (r[0], r[1], r[2], time.time() - t0))
