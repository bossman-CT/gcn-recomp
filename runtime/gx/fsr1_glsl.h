// The two passes of AMD FidelityFX Super Resolution 1 (FSR 1), as GLSL for the present:
// EASU (edge-adaptive spatial upsampling) scales the picture to the output size, and RCAS
// (robust contrast-adaptive sharpening) then sharpens it at that size. render_gl.cpp runs
// them (render_set_upscaler); see docs/graphics.md, "Upscaling".
//
// This is our own implementation of the method AMD published with FSR 1, for GLSL 3.30 and
// GLSL ES 3.00: texelFetch in place of gathers, full precision, no packed math. The method,
// its constants and its names (EASU, RCAS) are AMD's. AMD released FSR 1 under the MIT
// license; its notice is in THIRD_PARTY.md at the top of this repository.
//
// FidelityFX Super Resolution 1, Copyright (c) 2021 Advanced Micro Devices, Inc. MIT license.
#pragma once

namespace gx {

// EASU. One output pixel from the 12 input texels nearest its position:
//
//         b c
//       e f g h        f is the texel at or above-left of the position,
//       i j k l        and f g j k are its four nearest.
//         n o
//
// The four nearest each give a local edge direction and strength from their plus-shaped
// neighbourhoods, blended bilinearly by the position. A Lanczos-2 kernel, approximated
// without trigonometry, is turned to that direction and stretched along the edge as the edge
// gets stronger. The result is clamped to the four nearest texels' range, so it never rings.
static const char* kFsrEasuFS = R"(
uniform sampler2D u_src;
uniform vec4 u_map;     // input texel position of the output viewport's corner (xy); input texels per output pixel (zw)
uniform vec2 u_origin;  // the output viewport's corner in the framebuffer
uniform ivec4 u_bounds; // the input rect's first and last texel (x0, y0, x1, y1)
out vec4 o;

vec3 texel(ivec2 p) { return texelFetch(u_src, clamp(p, u_bounds.xy, u_bounds.zw), 0).rgb; }
// Luma, times two: as cheap as it can be and still follow green the most.
float luma2(vec3 c) { return c.g + 0.5 * (c.r + c.b); }

// One of the four nearest texels' contribution to the direction and the edge strength: its
// gradient across the plus `up lf md rt dn`, and in each axis how far the larger step to a
// neighbour is from being the whole gradient (a reversal, a thin line, gives 0).
void edge(float up, float lf, float md, float rt, float dn, float w, inout vec2 dir, inout float len) {
    float gx = rt - lf, gy = dn - up;
    float sx = max(abs(rt - md), abs(md - lf));
    float sy = max(abs(dn - md), abs(md - up));
    float ex = clamp(abs(gx) / max(sx, 1.0 / 32768.0), 0.0, 1.0);
    float ey = clamp(abs(gy) / max(sy, 1.0 / 32768.0), 0.0, 1.0);
    dir += vec2(gx, gy) * w;
    len += (ex * ex + ey * ey) * w;
}

// A texel `off` (in input texels) from the position, weighted by the turned and stretched
// kernel. The base is (25/16 (2/5 x^2 - 1)^2 - 9/16) and the window (lobe x^2 - 1)^2, both in
// x^2 only, cut at `clip` so the far taps of a corner stay inside the window.
void take(vec2 off, vec3 c, vec2 dir, vec2 aniso, float lobe, float clip, inout vec3 sum, inout float wsum) {
    vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * aniso;
    float d2 = min(dot(v, v), clip);
    float base = 0.4 * d2 - 1.0;
    float win = lobe * d2 - 1.0;
    float w = (25.0 / 16.0 * base * base - 9.0 / 16.0) * (win * win);
    sum += c * w;
    wsum += w;
}

void main() {
    vec2 pos = (gl_FragCoord.xy - u_origin) * u_map.zw + u_map.xy - 0.5;
    vec2 cell = floor(pos);
    vec2 t = pos - cell;
    ivec2 p = ivec2(cell);
    vec3 b = texel(p + ivec2(0, -1)), c = texel(p + ivec2(1, -1));
    vec3 e = texel(p + ivec2(-1, 0)), f = texel(p), g = texel(p + ivec2(1, 0)), h = texel(p + ivec2(2, 0));
    vec3 i = texel(p + ivec2(-1, 1)), j = texel(p + ivec2(0, 1)), k = texel(p + ivec2(1, 1)), l = texel(p + ivec2(2, 1));
    vec3 n = texel(p + ivec2(0, 2)), q = texel(p + ivec2(1, 2));
    float bL = luma2(b), cL = luma2(c), eL = luma2(e), fL = luma2(f), gL = luma2(g), hL = luma2(h);
    float iL = luma2(i), jL = luma2(j), kL = luma2(k), lL = luma2(l), nL = luma2(n), qL = luma2(q);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    edge(bL, eL, fL, gL, jL, (1.0 - t.x) * (1.0 - t.y), dir, len);
    edge(cL, fL, gL, hL, kL, t.x * (1.0 - t.y), dir, len);
    edge(fL, iL, jL, kL, nL, (1.0 - t.x) * t.y, dir, len);
    edge(gL, jL, kL, lL, qL, t.x * t.y, dir, len);

    // A direction of length 1, or along x where there is none to speak of.
    float d2 = dot(dir, dir);
    dir = d2 < 1.0 / 32768.0 ? vec2(1.0, 0.0) : dir * inversesqrt(d2);
    // Edge strength from 0..2 to 0..1, squared to shape it.
    len *= 0.5;
    len *= len;
    // The kernel reaches 1 texel across an axis-aligned edge and sqrt(2) across a diagonal
    // one; along a strong edge it reaches up to that, and across it narrows to half.
    float stretch = 1.0 / max(abs(dir.x), abs(dir.y));
    vec2 aniso = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    // The window: from +/-sqrt(2) on flat areas to a little beyond +/-2 on edges.
    float lobe = 0.5 + (0.25 - 0.04 - 0.5) * len;
    float clip = 1.0 / lobe;

    vec3 sum = vec3(0.0);
    float wsum = 0.0;
    take(vec2(0.0, -1.0) - t, b, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(1.0, -1.0) - t, c, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(-1.0, 1.0) - t, i, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(0.0, 1.0) - t, j, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(0.0, 0.0) - t, f, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(-1.0, 0.0) - t, e, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(1.0, 1.0) - t, k, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(2.0, 1.0) - t, l, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(2.0, 0.0) - t, h, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(1.0, 0.0) - t, g, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(1.0, 2.0) - t, q, dir, aniso, lobe, clip, sum, wsum);
    take(vec2(0.0, 2.0) - t, n, dir, aniso, lobe, clip, sum, wsum);

    vec3 lo = min(min(f, g), min(j, k));
    vec3 hi = max(max(f, g), max(j, k));
    o = vec4(clamp(sum / wsum, lo, hi), 1.0);
}
)";

