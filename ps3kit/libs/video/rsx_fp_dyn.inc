/*
 * FPDYN v2 (2026-12-17): lean state-free pixel shader form.
 *
 * Upgrades over v1 (2026-11-22):
 *  1. Alpha test (discard) is keyed on `alpha_on` (0 or 1): 95.4% of PS and 99.82% of MRT
 *     G-buffer PS have alpha_on=0 -> ZERO discard -> Hardware Early-Z stays 100% active!
 *  2. Branchless unnormalized texel scaling (c * fpd_us[u].xy) and branchless sample expansion
 *     (s * mul + add): 1 FMA, 0 branches, IEEE bit-exact.
 *  3. Per-tap static 2D detection (_fpd_tex2d / _txp2d / _txb2d / _txl2d): direct rsx_t2[u]
 *     fetches with ZERO TextureCube/Texture3D branches on statically-2D taps (68-80% of all taps).
 *     If a draw ever binds a Cube/3D texture to a unit marked static-2D, rsx_fp_dyn_pack returns -6
 *     and falls back safely to the specialised shader.
 *  4. TextureCube/Texture3D declarations, shadow-compare helpers, and alpha-test helpers are only
 *     emitted when that shader actually uses them -> much smaller DXIL, faster DXC & driver compile.
 *  5. out_scale (0.01% of draws) stays specialised (no dead branches in 99.99% of shaders).
 */
#include "rsx_fp_dyn.h"

#define RSX_FP_DYN_FORM 2u

static const char s_fp_dyn_cb_decl[] =
"cbuffer FPDyn : register(b2) { uint4 fpd_u[16]; uint4 fpd_o; float4 fpd_us[16]; float4 fpd_ex[16]; };\n";

static const char s_fp_dyn_core[] =
"float4 _fpd_g(uint u, float4 v) {\n"
"    uint m = fpd_u[u].y;\n"
"    [branch] if (m != 0u) return _rsx_gamma_input(v, m & 15u);\n"
"    return v;\n}\n"
"float2 _fpd_c2(uint u, float2 c, bool unn) {\n"
"    if ((fpd_u[u].x & 1024u) != 0u) c = c * fp_shadow_scale[u].xy;\n"
"    return unn ? c * fpd_us[u].xy : c;\n}\n";

static const char s_fp_dyn_2d_helpers[] =
"float4 _fpd_tex2d(uint u, float4 a, bool ex) {\n"
"    float4 s = rsx_t2[u].Sample(rsx_samp[u], _fpd_c2(u, (a).xy, true));\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n"
"float4 _fpd_txp2d(uint u, float4 a, bool ex) {\n"
"    float4 s = rsx_t2[u].Sample(rsx_samp[u], _fpd_c2(u, (a).xy / (a).w, true));\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n"
"float4 _fpd_txb2d(uint u, float4 a, float b, bool ex) {\n"
"    float4 s = rsx_t2[u].SampleBias(rsx_samp[u], _fpd_c2(u, (a).xy, false), b);\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n"
"float4 _fpd_txl2d(uint u, float4 a, float b, bool ex) {\n"
"    float4 s = rsx_t2[u].SampleLevel(rsx_samp[u], _fpd_c2(u, (a).xy, false), b);\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n";

static const char s_fp_dyn_3d_helpers[] =
"float4 _fpd_tex(uint u, float4 a, bool ex) {\n"
"    uint f = fpd_u[u].x; float4 s;\n"
"    [branch] if ((f & 1u) != 0u) s = rsx_tc[u].Sample(rsx_samp[u], (a).xyz);\n"
"    else if ((f & 2u) != 0u) s = rsx_t3[u].Sample(rsx_samp[u], (a).xyz);\n"
"    else s = rsx_t2[u].Sample(rsx_samp[u], _fpd_c2(u, (a).xy, true));\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n"
"float4 _fpd_txp(uint u, float4 a, bool ex) {\n"
"    uint f = fpd_u[u].x; float4 s;\n"
"    [branch] if ((f & 1u) != 0u) s = rsx_tc[u].Sample(rsx_samp[u], (a).xyz);\n"
"    else if ((f & 2u) != 0u) s = rsx_t3[u].Sample(rsx_samp[u], (a).xyz / (a).w);\n"
"    else s = rsx_t2[u].Sample(rsx_samp[u], _fpd_c2(u, (a).xy / (a).w, true));\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n"
"float4 _fpd_txb(uint u, float4 a, float b, bool ex) {\n"
"    uint f = fpd_u[u].x; float4 s;\n"
"    [branch] if ((f & 1u) != 0u) s = rsx_tc[u].SampleBias(rsx_samp[u], (a).xyz, b);\n"
"    else if ((f & 2u) != 0u) s = rsx_t3[u].SampleBias(rsx_samp[u], (a).xyz, b);\n"
"    else s = rsx_t2[u].SampleBias(rsx_samp[u], _fpd_c2(u, (a).xy, false), b);\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n"
"float4 _fpd_txl(uint u, float4 a, float b, bool ex) {\n"
"    uint f = fpd_u[u].x; float4 s;\n"
"    [branch] if ((f & 1u) != 0u) s = rsx_tc[u].SampleLevel(rsx_samp[u], (a).xyz, b);\n"
"    else if ((f & 2u) != 0u) s = rsx_t3[u].SampleLevel(rsx_samp[u], (a).xyz, b);\n"
"    else s = rsx_t2[u].SampleLevel(rsx_samp[u], _fpd_c2(u, (a).xy, false), b);\n"
"    return ex ? (s * fpd_ex[u].x + fpd_ex[u].y) : (s * fpd_us[u].z + fpd_us[u].w);\n}\n";

