// RicochetFix - GPU upscaling shaders (Direct3D 11, shader model 4.0).
//
// Embedded into the DLL by tools/embed_shaders.py (src/shaders_gen.h) and
// compiled at startup by the HLSL compiler built into Windows 10/11
// (d3dcompiler_47.dll), so players need nothing installed.
//
// Every pass draws a full-viewport triangle. The viewport is the rectangle
// the result goes to; Origin is its top-left corner in render-target pixels.
//
// Filters for the 800x600 game frame:
//   PS_CatmullRom   "smooth"  Catmull-Rom bicubic (9 bilinear taps)
//   PS_SharpBilinear "sharp"  integer-prescaled nearest + bilinear blend
//   PS_Nearest      "integer" plain nearest neighbour
//   PS_Easu+PS_Rcas "fsr"     AMD FidelityFX Super Resolution 1.0:
//                             edge-adaptive upscale, then contrast-adaptive
//                             sharpening. Compact implementation of the
//                             published algorithm; FSR 1.0 is
//                             Copyright (c) 2021 Advanced Micro Devices, Inc.,
//                             MIT licence (see LICENSE-THIRD-PARTY.md).
//   PS_Bilinear     ambient border bars and the final fit to the screen

Texture2D    Src     : register(t0);
SamplerState Linear  : register(s0);   // bilinear, clamp
SamplerState Point   : register(s1);   // nearest, clamp

