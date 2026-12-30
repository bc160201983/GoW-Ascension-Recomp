// God of War: Ascension: keeps a floor under Kratos while the story swaps levels around him.
//
// The story levels are WADs. A script command "SetPhase n" writes a request (queue 0x85AEE4) and func_00041AF8 applies it:
// levels that are not on the phase's list are dropped, with their collision. A script teleport is another request, carried
// out by func_001E6078 once its level is there. The two are only ordered by timers in the scripts, so in the ending and in
// the chapter 20 living room Kratos can stand on a floor that has just been dropped. He then falls out of the level.
//
// Three guards, each with a time limit; when it is over the game goes on as it does without them:
//   1. ppu_level_hold (top of func_00041AF8): FuryBAS phase 70, 80 or 90 waits in its queue while it would drop the floor he
//      stands on or the level a pending teleport leads to. A phase 70 that comes late, after 80 or 90, is taken out: its timer
//      (12 s) was overtaken by the scene, and it would drop the rooms the scene plays in.
//   2. ppu_fall_hold (top of func_000A8D10, "start to fall"): when the ground step finds no floor because the level was
//      dropped, he stays where he is.
//   3. ppu_level_tick (top of func_001E6078, once per frame): when he falls some other way (a scene lets go of him with no
//      floor under him, or he slides off the small floor of one of the two cinematic rooms), he is put back to his last safe place, and guard 2 keeps him there.
// They end as soon as he stands on a loaded floor or the teleport has been carried out. Outside FuryBAS 65-90 and
// StatBAS 95-102 nothing is held.
//
// tools/levelorder_patch.py puts the three calls into the lifted functions.
//
// Switches:
//   PS3_LEVEL_GUARD=0    guards off (default: on). One "[level] guard: ..." line each time one of them has acted.
//   PS3_LEVEL_LOG=1      log WADs coming and going, phase requests, teleports, movies and Kratos' position
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include "ppu_recomp.h"   /* the generated header: ppu_context, the guest loads/stores, func_XXXXXXXX */

extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);

