/*
 * ps3recomp - built-in shaders of rsx_live_draw.c that the Vulkan start-up test
 * also compiles. The DirectX 12 text is as before; the lines under __spirv__
 * only name the storage image formats for SPIR-V.
 */
#ifndef PS3RECOMP_RSX_VK_BUILTIN_HLSL_H
#define PS3RECOMP_RSX_VK_BUILTIN_HLSL_H

#define LD_VK_FMT(f) "#ifdef __spirv__\n[[vk::image_format(\"" f "\")]]\n#endif\n"

/* The full-screen copy (ld_pp_copy): entries vs and ps. */
#define LD_HLSL_PP_COPY \
    "Texture2D src : register(t0);\n" \
    "SamplerState point_clamp : register(s0);\n" \
    "SamplerState linear_clamp : register(s1);\n" \
    "cbuffer PP : register(b0) { float4 pp_uv; float4 pp_opt; };\n" \
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n" \
    "V vs(uint id : SV_VertexID) {\n" \
    "    V o; float2 t = float2((id << 1) & 2, id & 2);\n" \
    "    o.p = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n" \
    "    o.uv = pp_uv.xy + t * pp_uv.zw;\n" \
    "    return o;\n" \
    "}\n" \
    "float4 ps(V i) : SV_Target {\n" \
    "    float4 c;\n" \
    "    if (pp_opt.x > 1.5) {\n" \
    "        float2 q = float2(ddx(i.uv.x), ddy(i.uv.y)) * 0.25;\n" \
    "        c = 0.25 * (src.SampleLevel(linear_clamp, i.uv + float2(-q.x, -q.y), 0.0) +\n" \
    "                    src.SampleLevel(linear_clamp, i.uv + float2( q.x, -q.y), 0.0) +\n" \
    "                    src.SampleLevel(linear_clamp, i.uv + float2(-q.x,  q.y), 0.0) +\n" \
    "                    src.SampleLevel(linear_clamp, i.uv + float2( q.x,  q.y), 0.0));\n" \
    "    } else if (pp_opt.x > 0.5) c = src.SampleLevel(linear_clamp, i.uv, 0.0);\n" \
    "    else c = src.SampleLevel(point_clamp, i.uv, 0.0);\n" \
    "    if (pp_opt.y > 0.5) c.a = 1.0;\n" \
    "    return c;\n" \
    "}\n"

/* LD_ZETA_KEEP's pass. */
#define LD_HLSL_ZETA_KEEP_VS \
    "float4 main(uint id : SV_VertexID) : SV_Position {\n" \
    "    float2 p = float2((id << 1) & 2, id & 2);\n" \
    "    return float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n" \
    "}\n"
#define LD_HLSL_ZETA_KEEP_PS \
    "Texture2D<float> old_depth : register(t0);\n" \
    "float main(float4 position : SV_Position) : SV_Depth {\n" \
    "    return old_depth.Load(int3(position.xy, 0));\n" \
    "}\n"

/* Compute: the depth snapshot, the depth packed as colour bytes, bytes as two halves. */
#define LD_HLSL_DEPTH_SNAPSHOT \
    "Texture2D<float> depth_source : register(t0);\n" \
    LD_VK_FMT("r32f") \
    "RWTexture2D<float> depth_destination : register(u0);\n" \
    "[numthreads(8, 8, 1)]\n" \
    "void main(uint3 id : SV_DispatchThreadID) {\n" \
    "    uint width, height;\n" \
    "    depth_destination.GetDimensions(width, height);\n" \
    "    if (id.x < width && id.y < height)\n" \
    "        depth_destination[id.xy] = " \
    "depth_source.Load(int3(id.xy, 0));\n" \
    "}\n"
#define LD_HLSL_DEPTH_PACK \
    "Texture2D<float> depth_source : register(t0);\n" \
    LD_VK_FMT("rgba8") \
    "RWTexture2D<unorm float4> packed : register(u0);\n" \
    "cbuffer remap_cb : register(b0) { uint remap; };\n" \
    "uint pick(uint4 s, uint comp) {\n" \
    "    uint op = (remap >> (8 + comp * 2)) & 3, sel = (remap >> (comp * 2)) & 3;\n" \
    "    return op == 0 ? 0 : (op == 1 ? 255 : s[sel]);\n" \
    "}\n" \
    "[numthreads(8, 8, 1)]\n" \
    "void main(uint3 id : SV_DispatchThreadID) {\n" \
    "    uint w, h;\n" \
    "    packed.GetDimensions(w, h);\n" \
    "    if (id.x >= w || id.y >= h) return;\n" \
    "    uint d = (uint)round(saturate(depth_source.Load(int3(id.xy, 0))) * 16777215.0);\n" \
    "    uint4 s = uint4(d >> 16, (d >> 8) & 255, d & 255, 0);\n" \
    "    packed[id.xy] = float4(pick(s, 1), pick(s, 2), pick(s, 3), pick(s, 0)) / 255.0;\n" \
    "}\n"
#define LD_HLSL_HALF2 \
    "Texture2D<float4> bytes_source : register(t0);\n" \
    LD_VK_FMT("rg16f") \
    "RWTexture2D<float2> halves : register(u0);\n" \
    "cbuffer unused_cb : register(b0) { uint unused; };\n" \
    "[numthreads(8, 8, 1)]\n" \
    "void main(uint3 id : SV_DispatchThreadID) {\n" \
    "    uint w, h;\n" \
    "    halves.GetDimensions(w, h);\n" \
    "    if (id.x >= w || id.y >= h) return;\n" \
    "    uint4 b = (uint4)round(saturate(bytes_source.Load(int3(id.xy, 0))) * 255.0);\n" \
    "    halves[id.xy] = float2(f16tof32(b.r | (b.g << 8)), f16tof32(b.b | (b.a << 8)));\n" \
    "}\n"

#endif /* PS3RECOMP_RSX_VK_BUILTIN_HLSL_H */
