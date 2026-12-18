// Rage meter button labels (2026-12-11, host/buttontags/PLAN.md section 3).
//
// The gold "L3" / "R3" beside the rage meter are two plain UI text objects in
// R_UI_SP.WAD (SCP_RM_L3_text / SCP_RM_R3_text, two pairs), not button tags and
// not a texture, so the texture pack cannot swap them. Their constructor
// (func_00021290) copies the record to obj+0x100: u32 msg id (0 = inline text)
// then the text itself at obj+0x104 (0x60 bytes). The layout built from it is
// cached and rebuilt only when the object's lists are empty (func_00021E10, the
// game's own clear), when *0x842D14 != 0 for one frame, or when a [*..] tag
// changed (func_00025070, 0x252D0-0x25320).
//
// tools/btntext_patch.py makes func_00025070 (the per-frame text update, r3 =
// the text object) call ppu_btn_text() first. Here, for a text object with msg
// id 0 whose text is exactly "L3" or "R3" (or what this hook itself wrote into
// that object), the text is set to the name for the input used last
// (ps3kit cellPad.c g_pad_last_kb):
//   controller: the Xbox button PS3_PADMAP gives l3/r3 (standard: "LS" / "RS")
//   keyboard:   the first key PS3_KEYMAP binds to l3/r3 ("LCtrl" -> "CTRL")
// A name the game font cannot draw (more than 2 characters, a character
// outside its glyph set, '[' or ']'), or no key/button at all, becomes the tag
// "[L3]" / "[R3]": the game expands tags in inline text into the gol3 / gor3
// icon, which the texture pack already swaps per device.
// After a change the game's own clear func_00021E10(obj) is called (as the
// lifted code at 0x250A4 does in this same function), so the object rebuilds
// its layout the next time it is visible, also if it is hidden right now.
// Nothing else is touched: other texts are only read (msg id, then up to 7
// bytes of text).
//
// Switches:
//   PS3_BTN_TEXT=0                 off (default on)
//   PS3_BTN_LOG=1                  "[btn] ..." lines: the names chosen, each change (at most 200 lines)
//   PS3_BTN_FORCE=pad|kb|flip:<s>  test: fixed device, or swap every <s> seconds
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <atomic>
#include "ppu_recomp.h"   /* the generated header: ppu_context, the guest loads/stores, func_00021E10 */

extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
#ifdef _WIN32
extern "C" volatile long g_pad_last_kb;   /* ps3kit/libs/input/cellPad.c: 1 keyboard last, 0 controller, -1 none yet */
extern "C" volatile long g_pad_last_type; /* ps3kit/libs/input/cellPad.c: 0 PlayStation, 1 Xbox, -1 none yet */
#endif

namespace {

enum { BT_TXT_OFF = 0x104, BT_MSG_OFF = 0x100, BT_ENTRIES = 256, BT_LOG_CAP = 200 };

struct BtCfg {
    int on = 0, log = 0;
    int force = 0;              /* 0 = auto, 1 = ps, 2 = kb, 3 = flip, 4 = xbox */
    int pad_style = 0;          /* 0 = auto (g_pad_last_type), 1 = ps, 2 = xbox */
    unsigned flip_ms = 0;
    char txt[2][3][8] = {};     /* [0 = L3, 1 = R3][0 = PlayStation, 1 = keyboard, 2 = Xbox] */
};

const char* const k_orig[2] = { "L3", "R3" };
const char* const k_ctl[2] = { "l3", "r3" };
const char* const k_tag[2] = { "[L3]", "[R3]" };

/* Characters the game font (SMF_0 Int6) has, minus '[' / ']' (they open/close a tag). MAP-GLYPH.md. */
bool bt_drawable(const char* s)
{
    /* Only 2 letters fit beside the rage meter (user 2026-12-11: "CTRL" ran under the meter); longer key names
       use the key's icon tag instead. PS3_BTN_MAXLEN=<n> changes the limit for tests. */
    static const size_t maxlen = [] { const char* e = getenv("PS3_BTN_MAXLEN"); const int v = e ? atoi(e) : 0;
                                      return (size_t)(v > 0 && v <= 6 ? v : 2); }();
    const size_t n = strlen(s);
    if (n == 0 || n > maxlen) return false;
    for (const char* p = s; *p; p++) {
        const char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) continue;
        if (!strchr(" !\"%&'()*+,-./:;=?\\_", c)) return false;
    }
    return true;
}