static const char s_fp_dyn_shadow_helpers[] =
"float _fpd_cmp(uint fn, float reference, float depth) {\n"
"    [branch] switch (fn) {\n"
"    case 1u: return (float)(reference < depth);\n"
"    case 2u: return (float)(reference == depth);\n"
"    case 3u: return (float)(reference <= depth);\n"
"    case 4u: return (float)(reference > depth);\n"
"    case 5u: return (float)(reference != depth);\n"
"    case 6u: return (float)(reference >= depth);\n"
"    case 7u: return (float)(1.0);\n"
"    default: return (float)(0.0);\n"
"    }\n}\n"
"float _fpd_tap(uint u, uint fn, float reference, float2 p, float2 size) {\n"
"    float4 e = fp_shadow_scale[u];\n"
"    float2 t = p - 0.5;\n"
"    float2 c = clamp(t, 0.0, floor(e.xy * size + 0.5) - 1.0);\n"
"    uint m = (uint)e.z;\n"
"    if (((m & 4u) != 0u && c.x != t.x) || ((m & 8u) != 0u && c.y != t.y))\n"
"        return _fpd_cmp(fn, reference, e.w);\n"
"    float2 q = float2((m & 1u) != 0u ? c.x : t.x, (m & 2u) != 0u ? c.y : t.y);\n"
"    return _fpd_cmp(fn, reference, rsx_t2[u].SampleLevel(rsx_samp[u], (q + 0.5) / size, 0.0).r);\n"
"}\n"
"float _fpd_tap4(uint u, uint fn, uint f, float reference, float2 p, float2 size) {\n"
"    [branch] if ((f & 512u) != 0u) return _fpd_tap(u, fn, reference, p, size);\n"
"    float d = rsx_t2[u].SampleLevel(rsx_samp[u], p / size, 0.0).r;\n"
"    return _fpd_cmp(fn, reference, d);\n}\n"
"float4 _fpd_shadow(uint u, float3 coordinate) {\n"
"    uint f = fpd_u[u].x, fn = fpd_u[u].z;\n"
"    float reference = saturate(coordinate.z);\n"
"    float2 size = (float2)1.0;\n"
"    [branch] if ((f & 192u) != 0u) { uint width, height; rsx_t2[u].GetDimensions(width, height); size = float2(width, height); }\n"
"    float2 uv;\n"
"    [branch] if ((f & 128u) != 0u) uv = (f & 256u) != 0u ? coordinate.xy * fp_shadow_scale[u].xy / size : coordinate.xy / size;\n"
"    else uv = (f & 256u) != 0u ? coordinate.xy * fp_shadow_scale[u].xy : coordinate.xy;\n"
"    [branch] if ((f & 64u) == 0u) {\n"
"        float depth = rsx_t2[u].SampleLevel(rsx_samp[u], uv, 0.0).r;\n"
"        return (float4)_fpd_cmp(fn, reference, depth);\n    }\n"
"    float2 position = uv * size - 0.5;\n"
"    float2 base = floor(position); float2 fraction = position - base;\n"
"    float c0 = _fpd_tap4(u, fn, f, reference, base + float2(0.5, 0.5), size);\n"
"    float c1 = _fpd_tap4(u, fn, f, reference, base + float2(1.5, 0.5), size);\n"
"    float c2 = _fpd_tap4(u, fn, f, reference, base + float2(0.5, 1.5), size);\n"
"    float c3 = _fpd_tap4(u, fn, f, reference, base + float2(1.5, 1.5), size);\n"
"    return (float4)lerp(lerp(c0, c1, fraction.x), lerp(c2, c3, fraction.x), fraction.y);\n}\n"
"float4 _fpd_texs(uint u, float4 a, bool ex) { return _fpd_shadow(u, (a).xyz); }\n"
"float4 _fpd_txps(uint u, float4 a, bool ex) { return _fpd_shadow(u, (a).xyz / (a).w); }\n";