namespace {

/* Measured: 2.0 s and 3.3 s from a phase request to its levels being there. */
constexpr double HOLD_MS = 6000.0;    /* guard 1: a held phase holds the story too, so keep it short */
constexpr double FALL_MS = 10000.0;   /* guards 2 and 3: the story goes on meanwhile */
constexpr int    BACKS = 3;            /* guard 3: this many times for one lost floor */
constexpr float  FELL = 3.0f;         /* guard 3 acts this far below the safe place; a shorter drop may land on another floor */

enum : uint32_t {
    WAD_TAB = 0x846460, WAD_N = 0x819D38, WAD_SZ = 0x58, WAD_MAX = 512,
    W_FLAGS = 0x14, W_ID = 0x18, W_PHASE = 0x1C, W_SLOT = 0x20, W_NAME = 0x34,
    WF_WANTED = 0x80000000, WF_ACTIVE = 0x00100000, WF_UNLOADING = 0x00040000,
    PH_QUEUE = 0x85AEE4, PH_COUNT = 0x85AF64,                             /* pairs: base level id, phase */
    TP_POINT = 0x894EA8, TP_LEVEL = 0x894EF9,                             /* the pending teleport's two names */
    MOVIE_NAME = 0x894E38, MOVIE_ON = 0x8952C0, MOVIE_STATE = 0x8952C4,
    FLOOR_LEVEL = 0x819D80,                                               /* name of the level he stands on (func_00041CC4) */
    H_MATRIX = 0x10, H_POS = 0x40, H_FRAME_POS = 0x180, H_MODE = 0x200, H_HEALTH = 0x214, H_FLOOR = 0x1430, H_GROUND_MAT = 0x15FC,
    M_FALL = 4, M_UNDECIDED = 0, M_SCENE = 0xB,                           /* 1, 2 and 0x13: on the ground */
    H_LEFT_GROUND = 0x1628, GAME_PAUSED = 0x83D1B8,
    /* The two ground steps that call "start to fall", and where the wanted position is in their frames: func_000B32A0 (every
       floor of these scenes) and func_000C51C0 (floors marked Narrow). */
    LR_STEP = 0x000B3DFC, STEP_TARGET = 0x100, LR_NARROW = 0x000C554C, NARROW_TARGET = 0xD0,
};

/* The levels with a floor in these two scenes. Boxes and heights are from the WADs' collision and fall-h2's log. */
struct Room { const char* name; bool stat, tiny; float x0, x1, z0, z1, y; };
const Room k_rooms[] = {
    { "Fury400",    false, false, -8.1f, 45.7f, -23.0f, 15.9f,  -116.0f },
    { "Fury450",    false, false, -9.5f, 28.3f, -26.3f, 114.2f, -116.0f },
    { "Fury800",    false, true,  -2.0f, 2.0f,  -2.0f,  2.0f,   0.0f },
    { "Fury900IGC", false, true,  -2.0f, 2.0f,  -2.0f,  2.0f,   0.0f },
    { "Stat475",    true,  false, 0.f, 0.f, 0.f, 0.f, 0.f },               /* no box: its frame is not known */
};
constexpr int ROOMS = (int)(sizeof k_rooms / sizeof k_rooms[0]);

double now_ms()
{
    using namespace std::chrono;
    static const steady_clock::time_point t0 = steady_clock::now();
    return duration<double, std::milli>(steady_clock::now() - t0).count();
}

/* Time since the last call, at most 100 ms: a load or a hitch must not use up a time limit. */
double step_ms(double& last) { const double t = now_ms(), d = t - last; last = t; return d < 0 ? 0 : d > 100.0 ? 100.0 : d; }

bool switch_on(const char* name, bool dflt) { const char* e = getenv(name); return e && *e ? strcmp(e, "0") != 0 : dflt; }
bool guard_on() { static const bool on = switch_on("PS3_LEVEL_GUARD", true); return on; }

std::string gstr(uint32_t ea, size_t cap = 80)
{
    std::string s;
    for (size_t i = 0; i < cap; i++) { const char c = (char)vm_read8(ea + (uint32_t)i); if (!c) break; s += (c >= 32 && c < 127) ? c : '?'; }
    return s;
}

bool same(uint32_t ea, const char* s) { for (;; ea++, s++) { const char c = (char)vm_read8(ea); if (c != *s) return false; if (!c) return true; } }

float gflt(uint32_t ea) { const uint32_t v = vm_read32(ea); float f; memcpy(&f, &v, 4); return f; }

/* Calls a lifted function with the game's stack moved down by `room`, then puts every register back. */
uint64_t call(ppu_context* ctx, void (*fn)(ppu_context*), uint32_t room, uint64_t a3, uint64_t a4 = 0, uint64_t a5 = 0)
{
    ppu_context save = *ctx;
    ctx->gpr[1] -= room;
    ctx->gpr[3] = a3; ctx->gpr[4] = a4; ctx->gpr[5] = a5;
    ctx->lr = 0x001E6078;
    fn(ctx);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = nullptr; tf((void*)ctx); }
    const uint64_t r3 = ctx->gpr[3];
    memcpy(ctx->gpr, save.gpr, sizeof save.gpr);
    memcpy(ctx->fpr, save.fpr, sizeof save.fpr);
    memcpy(ctx->vr, save.vr, sizeof save.vr);
    ctx->cr = save.cr; ctx->lr = save.lr; ctx->ctr = save.ctr; ctx->xer = save.xer;
    ctx->fpscr = save.fpscr; ctx->vscr = save.vscr; ctx->vrsave = save.vrsave; ctx->cia = save.cia;
    return r3;
}

uint32_t hero(ppu_context* ctx) { return (uint32_t)call(ctx, func_001F7048, 0x100, 0); }

/* ---- the WAD table ------------------------------------------------------------------------------------------------ */
uint32_t wad_find(const char* name)
{
    const uint32_t n = vm_read32(WAD_N);
    for (uint32_t i = 0; i < n && i < WAD_MAX; i++) if (same(WAD_TAB + i * WAD_SZ + W_NAME, name)) return WAD_TAB + i * WAD_SZ;
    return 0;
}