/* One "ctl=value" list (PS3_KEYMAP / PS3_PADMAP): the value of the LAST entry for ctl, as the runtime reads it. */
bool bt_find(const char* list, const char* ctl, char* out, size_t cap)
{
    bool got = false;
    const size_t cl = strlen(ctl);
    for (const char* p = list; p && *p; ) {
        const char* end = strchr(p, ';'); if (!end) end = p + strlen(p);
        const char* eq = (const char*)memchr(p, '=', (size_t)(end - p));
        if (eq && (size_t)(eq - p) == cl && strncmp(p, ctl, cl) == 0) {
            size_t n = (size_t)(end - eq - 1); if (n >= cap) n = cap - 1;
            memcpy(out, eq + 1, n); out[n] = 0; got = true;
        }
        p = *end ? end + 1 : end;
    }
    return got;
}

/* A key name as the launcher writes it (cellPad.c pad_vk_from_name) -> short capitals; NULL = not a key cellPad knows. */
const char* bt_key_name(const char* s, size_t n, char* buf)
{
    static const struct { const char* name; const char* show; } names[] = {
        { "Space", "SPACE" }, { "Enter", "ENTER" }, { "Tab", "TAB" }, { "Backspace", "BKSP" },
        { "Escape", "ESC" }, { "Up", "UP" }, { "Down", "DOWN" }, { "Left", "LEFT" }, { "Right", "RIGHT" },
        { "LShift", "SHIFT" }, { "RShift", "SHIFT" }, { "LCtrl", "CTRL" }, { "RCtrl", "CTRL" },
        { "LAlt", "ALT" }, { "RAlt", "ALT" }, { "Comma", "," }, { "Period", "." }, { "Slash", "/" },
        { "Semicolon", ";" }, { "Quote", "'" }, { "LBracket", "[" }, { "RBracket", "]" }, { "Minus", "-" },
        { "Equals", "=" }, { "Grave", "`" }, { "Backslash", "\\" }, { "Insert", "INS" }, { "Delete", "DEL" },
        { "Home", "HOME" }, { "End", "END" }, { "PageUp", "PGUP" }, { "PageDown", "PGDN" },
        { "CapsLock", "CAPS" }, { "Mouse1", "LMB" }, { "Mouse2", "RMB" }, { "Mouse3", "MMB" },
        { "Mouse4", "M4" }, { "Mouse5", "M5" },
    };
    if (n == 1 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= '0' && s[0] <= '9'))) { buf[0] = s[0]; buf[1] = 0; return buf; }
    if (n == 1 && s[0] >= 'a' && s[0] <= 'z') { buf[0] = (char)(s[0] - 'a' + 'A'); buf[1] = 0; return buf; }
    if (n == 4 && strncmp(s, "Num", 3) == 0 && s[3] >= '0' && s[3] <= '9') { snprintf(buf, 8, "NUM%c", s[3]); return buf; }
    if ((n == 2 || n == 3) && s[0] == 'F') {
        const int f = atoi(s + 1);
        if (f >= 1 && f <= 12) { snprintf(buf, 8, "F%d", f); return buf; }
    }
    for (const auto& e : names)
        if (strlen(e.name) == n && strncmp(e.name, s, n) == 0) return e.show;
    return nullptr;
}

/* PS3_PADMAP source name (cellPad.c pad_padmap_load srcs) -> Xbox or PlayStation label; NULL = none / unknown. */
const char* bt_pad_name(const char* s, int xbox)
{
    static const struct { const char* name; const char* xb; const char* ps; } srcs[] = {
        { "a", "A", "[X]" }, { "b", "B", "[O]" }, { "x", "X", "[S]" }, { "y", "Y", "[T]" },
        { "lb", "LB", "L1" }, { "rb", "RB", "R1" }, { "lt", "LT", "L2" }, { "rt", "RT", "R2" },
        { "ls", "LS", "L3" }, { "rs", "RS", "R3" }, { "back", "VIEW", "SELECT" },
        { "start", "MENU", "START" }, { "guide", "GUIDE", "PS" }, { "up", "UP", "UP" },
        { "down", "DOWN", "DOWN" }, { "left", "LEFT", "LEFT" }, { "right", "RIGHT", "RIGHT" },
    };
    for (const auto& e : srcs)
        if (strcmp(e.name, s) == 0) return xbox ? e.xb : e.ps;
    return nullptr;
}

void bt_set(char* dst, const char* name, int which)
{
    snprintf(dst, 8, "%s", name && bt_drawable(name) ? name : k_tag[which]);
}