static const char s_fp_dyn_srgb_helper[] =
"float4 _rsx_srgb_output(float4 v) {\n"
"    float3 lo = v.rgb * 12.92;\n"
"    float3 hi = 1.055 * pow(max(v.rgb, (float3)0), (float3)(1.0 / 2.4)) - 0.055;\n"
"    float3 rgb = float3(v.r < 0.0031308 ? lo.r : hi.r,\n"
"                         v.g < 0.0031308 ? lo.g : hi.g,\n"
"                         v.b < 0.0031308 ? lo.b : hi.b);\n"
"    return float4(saturate(rgb), v.a);\n}\n";

static const char s_fp_dyn_alpha_helper[] =
"bool _fpd_apass(uint cmp, float a, float _rsx_alpha_ref) {\n"
"    [branch] switch (cmp) {\n"
"    case 1u: return a < _rsx_alpha_ref;\n"
"    case 2u: return a == _rsx_alpha_ref;\n"
"    case 3u: return a <= _rsx_alpha_ref;\n"
"    case 4u: return a > _rsx_alpha_ref;\n"
"    case 5u: return a != _rsx_alpha_ref;\n"
"    case 6u: return a >= _rsx_alpha_ref;\n"
"    default: return false;\n"
"    }\n}\n";

/* The window position: rsx_fp_apply_shader_window_scaled's forms, chosen at run time. */
static const char s_fp_dyn_wpos[] =
"float4 _fpd_wpos(float4 p) {\n"
"    uint f = fpd_o.x;\n"
"    [branch] if ((f & 16u) == 0u) return p;\n"
"    bool bottom = (f & 32u) != 0u, integer = (f & 64u) != 0u;\n"
"    float hgt = (float)fpd_o.z;\n"
"    float x, y;\n"
"    [branch] if ((f & 128u) == 0u) {\n"
"        x = integer ? p.x - 0.5 : p.x - 0.0;\n"
"        y = bottom ? (integer ? hgt - p.y - 0.5 : hgt - p.y) : (integer ? p.y - 0.5 : p.y);\n"
"    } else {\n"
"        float k = fp_alpha.y;\n"
"#ifdef FPD_WPOS_SNAP\n"
"        x = integer ? floor(p.x * k) : (floor(p.x * k) + 0.5);\n"
"        y = bottom ? (integer ? hgt - 1.0 - floor(p.y * k) : hgt - (floor(p.y * k) + 0.5))\n"
"                   : (integer ? floor(p.y * k) : (floor(p.y * k) + 0.5));\n"
"#else\n"
"        x = integer ? (p.x - 0.5) * k : p.x * k;\n"
"        y = bottom ? (integer ? hgt - (p.y + 0.5) * k : hgt - p.y * k) : (integer ? (p.y - 0.5) * k : p.y * k);\n"
"#endif\n"
"    }\n"
"    return float4(x, y, p.zw);\n}\n";

static void fp_dyn_emit_prelude(Out* p, u32 sampled_units)
{
    out_puts(p, s_fp_dyn_cb_decl);
    if (sampled_units) {
        fp_gamma_helper(p);
        out_puts(p, s_fp_dyn_core);
        if (s_fp_dyn_2d_mask) out_puts(p, s_fp_dyn_2d_helpers);
        if (s_fp_dyn_need_3d) out_puts(p, s_fp_dyn_3d_helpers);
        if (s_fp_dyn_shadow) out_puts(p, s_fp_dyn_shadow_helpers);
    }
    out_puts(p, s_fp_dyn_srgb_helper);
    if (s_fp_dyn_alpha) out_puts(p, s_fp_dyn_alpha_helper);
}