/* The two base levels are asked for every frame: remember where they were. */
uint32_t base_find(bool stat)
{
    static std::atomic<uint32_t> at[2];
    const char* const name = stat ? "StatBAS" : "FuryBAS";
    uint32_t e = at[stat].load(std::memory_order_relaxed);
    if (!e || !same(e + W_NAME, name)) { e = wad_find(name); at[stat].store(e, std::memory_order_relaxed); }
    return e;
}

/* Loaded, and not about to go. */
bool wad_here(uint32_t e)
{
    if (!e) return false;
    const uint32_t f = vm_read32(e + W_FLAGS);
    return (int32_t)vm_read32(e + W_SLOT) >= 0 && (f & WF_WANTED) && (f & WF_ACTIVE) && !(f & WF_UNLOADING);
}

/* Is the story in the part of this base level that is guarded? FuryBAS 65 is only watched, its levels are dropped from 70 on. */
bool in_part(bool stat, uint32_t first)
{
    const uint32_t e = base_find(stat);
    if (!e || (int32_t)vm_read32(e + W_SLOT) < 0 || !(vm_read32(e + W_FLAGS) & WF_ACTIVE)) return false;
    const uint32_t p = vm_read32(e + W_PHASE);
    return stat ? p >= 95 && p <= 102 : p >= first && p <= 90;
}

int room_of(uint32_t e) { for (int i = 0; e && i < ROOMS; i++) if (same(e + W_NAME, k_rooms[i].name)) return i; return -1; }

bool over(const Room& r, float x, float y, float z) { return !r.stat && x >= r.x0 && x <= r.x1 && z >= r.z0 && z <= r.z1 && y >= r.y - 3.f && y <= r.y + 10.f; }

bool on_ground(uint32_t mode) { return mode == 1 || mode == 2 || mode == 0x13; }

/* The WAD whose floor he stands on, 0 = none (the game clears H_FLOOR when that level goes away, func_000BF5F0). */
uint32_t floor_wad(uint32_t h)
{
    if (!on_ground(vm_read32(h + H_MODE))) return 0;
    const uint32_t node = vm_read32(h + H_FLOOR);
    if (!node || (node & 3) || node >= 0x40000000u) return 0;
    const uint32_t e = vm_read32(node + 0x40);
    return e >= WAD_TAB && e < WAD_TAB + WAD_MAX * WAD_SZ && (e - WAD_TAB) % WAD_SZ == 0 ? e : 0;
}

/* ---- guards 2 and 3: no fall while the floor is gone --------------------------------------------------------------- */
struct Fall {
    int room = -1; uint32_t wad = 0;              /* the last floor he stood on, or the level he was teleported to */
    bool calm = false;                            /* he was on the ground or in a scene before this fall, not jumping */
    bool have_safe = false; uint32_t safe[16]{};  /* his matrix there */
    bool put_back = false, on = false, spent = false;
    int backs = 0;                                /* times put back since he last had a floor */
    double ms = 0, last = 0;
    bool pending = false; std::string to;         /* the teleport seen last */
    bool placed = false;                          /* a teleport has just put him somewhere */
};
std::mutex g_mx;                     /* the ground step may run on another thread than the frame step */
Fall g_fall;
std::atomic<uint32_t> g_hero{0};     /* 0: outside the two scenes */

void fall_end(const std::string& why)
{
    if (g_fall.on) {
        printf("[level] guard: Kratos kept from falling for %.0f ms, floor of %s (%s): %s\n", g_fall.ms, k_rooms[g_fall.room].name,
               wad_here(g_fall.wad) ? "he left its edge" : "unloaded", why.c_str());
        fflush(stdout);
    }
    g_fall.on = false; g_fall.ms = 0;
}

/* A teleport that was pending and is gone has been carried out: from here on its level is his floor. */
void watch_teleport()
{
    const bool now = vm_read8(TP_POINT) != 0;
    if (now) g_fall.to = gstr(TP_LEVEL, 31);
    else if (g_fall.pending) {
        fall_end("teleported to " + g_fall.to);
        g_fall.wad = g_fall.to.empty() ? 0 : wad_find(g_fall.to.c_str());
        g_fall.room = room_of(g_fall.wad);
        g_fall.calm = g_fall.have_safe = g_fall.put_back = g_fall.spent = false; g_fall.backs = 0;
        g_fall.placed = true;
    }
    g_fall.pending = now;
}