BtCfg bt_make_cfg()
{
    BtCfg c;
    const char* e = getenv("PS3_BTN_TEXT");
    c.on = !(e && e[0] == '0');
    e = getenv("PS3_BTN_LOG");
    c.log = e && *e && strcmp(e, "0") != 0;
    e = getenv("PS3_BTN_PAD_STYLE");
    if (e && strcmp(e, "ps") == 0) c.pad_style = 1;
    else if (e && strcmp(e, "xbox") == 0) c.pad_style = 2;
    e = getenv("PS3_BTN_FORCE");
    if (e && strcmp(e, "ps") == 0) c.force = 1;
    else if (e && (strcmp(e, "xbox") == 0 || strcmp(e, "pad") == 0)) c.force = 4;
    else if (e && strcmp(e, "kb") == 0) c.force = 2;
    else if (e && strncmp(e, "flip:", 5) == 0) {
        const double s = atof(e + 5);
        c.flip_ms = s > 0.05 ? (unsigned)(s * 1000.0) : 0;
        c.force = c.flip_ms ? 3 : 0;
    }
    const char* pm = getenv("PS3_PADMAP");
    const char* km = getenv("PS3_KEYMAP");
    for (int w = 0; w < 2; w++) {
        /* PlayStation (0) and Xbox (2): standard l3 = L3/LS, r3 = R3/RS; PS3_PADMAP overrides */
        const char* ps_pad = w ? "R3" : "L3";
        const char* xb_pad = w ? "RS" : "LS";
        char v[64];
        if (pm && bt_find(pm, k_ctl[w], v, sizeof v)) {
            if (strcmp(v, "none") == 0) { ps_pad = nullptr; xb_pad = nullptr; }
            else {
                if (const char* p = bt_pad_name(v, 0)) ps_pad = p;
                if (const char* p = bt_pad_name(v, 1)) xb_pad = p;
            }
        }
        bt_set(c.txt[w][0], ps_pad, w);
        bt_set(c.txt[w][2], xb_pad, w);
        /* keyboard (1): first key cellPad knows in l3 / r3; none -> tag */
        const char* key = nullptr; char kb[8];
        char keys[256];
        if (km && *km && bt_find(km, k_ctl[w], keys, sizeof keys)) {
            for (const char* q = keys; *q && !key; ) {
                const char* comma = strchr(q, ','); if (!comma) comma = q + strlen(q);
                key = bt_key_name(q, (size_t)(comma - q), kb);
                q = *comma ? comma + 1 : comma;
            }
        }
        bt_set(c.txt[w][1], key, w);
    }
    if (c.log)
        printf("[btn] %s: L3 -> ps \"%s\" / xb \"%s\" / kb \"%s\", R3 -> ps \"%s\" / xb \"%s\" / kb \"%s\", style %s\n",
               c.on ? "on" : "off (PS3_BTN_TEXT=0)",
               c.txt[0][0], c.txt[0][2], c.txt[0][1], c.txt[1][0], c.txt[1][2], c.txt[1][1],
               c.pad_style == 1 ? "ps" : c.pad_style == 2 ? "xbox" : "auto");
    return c;
}

const BtCfg& bt_cfg()
{
    static const BtCfg c = bt_make_cfg();   /* thread-safe one-time init */
    return c;
}

int bt_device(const BtCfg& c)
{
    if (c.force == 1) return 0;
    if (c.force == 2) return 1;
    if (c.force == 4) return 2;
    if (c.force == 3) {
        using namespace std::chrono;
        const auto ms = (unsigned long long)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
        return (int)((ms / c.flip_ms) % 3);
    }
#ifdef _WIN32
    if (g_pad_last_kb == 1) return 1;
    if (c.pad_style == 1) return 0;
    if (c.pad_style == 2) return 2;
    return g_pad_last_type == 1 ? 2 : 0;
#else
    return c.pad_style == 2 ? 2 : 0;
#endif
}

/* The objects this hook has seen with "L3"/"R3": which one it was and the device its text was last written for
 * (-2 = not yet). Bounded; when full, the entry not seen for longest is reused (a live text object is seen every
 * frame its update runs, so only gone objects fall out). */
struct BtEnt { uint32_t obj; uint8_t orig; int8_t dev; uint32_t seen; };
BtEnt g_ent[BT_ENTRIES];
int g_nent;
uint32_t g_tick;
int g_logged;
std::atomic<int> g_mu{0};   /* spin lock: only the few L3/R3 candidate calls a frame take it */
struct BtLock {
    BtLock() { int z = 0; while (!g_mu.compare_exchange_weak(z, 1, std::memory_order_acquire)) z = 0; }
    ~BtLock() { g_mu.store(0, std::memory_order_release); }
};

