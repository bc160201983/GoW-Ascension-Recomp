"""Hook three lifted functions into host/ascension_levelorder.cpp (a floor under Kratos while the story swaps levels).

usage: python tools/levelorder_patch.py src/recomp            patch in place
       python tools/levelorder_patch.py src/recomp OUT_DIR    write the patched files into OUT_DIR, leave src/recomp alone

  func_00041AF8  applies the queued phase requests   -> ppu_level_hold: nonzero leaves the queue for a later frame
  func_000A8D10  a character starts to fall          -> ppu_fall_hold: nonzero refuses the fall
  func_001E6078  carries out a pending teleport      -> ppu_level_tick: once per frame

Each call goes to the top of the function. Idempotent; run it again after a relift.
"""
import glob
import os
import sys

TAG = "   /* host/ascension_levelorder.cpp */"
HOOKS = {
    "func_00041AF8": ('extern "C" int ppu_level_hold(ppu_context* ctx);', "    if (ppu_level_hold(ctx)) return;"),
    "func_000A8D10": ('extern "C" int ppu_fall_hold(ppu_context* ctx);', "    if (ppu_fall_hold(ctx)) return;"),
    "func_001E6078": ('extern "C" void ppu_level_tick(ppu_context* ctx);', "    ppu_level_tick(ctx);"),
}


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    src, out = sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else None
    todo = dict(HOOKS)
    for path in sorted(glob.glob(os.path.join(src, "ppu_recomp_*.cpp"))):
        text = open(path, encoding="latin-1", newline="").read()
        names, new = [], 0
        for fn, (decl, stmt) in list(todo.items()):
            head = "void %s(ppu_context* ctx) {" % fn
            i = text.find(head)
            if i < 0:
                continue
            nl = "\r\n" if text[i + len(head)] == "\r" else "\n"
            j = i + len(head) + len(nl)
            if not text.startswith(stmt, j):
                text = text[:i] + decl + TAG + nl + text[i:j] + stmt + TAG + nl + text[j:]
                new += 1
            names.append(fn)
            del todo[fn]
        if not names:
            continue
        dst = os.path.join(out, os.path.basename(path)) if out else path
        if new or out:
            if out:
                os.makedirs(out, exist_ok=True)
            tmp = dst + ".tmp"
            open(tmp, "w", encoding="latin-1", newline="").write(text)
            os.replace(tmp, dst)
        print("%s: %s %s" % (dst, "hooked" if new else "already hooked", " ".join(names)))
    if todo:
        sys.exit("not found: %s" % " ".join(todo))


if __name__ == "__main__":
    main()