/* May a fall that starts now be refused? The floor he had must be gone, or be one of the two small ones. */
bool floor_lost()
{
    if (g_fall.room < 0 || g_fall.spent) return false;
    const Room& r = k_rooms[g_fall.room];
    return in_part(r.stat, 70) && (r.tiny || !wad_here(g_fall.wad));
}

/* Another floor to land on: the arenas only. The two cinematic rooms lie at one place, 116 above, and he is leaving one. */
bool other_floor(uint32_t h)
{
    const float x = gflt(h + H_POS), y = gflt(h + H_POS + 4), z = gflt(h + H_POS + 8);
    for (const Room& r : k_rooms) if (!r.tiny && over(r, x, y, z) && wad_here(wad_find(r.name))) return true;
    return false;
}

void fall_begin() { if (!g_fall.on) { g_fall.on = true; g_fall.ms = 0; g_fall.last = now_ms(); } }

/* Puts him back with the two calls a script teleport uses (func_001E5A30: his functions +0x38 and +0x3C; 8 = start no fall). */
bool put_back(ppu_context* ctx, uint32_t h, const uint32_t (&m)[16])
{
    const uint32_t vt = vm_read32(h);
    if (vt < 0x10000 || vt >= 0x40000000u || (vt & 3)) return false;
    const uint32_t d1 = vm_read32(vt + 0x38), d2 = vm_read32(vt + 0x3C);
    if (d1 < 0x10000 || d1 >= 0x40000000u || d2 < 0x10000 || d2 >= 0x40000000u) return false;
    if (vm_read32(d1) != 0x000A8920 || vm_read32(d2) != 0x000BFF8C) return false;
    const uint32_t p = ((uint32_t)ctx->gpr[1] - 0x200u) & ~0xFu;   /* in the game's stack, above the callees' frames */
    for (uint32_t i = 0; i < 16; i++) vm_write32(p + i * 4, m[i]);
    call(ctx, func_000A8920, 0x300, h, p, 0);
    call(ctx, func_000BFF8C, 0x300, h, p, 8);
    if (vm_read32(h + H_MODE) != 1) call(ctx, func_00083358, 0x300, h, 1);
    return true;
}

void keep_place(uint32_t h) { for (uint32_t i = 0; i < 16; i++) g_fall.safe[i] = vm_read32(h + H_MATRIX + i * 4); g_fall.have_safe = true; }

void fall_tick(ppu_context* ctx, uint32_t h)
{
    std::unique_lock<std::mutex> lk(g_mx);
    if (!h || gflt(h + H_HEALTH) <= 0.f) { fall_end("he is gone"); g_fall = Fall(); return; }
    watch_teleport();
    const uint32_t mode = vm_read32(h + H_MODE), e = floor_wad(h);
    if (e && wad_here(e)) {
        fall_end("he stands on " + gstr(e + W_NAME, 36));
        g_fall.wad = e; g_fall.room = room_of(e);
        g_fall.put_back = g_fall.spent = false; g_fall.backs = 0;
    }
    if (g_fall.placed) { keep_place(h); g_fall.calm = true; g_fall.placed = false; }   /* the teleport's point is the first safe place */
    if (g_fall.on) {
        { const double d = step_ms(g_fall.last); if (!vm_read8(GAME_PAUSED)) g_fall.ms += d; }
        if (mode == M_SCENE) { fall_end("a scene has him"); g_fall.put_back = false; }
        else if (g_fall.ms > FALL_MS) { fall_end("time limit"); g_fall.spent = true; g_fall.put_back = false; }
    }
    if (mode == M_FALL || mode == M_UNDECIDED) {
        float safe_y = 0; if (g_fall.have_safe) memcpy(&safe_y, &g_fall.safe[13], 4);
        if (g_fall.calm && g_fall.have_safe && gflt(h + H_POS + 4) < safe_y - FELL && floor_lost()) {
            bool done = false;
            if (g_fall.backs < BACKS) {
                uint32_t m[16]; memcpy(m, g_fall.safe, sizeof m);
                lk.unlock();
                done = put_back(ctx, h, m);
                lk.lock();
            }
            if (done) { fall_begin(); g_fall.put_back = true; g_fall.backs++; }
            else { fall_end("he can not be put back"); g_fall.spent = true; g_fall.put_back = false; }
        }
    }
    else if (mode == M_SCENE || on_ground(mode)) {
        g_fall.calm = true;
        if ((e && mode != 2) || mode == M_SCENE) keep_place(h);   /* 2: slipping at an edge, no place to come back to */
    }
    else if (!floor_lost()) g_fall.calm = false;              /* a jump; one off a lost floor is still caught */
}