cbuffer Params : register(b0)
{
    float4 SrcSize;   // width, height, 1/width, 1/height of the input
    float4 DstSize;   // width, height, 1/width, 1/height of the viewport
    float4 Origin;    // viewport x, y; z = RCAS sharpness (linear); w unused
};

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_Main(uint id : SV_VertexID)
{
    // one triangle that covers the viewport
    VSOut o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.uv = t;
    o.pos = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 PS_Bilinear(VSOut i) : SV_Target
{
    return float4(Src.Sample(Linear, i.uv).rgb, 1.0);
}

float4 PS_Nearest(VSOut i) : SV_Target
{
    return float4(Src.Sample(Point, i.uv).rgb, 1.0);
}

// Sharp-bilinear (anti-aliased nearest): each game pixel becomes a solid
// block, and only the one-screen-pixel seam between blocks is blended. As
// crisp as nearest neighbour, without its uneven pixel widths at
// non-integer scales such as 1.8x on a 1080p screen. (The usual variant
// rounds the scale down, which at 1.8x would make it plain bilinear.)
float4 PS_SharpBilinear(VSOut i) : SV_Target
{
    float2 texel = i.uv * SrcSize.xy;
    float2 scale = max(DstSize.xy * SrcSize.zw, 1.0);
    float2 base = floor(texel);
    float2 d = frac(texel) - 0.5;
    float2 range = 0.5 - 0.5 / scale;
    float2 f = (d - clamp(d, -range, range)) * scale + 0.5;
    return float4(Src.Sample(Linear, (base + f) * SrcSize.zw).rgb, 1.0);
}

// Catmull-Rom bicubic using 9 bilinear taps instead of 16 point taps.
float4 PS_CatmullRom(VSOut i) : SV_Target
{
    float2 p = i.uv * SrcSize.xy;
    float2 t1 = floor(p - 0.5) + 0.5;
    float2 f = p - t1;

    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;

    float2 t0 = (t1 - 1.0) * SrcSize.zw;
    float2 t3 = (t1 + 2.0) * SrcSize.zw;
    float2 t12 = (t1 + w2 / w12) * SrcSize.zw;

    float3 c = 0;
    c += Src.Sample(Linear, float2(t0.x,  t0.y)).rgb  * (w0.x  * w0.y);
    c += Src.Sample(Linear, float2(t12.x, t0.y)).rgb  * (w12.x * w0.y);
    c += Src.Sample(Linear, float2(t3.x,  t0.y)).rgb  * (w3.x  * w0.y);
    c += Src.Sample(Linear, float2(t0.x,  t12.y)).rgb * (w0.x  * w12.y);
    c += Src.Sample(Linear, float2(t12.x, t12.y)).rgb * (w12.x * w12.y);
    c += Src.Sample(Linear, float2(t3.x,  t12.y)).rgb * (w3.x  * w12.y);
    c += Src.Sample(Linear, float2(t0.x,  t3.y)).rgb  * (w0.x  * w3.y);
    c += Src.Sample(Linear, float2(t12.x, t3.y)).rgb  * (w12.x * w3.y);
    c += Src.Sample(Linear, float2(t3.x,  t3.y)).rgb  * (w3.x  * w3.y);
    return float4(saturate(c), 1.0);
}

// ---- FSR 1.0 EASU (edge adaptive spatial upsampling) ----------------------

float3 Tap(int2 p)
{
    p = clamp(p, int2(0, 0), int2(SrcSize.xy) - 1);
    return Src.Load(int3(p, 0)).rgb;
}

float Luma(float3 c)
{
    return c.b * 0.5 + (c.r * 0.5 + c.g);
}

// Accumulate the direction and length of the local edge from one of the four
// bilinear quadrants around the output pixel.
void EasuSet(inout float2 dir, inout float len, float w,
             float lA, float lB, float lC, float lD, float lE)
{
    // horizontal: B C D across the centre, vertical: A C E
    float dc = lD - lC, cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = 1.0 / max(lenX, 1.0 / 32768.0);
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    len += lenX * lenX * w;

    float ec = lE - lC, ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = 1.0 / max(lenY, 1.0 / 32768.0);
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    len += lenY * lenY * w;
}

// One tap of the edge-aligned, approximated Lanczos-2 kernel.
void EasuTap(inout float3 aC, inout float aW, float2 off, float2 dir, float2 len2,
             float lob, float clp, float3 c)
{
    float2 v;
    v.x = off.x * dir.x + off.y * dir.y;     // rotate into the edge direction
    v.y = off.x * -dir.y + off.y * dir.x;
    v *= len2;                               // anisotropic stretch
    float d2 = min(v.x * v.x + v.y * v.y, clp);
    float wB = 0.4 * d2 - 1.0;               // base window
    float wA = lob * d2 - 1.0;               // lobe
    wB *= wB;
    wA *= wA;
    wB = 1.5625 * wB - 0.5625;
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

float4 PS_Easu(VSOut i) : SV_Target
{
    // output pixel -> input position (pixel centres)
    float2 pp = (i.pos.xy - Origin.xy) * (SrcSize.xy * DstSize.zw) - 0.5;
    float2 fp = floor(pp);
    pp -= fp;
    int2 q = int2(fp);

    //    b c
    //  e f g h
    //  i j k l
    //    n o
    float3 b = Tap(q + int2( 0, -1)), c = Tap(q + int2( 1, -1));
    float3 e = Tap(q + int2(-1,  0)), f = Tap(q + int2( 0,  0));
    float3 g = Tap(q + int2( 1,  0)), h = Tap(q + int2( 2,  0));
    float3 ii = Tap(q + int2(-1, 1)), j = Tap(q + int2( 0,  1));
    float3 k = Tap(q + int2( 1,  1)), l = Tap(q + int2( 2,  1));
    float3 n = Tap(q + int2( 0,  2)), o = Tap(q + int2( 1,  2));

    float bL = Luma(b), cL = Luma(c), eL = Luma(e), fL = Luma(f), gL = Luma(g), hL = Luma(h);
    float iL = Luma(ii), jL = Luma(j), kL = Luma(k), lL = Luma(l), nL = Luma(n), oL = Luma(o);

    float2 dir = 0;
    float len = 0;
    EasuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    EasuSet(dir, len, pp.x * (1.0 - pp.y),         cL, fL, gL, hL, kL);
    EasuSet(dir, len, (1.0 - pp.x) * pp.y,         fL, iL, jL, kL, nL);
    EasuSet(dir, len, pp.x * pp.y,                 gL, jL, kL, lL, oL);

    // normalise the direction, falling back to "no direction" in flat areas
    float dirR = dir.x * dir.x + dir.y * dir.y;
    bool zro = dirR < 1.0 / 32768.0;
    dirR = zro ? 1.0 : rsqrt(dirR);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;

    // edge length -> how much to stretch the kernel along the edge
    len = len * 0.5;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;

    float3 aC = 0;
    float aW = 0;
    EasuTap(aC, aW, float2( 0, -1) - pp, dir, len2, lob, clp, b);
    EasuTap(aC, aW, float2( 1, -1) - pp, dir, len2, lob, clp, c);
    EasuTap(aC, aW, float2(-1,  1) - pp, dir, len2, lob, clp, ii);
    EasuTap(aC, aW, float2( 0,  1) - pp, dir, len2, lob, clp, j);
    EasuTap(aC, aW, float2( 0,  0) - pp, dir, len2, lob, clp, f);
    EasuTap(aC, aW, float2(-1,  0) - pp, dir, len2, lob, clp, e);
    EasuTap(aC, aW, float2( 1,  1) - pp, dir, len2, lob, clp, k);
    EasuTap(aC, aW, float2( 2,  1) - pp, dir, len2, lob, clp, l);
    EasuTap(aC, aW, float2( 2,  0) - pp, dir, len2, lob, clp, h);
    EasuTap(aC, aW, float2( 1,  0) - pp, dir, len2, lob, clp, g);
    EasuTap(aC, aW, float2( 1,  2) - pp, dir, len2, lob, clp, o);
    EasuTap(aC, aW, float2( 0,  2) - pp, dir, len2, lob, clp, n);

    // de-ring: clamp to the range of the 4 nearest input pixels
    float3 mn = min(min(f, g), min(j, k));
    float3 mx = max(max(f, g), max(j, k));
    return float4(clamp(aC / aW, mn, mx), 1.0);
}

// ---- FSR 1.0 RCAS (robust contrast adaptive sharpening) -------------------

float3 TapOut(int2 p)
{
    p = clamp(p, int2(0, 0), int2(DstSize.xy) - 1);
    return Src.Load(int3(p, 0)).rgb;
}

float4 PS_Rcas(VSOut i) : SV_Target
{
    int2 p = int2(i.pos.xy - Origin.xy);
    //    b
    //  d e f
    //    h
    float3 b = TapOut(p + int2(0, -1));
    float3 d = TapOut(p + int2(-1, 0));
    float3 e = TapOut(p);
    float3 f = TapOut(p + int2(1, 0));
    float3 h = TapOut(p + int2(0, 1));

    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));

    // the most negative lobe that keeps the result inside [0, 1]
    float3 hitMin = min(mn4, e) / (4.0 * mx4 + 1.0 / 32768.0);
    float3 hitMax = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0 - 1.0 / 32768.0);
    float3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0));
    lobe *= Origin.z;

    float3 c = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    return float4(saturate(c), 1.0);
}