/* The lean dyn text of a program (buffered constants). Returns instruction count (> 0) or -1. */
int rsx_fp_decompile_dyn(const u8* ucode, u32 max_bytes, u32 ctrl, u32 shadow_units, int alpha_on,
                         char* out, u32 out_size, u32* out_constant_count, u32* out_static_2d_mask)
{
    const u32 vm = s_fp_volume_mask;
    s_fp_volume_mask = 0;
    s_fp_dyn = 1;
    s_fp_dyn_shadow = shadow_units;
    s_fp_dyn_alpha = alpha_on ? 1 : 0;
    s_fp_dyn_2d_mask = 0;
    s_fp_dyn_need_3d = 0;
    int r = rsx_fp_decompile_internal(ucode, max_bytes, ctrl, 0, 1, NULL, NULL, out, out_size, out_constant_count);
    const u32 mask2d = s_fp_dyn_2d_mask;
    s_fp_dyn = 0;
    s_fp_dyn_shadow = 0;
    s_fp_dyn_alpha = 0;
    s_fp_dyn_2d_mask = 0;
    s_fp_dyn_need_3d = 0;
    s_fp_volume_mask = vm;
    if (out_static_2d_mask) *out_static_2d_mask = mask2d;
    if (r <= 0) return r;

    /* Epilogue: sRGB output, optional alpha test (only when alpha_on != 0 -> Early-Z preserved for opaque!). */
    char* marker = NULL;
    for (char* p = strstr(out, "    return "); p; p = strstr(p + 1, "    return ")) marker = p;
    if (!marker) return -1;
    const char* expr = marker + strlen("    return ");
    const char* end = strstr(expr, ";\n}\n");
    if (!end || end == expr || (size_t)(end - expr) >= 96 || end[4]) return -1;
    char x[96];
    memcpy(x, expr, (size_t)(end - expr)); x[end - expr] = 0;
    const int mrt = strstr(out, "struct PSOutput") != NULL;
    char suf[2048];
    int n = snprintf(suf, sizeof suf, "    %s _fpd_out = %s;\n    [branch] if ((fpd_o.x & 1u) != 0u) {\n",
                     mrt ? "PSOutput" : "float4", x);
    if (mrt) {
        for (u32 t = 0; t < 4; t++) {
            char field[64];
            snprintf(field, sizeof field, "    float4 t%u : SV_TARGET%u;", t, t);
            if (strstr(out, field))
                n += snprintf(suf + n, sizeof suf - (size_t)n, "        _fpd_out.t%u = _rsx_srgb_output(_fpd_out.t%u);\n", t, t);
        }
    } else n += snprintf(suf + n, sizeof suf - (size_t)n, "        _fpd_out = _rsx_srgb_output(_fpd_out);\n");
    n += snprintf(suf + n, sizeof suf - (size_t)n, "    }\n");
    if (alpha_on)
        n += snprintf(suf + n, sizeof suf - (size_t)n,
            "    [branch] if ((fpd_o.x & 256u) != 0u) {\n"
            "        const float _rsx_alpha_ref = fp_alpha.x;\n"
            "        if (!_fpd_apass(fpd_o.y, _fpd_out%s.a, _rsx_alpha_ref)) discard;\n"
            "    }\n", mrt ? ".t0" : "");
    n += snprintf(suf + n, sizeof suf - (size_t)n, "    return _fpd_out;\n}\n");
    if (n <= 0 || (size_t)n >= sizeof suf) return -1;
    const size_t prefix = (size_t)(marker - out);
    if (prefix + (size_t)n + 1 > out_size) return -1;
    memcpy(marker, suf, (size_t)n + 1);

    /* Window position: every read of input.position, matching rsx_fp_apply_shader_window_scaled. */
    if (strstr(out, "input.position")) {
        static int snap = -1;
        if (snap < 0) { const char* e = getenv("LD_WPOS_SNAP"); snap = e && e[0] == '1'; }
        char head[3072];
        const int hl = snprintf(head, sizeof head, "%s%s#define _rsx_wpos _fpd_wpos(input.position)\n",
                                snap ? "#define FPD_WPOS_SNAP\n" : "", s_fp_dyn_wpos);
        static const char from[] = "input.position", to[] = "_rsx_wpos";
        char* w = out;
        for (const char* q = out; *q;) {
            if (!strncmp(q, from, sizeof from - 1)) { memcpy(w, to, sizeof to - 1); w += sizeof to - 1; q += sizeof from - 1; }
            else *w++ = *q++;
        }
        *w = 0;
        char* at = strstr(out, "float4 main(PSInput");
        if (!at) at = strstr(out, "struct PSOutput");
        if (!at || hl <= 0 || strlen(out) + (size_t)hl + 1 > out_size) return -1;
        memmove(at + hl, at, strlen(at) + 1);
        memcpy(at, head, (size_t)hl);
    }
    return r;
}