BtEnt* bt_lookup(uint32_t obj)
{
    for (int i = 0; i < g_nent; i++) if (g_ent[i].obj == obj) return &g_ent[i];
    return nullptr;
}

BtEnt* bt_add(uint32_t obj)
{
    if (g_nent < BT_ENTRIES) { g_ent[g_nent] = BtEnt{ obj, 0, -2, g_tick }; return &g_ent[g_nent++]; }
    int old = 0;
    for (int i = 1; i < BT_ENTRIES; i++) if ((uint32_t)(g_tick - g_ent[i].seen) > (uint32_t)(g_tick - g_ent[old].seen)) old = i;
    g_ent[old] = BtEnt{ obj, 0, -2, g_tick };
    return &g_ent[old];
}

void bt_drop(BtEnt* e) { *e = g_ent[--g_nent]; }

/* The game's own clear, func_00021E10(obj), with every register put back after (only guest memory changes). */
void bt_clear(ppu_context* ctx, uint32_t obj)
{
    ppu_context save = *ctx;
    ctx->gpr[3] = obj;
    ctx->lr = 0x00025070;   /* as a call from the function's entry; the callee only saves and restores it */
    func_00021E10(ctx);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = nullptr; tf((void*)ctx); }
    memcpy(ctx->gpr, save.gpr, sizeof save.gpr);
    memcpy(ctx->fpr, save.fpr, sizeof save.fpr);
    memcpy(ctx->vr, save.vr, sizeof save.vr);
    ctx->cr = save.cr; ctx->lr = save.lr; ctx->ctr = save.ctr; ctx->xer = save.xer;
    ctx->fpscr = save.fpscr; ctx->vscr = save.vscr; ctx->vrsave = save.vrsave; ctx->cia = save.cia;
    /* reserve_* stay as the call left them: a store-conditional inside it ended any earlier reservation, as on hardware */
}

} // namespace

extern "C" void ppu_btn_text(ppu_context* ctx)
{
    const BtCfg& c = bt_cfg();
    if (!c.on) return;
    const uint32_t obj = (uint32_t)ctx->gpr[3];
    if (obj < 0x10000u) return;
    if (vm_read32(obj + BT_MSG_OFF) != 0) return;   /* a MSGS text, not inline */
    char t[8]; int n = 0;
    for (; n < 7; n++) { t[n] = (char)vm_read8(obj + BT_TXT_OFF + (uint32_t)n); if (!t[n]) break; }
    if (n == 7 || n == 0) return;                   /* longer than anything this hook writes, or empty (1 char: a key such as "V") */
    int orig = -1;
    if (strcmp(t, "L3") == 0) orig = 0;
    else if (strcmp(t, "R3") == 0) orig = 1;
    else {
        bool ours = false;
        for (int w = 0; w < 2 && !ours; w++) for (int d = 0; d < 3; d++) if (strcmp(t, c.txt[w][d]) == 0) { ours = true; break; }
        if (!ours) return;
    }
    const int dev = bt_device(c);
    char want[8];
    {
        BtLock lk;
        g_tick++;
        BtEnt* e = bt_lookup(obj);
        if (orig >= 0) {
            /* the game's own "L3"/"R3": new object, or this address holds a new one */
            if (!e) e = bt_add(obj);
            if (e->orig != orig || e->dev < 0 || strcmp(t, c.txt[e->orig][e->dev]) != 0) { e->orig = (uint8_t)orig; e->dev = -2; }
        } else {
            if (!e) return;                                         /* same text, but not an object we changed */
            if (strcmp(t, c.txt[e->orig][e->dev < 0 ? 0 : e->dev]) != 0 || e->dev < 0) { bt_drop(e); return; }
        }
        e->seen = g_tick;
        if (e->dev == dev) return;
        snprintf(want, sizeof want, "%s", c.txt[e->orig][dev]);
        if (strcmp(want, t) == 0) { e->dev = (int8_t)dev; return; }   /* same name on both devices: nothing to redo */
        for (int i = 0; ; i++) { vm_write8(obj + BT_TXT_OFF + (uint32_t)i, (uint8_t)want[i]); if (!want[i]) break; }
        e->dev = (int8_t)dev;
        if (c.log && g_logged < BT_LOG_CAP) {
            g_logged++;
            printf("[btn] obj=0x%08X %s: \"%s\" -> \"%s\" (%s)%s\n", obj, k_orig[e->orig], t, want,
                   dev == 1 ? "kb" : dev == 2 ? "xbox" : "ps",
                   g_logged == BT_LOG_CAP ? " [log cap reached]" : "");
            fflush(stdout);
        }
    }
    bt_clear(ctx, obj);
}
