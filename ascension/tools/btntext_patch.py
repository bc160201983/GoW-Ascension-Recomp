"""Hook the UI text update (func_00025070) into host/ascension_btntext.cpp.

usage: python tools/btntext_patch.py src/recomp

func_00025070(obj) runs every frame for each live UI text object (from
func_00025680) and decides whether its cached layout is rebuilt. This puts
`ppu_btn_text(ctx);` as the first statement of its body, before the lifted
prologue loads any register, so the host can swap the rage meter's literal
"L3"/"R3" (R_UI_SP.WAD SCP_RM_L3_text / SCP_RM_R3_text, msg id 0) for "LS"/"RS"
or the bound key name, following the input used last (PS3_BTN_TEXT=0: off).
The host function restores every register it touches, so the lifted body runs
exactly as before. See host/buttontags/PLAN.md section 3.
Idempotent; run it again after a relift.
"""
import glob
import os
import sys

FN = "func_00025070"
DECL = 'extern "C" void ppu_btn_text(ppu_context* ctx);   /* tools/btntext_patch.py */'
STMT = "    ppu_btn_text(ctx);   /* PS3_BTN_TEXT */"
FIRST = "    uint64_t r0_ = ctx->gpr[0];"


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    found = False
    for d in sys.argv[1:]:
        for path in sorted(glob.glob(os.path.join(d, "ppu_recomp_*.cpp"))):
            text = open(path, encoding="latin-1", newline="").read()
            head = "void %s(ppu_context* ctx) {" % FN
            i = text.find(head)
            if i < 0:
                continue
            found = True
            k = text.find("\n")
            nl = "\r\n" if k > 0 and text[k - 1] == "\r" else "\n"
            if text.find(head, i + 1) >= 0:
                sys.exit("%s: %s is defined twice" % (path, FN))
            j = i + len(head) + len(nl)
            if text[i + len(head):j] != nl:
                sys.exit("%s: no line break after the head of %s" % (path, FN))
            if text[j:j + len(STMT) + len(nl)] == STMT + nl:
                print("%s: already hooked" % path)
                continue
            # classic / regcache lift: "    uint64_t r0_ = ctx->gpr[0];"; lean lift: "    int _sk;" first
            if not (text.startswith(FIRST + nl, j) or text.startswith("    int _sk;" + nl, j)):
                sys.exit("%s: %s does not start with its register loads: the lift changed" % (path, FN))
            text = text[:i] + DECL + nl + text[i:j] + STMT + nl + text[j:]
            tmp = path + ".tmp"
            open(tmp, "w", encoding="latin-1", newline="").write(text)
            os.replace(tmp, path)
            print("%s: hooked %s" % (path, FN))
    if not found:
        sys.exit("%s not found" % FN)


if __name__ == "__main__":
    main()