/* ---- guard 1: the phase request waits ------------------------------------------------------------------------------ */
struct Hold { bool on = false; uint32_t phase = 0, spent = 0; double ms = 0, last = 0; std::string why; };
Hold g_hold;                         /* only func_00041AF8's thread */

void hold_end(const char* how)
{
    if (g_hold.on) { printf("[level] guard: phase %u of FuryBAS held for %.0f ms, %s: %s\n", g_hold.phase, g_hold.ms, g_hold.why.c_str(), how); fflush(stdout); }
    g_hold.on = false; g_hold.ms = 0;
}

/* The phase of this base level that was applied last (its entry in the WAD table already has the requested one). */
uint32_t applied_phase(ppu_context* ctx, uint32_t id)
{
    const uint32_t obj = (uint32_t)call(ctx, func_00110A10, 0x100, 0);
    return obj ? (uint32_t)call(ctx, func_001B8E84, 0x100, obj, id) : 0;
}

/* Why phase `ph` should wait; empty = let it go. */
std::string hold_reason(ppu_context* ctx, uint32_t id, uint32_t ph)
{
    const uint32_t h = hero(ctx);
    if (!h || gflt(h + H_HEALTH) <= 0.f) return "";
    const uint32_t mgr = (uint32_t)call(ctx, func_0032A29C, 0x100, 0);
    const uint32_t rec = (uint32_t)call(ctx, func_001B267C, 0x100, mgr, id, ph);   /* +4 count, +8 the WAD ids the phase keeps */
    if (!rec || vm_read32(rec) != ph) return "";
    const uint32_t n = vm_read32(rec + 4), ids = vm_read32(rec + 8);
    if (!n || n > 64 || !ids) return "";
    const auto keeps = [&](uint32_t e) { for (uint32_t i = 0; e && i < n; i++) if (vm_read32(ids + i * 4) == vm_read32(e + W_ID)) return true; return false; };

    /* A teleport that waits for a level this phase brings: holding the phase would hold the teleport as well. */
    if (vm_read8(TP_POINT) && vm_read8(TP_LEVEL)) {
        const uint32_t to = wad_find(gstr(TP_LEVEL, 31).c_str());
        if (to && keeps(to) && !wad_here(to)) return "";
        if (to && !keeps(to) && wad_here(to)) return "a teleport to " + gstr(to + W_NAME, 36) + " is pending";
    }
    const uint32_t e = floor_wad(h); const int r = room_of(e);
    if (r < 0 || k_rooms[r].stat || keeps(e) || !wad_here(e)) return "";
    const float x = gflt(h + H_POS), y = gflt(h + H_POS + 4), z = gflt(h + H_POS + 8);
    for (const Room& k : k_rooms) if (over(k, x, y, z)) { const uint32_t o = wad_find(k.name); if (keeps(o) && wad_here(o)) return ""; }
    return std::string("he stands on ") + k_rooms[r].name;
}

/* ---- log ---------------------------------------------------------------------------------------------------------- */
struct Wad { uint32_t flags, phase, slot; };

