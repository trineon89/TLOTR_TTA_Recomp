#pragma once
// FidelityFX Super Resolution 1 (EASU, the edge-adaptive upscale, then RCAS, the sharpening) as GLSL 330 fragment
// shaders, for BozoEngine's present: copied into its render/ by cmake/bozo_engine_edits.cmake. A port of AMD's
// ffx_fsr1.h (its 32-bit float versions), its approximate reciprocals replaced by exact ones.
//
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
// Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
// WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
// COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

namespace bozo::render
{
    // One triangle over the whole viewport, from the vertex's number: no buffer.
    inline constexpr const char *kFsrVertexShader = R"(#version 330
void main()
{
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

    // EASU: a 12-tap Lanczos-like kernel turned and stretched along the edge under the pixel, clamped to the four
    // nearest texels (no ringing). The texel's alpha is only filtered bilinearly.
    inline constexpr const char *kFsrEasuShader = R"(#version 330
uniform sampler2D uTex;
uniform vec2 uInput;  // the texture's size
uniform vec2 uOutput; // the viewport's
out vec4 fragColor;
ivec2 last;
vec4 at(ivec2 p) { return texelFetch(uTex, clamp(p, ivec2(0), last), 0); }
float luma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }
float rcp(float x) { return 1.0 / max(x, 1.0 / 32768.0); }
void tap(inout vec3 sum, inout float weight, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c)
{
    vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.y * dir.x - off.x * dir.y) * len;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0, wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    float w = (25.0 / 16.0 * wB - (25.0 / 16.0 - 1.0)) * wA;
    sum += c * w;
    weight += w;
}
// The gradient's direction and length at c, weighed by w: a over, b left, d right, e under.
void gradient(inout vec2 dir, inout float len, float w, float a, float b, float c, float d, float e)
{
    vec2 g = vec2(d - b, e - a);
    vec2 l = vec2(rcp(max(abs(d - c), abs(c - b))), rcp(max(abs(e - c), abs(c - a))));
    l = clamp(abs(g) * l, 0.0, 1.0);
    dir += g * w;
    len += dot(l, l) * w;
}
void main()
{
    last = ivec2(uInput) - 1;
    vec2 pp = gl_FragCoord.xy * uInput / uOutput - 0.5;
    ivec2 f0 = ivec2(floor(pp));
    pp -= floor(pp);
    //    b c
    //  e f g h
    //  i j k l
    //    n o
    vec4 F = at(f0), G = at(f0 + ivec2(1, 0)), J = at(f0 + ivec2(0, 1)), K = at(f0 + ivec2(1, 1));
    vec3 b = at(f0 + ivec2(0, -1)).rgb, c = at(f0 + ivec2(1, -1)).rgb;
    vec3 e = at(f0 + ivec2(-1, 0)).rgb, h = at(f0 + ivec2(2, 0)).rgb;
    vec3 i = at(f0 + ivec2(-1, 1)).rgb, l = at(f0 + ivec2(2, 1)).rgb;
    vec3 n = at(f0 + ivec2(0, 2)).rgb, o = at(f0 + ivec2(1, 2)).rgb;
    vec3 f = F.rgb, g = G.rgb, j = J.rgb, k = K.rgb;
    float fL = luma(f), gL = luma(g), jL = luma(j), kL = luma(k);
    vec2 dir = vec2(0.0);
    float len = 0.0;
    gradient(dir, len, (1.0 - pp.x) * (1.0 - pp.y), luma(b), luma(e), fL, gL, jL);
    gradient(dir, len, pp.x * (1.0 - pp.y), luma(c), fL, gL, luma(h), kL);
    gradient(dir, len, (1.0 - pp.x) * pp.y, fL, luma(i), jL, kL, luma(n));
    gradient(dir, len, pp.x * pp.y, gL, jL, kL, luma(l), luma(o));
    float d2 = dot(dir, dir);
    dir = d2 < 1.0 / 32768.0 ? vec2(1.0, 0.0) : dir * inversesqrt(d2);
    len *= 0.5;
    len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + (0.25 - 0.04 - 0.5) * len;
    float clp = 1.0 / lob;
    vec3 sum = vec3(0.0);
    float weight = 0.0;
    tap(sum, weight, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, b);
    tap(sum, weight, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, c);
    tap(sum, weight, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, i);
    tap(sum, weight, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);
    tap(sum, weight, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);
    tap(sum, weight, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, e);
    tap(sum, weight, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);
    tap(sum, weight, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, l);
    tap(sum, weight, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, h);
    tap(sum, weight, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);
    tap(sum, weight, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, o);
    tap(sum, weight, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, n);
    vec3 low = min(min(f, g), min(j, k)), high = max(max(f, g), max(j, k));
    float alpha = mix(mix(F.a, G.a, pp.x), mix(J.a, K.a, pp.x), pp.y);
    fragColor = vec4(clamp(sum / weight, low, high), alpha);
}
)";

    // RCAS: each pixel sharpened against its four neighbours by as much as none of them would clip, times uSharpness.
    inline constexpr const char *kFsrRcasShader = R"(#version 330
uniform sampler2D uTex;
uniform float uSharpness; // 2 ^ -(the stops of sharpness taken off)
out vec4 fragColor;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy), last = textureSize(uTex, 0) - 1;
    vec3 b = texelFetch(uTex, clamp(p + ivec2(0, -1), ivec2(0), last), 0).rgb;
    vec3 d = texelFetch(uTex, clamp(p + ivec2(-1, 0), ivec2(0), last), 0).rgb;
    vec3 f = texelFetch(uTex, clamp(p + ivec2(1, 0), ivec2(0), last), 0).rgb;
    vec3 h = texelFetch(uTex, clamp(p + ivec2(0, 1), ivec2(0), last), 0).rgb;
    vec4 e = texelFetch(uTex, p, 0);
    vec3 low = min(min(b, d), min(f, h)), high = max(max(b, d), max(f, h));
    vec3 hitMin = min(low, e.rgb) / max(4.0 * high, vec3(1.0 / 32768.0));
    vec3 hitMax = (1.0 - max(high, e.rgb)) / min(4.0 * low - 4.0, vec3(-1.0 / 32768.0));
    vec3 lobes = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobes.r, max(lobes.g, lobes.b)), 0.0)) * uSharpness;
    fragColor = vec4((lobe * (b + d + f + h) + e.rgb) / (4.0 * lobe + 1.0), e.a);
}
)";
}