// RCAS. Each pixel and its four neighbours:
//
//         n
//       w m e
//         s
//
// The result is (m + lobe (n + w + e + s)) / (1 + 4 lobe), with a negative lobe: the largest
// that keeps every channel inside 0..1 given the neighbours' range, capped at 1/4 - 1/16 and
// scaled by the sharpness. Where the middle stands out from its neighbours as noise would,
// the lobe is halved, so grain isn't sharpened into speckle.
static const char* kFsrRcasFS = R"(
uniform sampler2D u_src;
uniform vec2 u_origin;  // the output viewport's corner in the framebuffer
uniform float u_sharp;  // 2^-stops: 1 is the most, each stop halves it
out vec4 o;

vec3 texel(ivec2 p) { return texelFetch(u_src, clamp(p, ivec2(0), textureSize(u_src, 0) - 1), 0).rgb; }
float luma2(vec3 c) { return c.g + 0.5 * (c.r + c.b); }

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy - u_origin);
    vec3 n = texel(p + ivec2(0, 1)), w = texel(p + ivec2(-1, 0)), m = texel(p);
    vec3 e = texel(p + ivec2(1, 0)), s = texel(p + ivec2(0, -1));
    vec3 lo = min(min(n, w), min(e, s));
    vec3 hi = max(max(n, w), max(e, s));
    // How far the neighbours may pull before a channel leaves 0..1: towards 0 from the
    // darkest, towards 1 from the brightest.
    vec3 to_lo = min(lo, m) / max(4.0 * hi, 1.0 / 65536.0);
    vec3 to_hi = (1.0 - max(hi, m)) / min(4.0 * lo - 4.0, -1.0 / 65536.0);
    vec3 room = max(-to_lo, to_hi);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(room.r, max(room.g, room.b)), 0.0)) * u_sharp;

    float nL = luma2(n), wL = luma2(w), mL = luma2(m), eL = luma2(e), sL = luma2(s);
    float range = max(max(max(nL, wL), max(eL, sL)), mL) - min(min(min(nL, wL), min(eL, sL)), mL);
    float noise = clamp(abs(0.25 * (nL + wL + eL + sL) - mL) / max(range, 1.0 / 65536.0), 0.0, 1.0);
    lobe *= 1.0 - 0.5 * noise;

    o = vec4((m + lobe * (n + w + e + s)) / (4.0 * lobe + 1.0), 1.0);
}
)";

}  // namespace gx