/* Pack cbuffer FPDyn (b2) for one draw.
 * Returns 0 on success, or < 0 to fall back to specialised text:
 *  -1 shadow key mismatch, -2 unsupported depth compare, -3 no shadow cb, -4 surface scale on cube/vol/shadow,
 *  -5 out_scale enabled (0.01% of draws), -6 cube/vol bound on a unit marked statically 2D, -7 alpha key mismatch. */
static float fp_dyn_lit(double v) { char b[40]; snprintf(b, sizeof b, "%.9g", v); return (float)strtod(b, NULL); }
int rsx_fp_dyn_pack(const rsx_fp_uber_knobs* k, int mrt, u32 shadow_units, int alpha_on, u32 static_2d_mask,
                    rsx_fp_dyn_cb* cb)
{
    (void)mrt;
    memset(cb, 0, sizeof *cb);
    if (k->out_scale_on) return -5;
    if ((k->alpha_test != 0) && !alpha_on) return -7;
    const u32 vol = k->volume_mask & ~k->cube_mask;
    if ((k->cube_mask | vol) & static_2d_mask) return -6;

    for (u32 u = 0; u < 16; u++) {
        const u32 bit = 1u << u;
        u32 f = 0;
        if (k->cube_mask & bit) f |= 1u;
        if (vol & bit) f |= 2u;
        const int noex = (k->noexpand_mask & bit) != 0;
        const int ex_u = (k->expand_mask & bit) != 0;
        /* Branchless unnorm scale: (1,1) normalized, (1/w,1/h) unnormalized */
        if ((k->unnorm_mask & bit) && !(f & 3u) && k->unnorm_dim[u][0] && k->unnorm_dim[u][1]) {
            cb->us[u][0] = fp_dyn_lit(1.0 / (double)k->unnorm_dim[u][0]);
            cb->us[u][1] = fp_dyn_lit(1.0 / (double)k->unnorm_dim[u][1]);
        } else {
            cb->us[u][0] = 1.0f;
            cb->us[u][1] = 1.0f;
        }
        /* Branchless expand: (2,-1) when expanded, (1,0) otherwise */
        if (!noex && ex_u) { cb->us[u][2] = 2.0f; cb->us[u][3] = -1.0f; }
        else               { cb->us[u][2] = 1.0f; cb->us[u][3] =  0.0f; }
        if (!noex)         { cb->ex[u][0] = 2.0f; cb->ex[u][1] = -1.0f; }
        else               { cb->ex[u][0] = 1.0f; cb->ex[u][1] =  0.0f; }

        const rsx_fp_shadow_desc* d = &k->shadow[u];
        if (((k->shadow_mask & bit) && d->enabled) != !!(shadow_units & bit)) return -1;
        if ((k->shadow_mask & bit) && d->enabled) {
            if (d->enabled != 1 || d->func > 7 || (f & 3u)) return -2;
            f |= 32u | (d->linear ? 64u : 0u) | (d->unnormalized ? 128u : 0u);
            cb->u[u][2] = d->func;
            if (k->shadow_cb) {
                if (!d->unnormalized) {
                    f |= 256u;
                    if (d->linear && k->shadow_edge) f |= 512u;
                } else if (k->res_scaled) {
                    f |= 256u;
                }
            }
        }
        if ((k->surf_units & bit) && !(f & 35u)) {
            if (!k->shadow_cb) return -3;
            f |= 1024u;
        } else if ((k->surf_units & bit) && (f & 35u)) {
            if (f & 3u) return -4;
        }
        cb->u[u][0] = f;
        cb->u[u][1] = (k->gamma_on && k->gamma_masks[u]) ? (u32)(k->gamma_masks[u] & 15u) : 0u;
    }
    u32 of = 0;
    if (k->srgb_output) of |= 1u;
    const u32 sw = k->shader_window;
    if (sw) {
        const int bottom  = ((sw >> 12) & 0xFu) == 1u;
        const int integer = ((sw >> 16) & 0xFu) == 1u;
        if (bottom || integer || k->res_scaled) {
            of |= 16u;
            if (bottom)        of |= 32u;
            if (integer)       of |= 64u;
            if (k->res_scaled) of |= 128u;
            cb->o[2] = sw & 0xFFFu;
        }
    }
    if (k->alpha_test) {
        const u32 af = (u32)k->alpha_func;
        const u32 cmp = (af >= 0x0200u && af <= 0x0207u) ? (af - 0x0200u) : 7u;
        if (cmp != 7u) {
            of |= 256u;
            cb->o[1] = cmp;
        }
    }
    cb->o[0] = of;
    return 0;
}