void log_tick(uint32_t h)
{
    static Wad last[WAD_MAX]; static bool seen[WAD_MAX];
    static std::string q0, tp0, mv0, fl0;
    static uint32_t frame, mode0; static float hp0 = -1.f, y0; static double t_pos;
    const double t = now_ms(); frame++;
    const uint32_t n = vm_read32(WAD_N);
    for (uint32_t i = 0; i < n && i < WAD_MAX; i++) {
        const uint32_t e = WAD_TAB + i * WAD_SZ;
        const Wad w = { vm_read32(e + W_FLAGS), vm_read32(e + W_PHASE), vm_read32(e + W_SLOT) };
        if (!seen[i] || w.slot != last[i].slot || w.phase != last[i].phase || (w.flags ^ last[i].flags) & (0xFF000000u | WF_ACTIVE | WF_UNLOADING))
            printf("[level] t=%.1f f=%u wad %s: slot %d phase %d flags %08X (slot %d phase %d flags %08X)\n", t, frame, gstr(e + W_NAME, 36).c_str(),
                   (int)w.slot, (int)w.phase, w.flags, seen[i] ? (int)last[i].slot : -9, seen[i] ? (int)last[i].phase : -9, seen[i] ? last[i].flags : 0);
        last[i] = w; seen[i] = true;
    }
    std::string s;
    for (uint32_t i = 0, k = vm_read32(PH_COUNT); i < k && i < 16; i++) { char b[40]; snprintf(b, sizeof b, " %u->%u", vm_read32(PH_QUEUE + i * 8), vm_read32(PH_QUEUE + 4 + i * 8)); s += b; }
    if (s != q0) { printf("[level] t=%.1f f=%u phase queue:%s\n", t, frame, s.empty() ? " empty" : s.c_str()); q0 = s; }
    s = gstr(TP_LEVEL) + ":" + gstr(TP_POINT);
    if (s != tp0) { printf("[level] t=%.1f f=%u pending teleport: %s\n", t, frame, s == ":" ? "none" : s.c_str()); tp0 = s; }
    { char b[200]; snprintf(b, sizeof b, "\"%s\" on %u state %u, game paused %u/%u", gstr(MOVIE_NAME, 55).c_str(), vm_read32(MOVIE_ON), vm_read32(MOVIE_STATE),
               vm_read8(0x83D1B4), vm_read8(0x83D1B8)); s = b; }
    if (s != mv0) { printf("[level] t=%.1f f=%u movie %s\n", t, frame, s.c_str()); mv0 = s; }
    s = gstr(FLOOR_LEVEL, 36);
    if (s != fl0) { printf("[level] t=%.1f f=%u stands on the floor of \"%s\"\n", t, frame, s.c_str()); fl0 = s; }
    if (h) {
        const float hp = gflt(h + H_HEALTH), y = gflt(h + H_POS + 4); const uint32_t mode = vm_read32(h + H_MODE);
        if (hp != hp0 || mode != mode0 || y - y0 > 1.f || y0 - y > 1.f || t - t_pos > 500.0) {
            printf("[level] t=%.1f f=%u kratos %08X pos %.2f %.2f %.2f health %.2f mode %X floor %08X ground %08X\n", t, frame, h, gflt(h + H_POS), y, gflt(h + H_POS + 8), hp,
                   mode, vm_read32(h + H_FLOOR), vm_read32(h + H_GROUND_MAT));
            hp0 = hp; mode0 = mode; y0 = y; t_pos = t;
        }
    }
    fflush(stdout);
}

} // namespace

/* Top of func_001E6078: once per frame, before a pending teleport is carried out. */
extern "C" void ppu_level_tick(ppu_context* ctx)
{
    static const bool log = switch_on("PS3_LEVEL_LOG", false);
    const bool part = guard_on() && (in_part(false, 65) || in_part(true, 95));
    if (!part && g_hero.load(std::memory_order_relaxed)) {
        g_hero.store(0, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(g_mx); fall_end("the scene is over"); g_fall = Fall();
    }
    if (!part && !log) return;
    const uint32_t h = hero(ctx);
    if (part) { g_hero.store(h, std::memory_order_relaxed); fall_tick(ctx, h); }
    if (log) log_tick(h);
}

/* Top of func_00041AF8 (applies the phase queue); nonzero = leave the queue as it is for this frame. */
extern "C" int ppu_level_hold(ppu_context* ctx)
{
    const uint32_t n = vm_read32(PH_COUNT);
    if (!n) { hold_end("the request is gone"); g_hold.spent = 0; return 0; }
    if (n != 1 || !guard_on()) { hold_end("another request came in"); return 0; }
    const uint32_t id = vm_read32(PH_QUEUE), base = base_find(false);
    uint32_t ph = vm_read32(PH_QUEUE + 4);
    if (!base || vm_read32(base + W_ID) != id || (ph != 70 && ph != 80 && ph != 90)) { hold_end("another request came in"); return 0; }
    if (ph == 70) {
        /* The story never goes back to 70 from here; a restart from a checkpoint asks for 65 first. */
        if (g_hold.on && (g_hold.phase == 80 || g_hold.phase == 90)) {   /* it overwrote the later phase that is still waiting */
            ph = g_hold.phase;
            vm_write32(PH_QUEUE + 4, ph); vm_write32(base + W_PHASE, ph);
            printf("[level] guard: late phase 70 of FuryBAS taken out, phase %u still waits\n", ph); fflush(stdout);
        } else {
            const uint32_t cur = applied_phase(ctx, id);
            if (cur == 80 || cur == 90) {
                hold_end("a late phase 70 came"); g_hold.phase = 0; g_hold.spent = 0;
                vm_write32(base + W_PHASE, cur); vm_write32(PH_COUNT, 0);
                printf("[level] guard: late phase 70 of FuryBAS taken out, phase %u stays\n", cur); fflush(stdout);
                return 0;                                                /* the queue is empty now */
            }
        }
    }
    if (g_hold.phase != ph) { hold_end("a newer phase took its place"); g_hold.phase = ph; g_hold.spent = 0; }
    if (g_hold.spent) return 0;
    const std::string why = hold_reason(ctx, id, ph);
    if (why.empty()) { hold_end("no longer needed"); return 0; }
    if (!g_hold.on) { g_hold.on = true; g_hold.ms = 0; g_hold.last = now_ms(); }
    g_hold.why = why;
    { const double d = step_ms(g_hold.last); if (!vm_read8(GAME_PAUSED)) g_hold.ms += d; }   /* this runs in movies and pauses too */
    if (g_hold.ms > HOLD_MS) { hold_end("time limit"); g_hold.spent = 1; return 0; }
    return 1;
}

/* Top of func_000A8D10 (r3 starts to fall); nonzero = no fall. Only the calls of Kratos' own ground step while he is on the
   ground are looked at: jumps, ledges, scripted falls and every other character go on as they are. */
extern "C" int ppu_fall_hold(ppu_context* ctx)
{
    const uint32_t h = (uint32_t)ctx->gpr[3];
    const uint32_t lr = (uint32_t)ctx->lr;
    if (!h || h != g_hero.load(std::memory_order_relaxed) || (lr != LR_STEP && lr != LR_NARROW)) return 0;
    if (!on_ground(vm_read32(h + H_MODE))) return 0;   /* the step comes here in a jump as well */
    std::lock_guard<std::mutex> lk(g_mx);
    watch_teleport();
    if (!floor_lost()) return 0;
    /* While the floor's level is there he may step off it (held at the edge he could not move): guard 3 catches him. */
    if (!g_fall.put_back && (k_rooms[g_fall.room].stat || wad_here(g_fall.wad) || other_floor(h))) return 0;
    fall_begin();
    /* The caller's frame holds the position he is about to take. The game itself keeps him in place by writing the
       position he had at the start of the frame there (0xB3D3C). In Fury400 he may still walk, to reach Fury450's floor. */
    const uint32_t to = (uint32_t)ctx->gpr[1] + (lr == LR_STEP ? STEP_TARGET : NARROW_TARGET), from = h + H_FRAME_POS;
    if (fabsf(gflt(from) - gflt(h + H_POS)) + fabsf(gflt(from + 4) - gflt(h + H_POS + 4)) + fabsf(gflt(from + 8) - gflt(h + H_POS + 8)) < 5.f) {
        const bool walk = g_fall.room == 0 && !g_fall.put_back;
        for (uint32_t i = 0; i < 4; i++) if (i == 1 || !walk) vm_write32(to + i * 4, vm_read32(from + i * 4));
    }
    if (lr == LR_STEP) vm_write32(h + H_LEFT_GROUND, vm_read32(h + H_LEFT_GROUND) & ~1u);   /* set just before the call (0xB3D9C) */
    return 1;
}
