/*
 * Copyright (C) 2026 Łukasz Adamczak
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * OpenGL ES 3 drawing for sdlvnc: guest texture -> window, with a choice of upscaling filters.
 *
 * FSR = AMD FidelityFX Super Resolution 1.0.2 (EASU upscale + RCAS sharpen), MIT licence,
 * adapted from agyild's mpv port (luma-only) back to RGB the way AMD's ffx_fsr1.h does it:
 * edge analysis on luma, filtering on RGB.
 *
 * FSR shader code: Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include "render.h"
#include <GLES3/gl3.h>
#include <stdio.h>

const char *filter_names[FILTER_COUNT] = { "nearest", "bilinear", "bicubic", "lanczos3", "fsr" };

static GLuint prog[FILTER_COUNT], prog_rcas, vao, gtex, ftex, fbo;
static int gw, gh, fw, fh;

static const char *VS =
    "#version 300 es\n"
    "uniform float u_flip;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    v_uv = vec2(p.x, mix(p.y, 1.0 - p.y, u_flip));\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

#define FS_HEAD \
    "#version 300 es\n" \
    "precision highp float;\n" \
    "uniform sampler2D u_tex;\n" \
    "uniform vec2 u_size;\n" \
    "uniform float u_sharp;\n" \
    "in vec2 v_uv;\n" \
    "out vec4 o;\n" \
    "vec3 px(ivec2 p) { return texelFetch(u_tex, clamp(p, ivec2(0), ivec2(u_size) - 1), 0).rgb; }\n"

/* nearest and bilinear: the texture's own filter (set per filter in render_draw) */
static const char *FS_PLAIN = FS_HEAD
    "void main() { o = vec4(texture(u_tex, v_uv).rgb, 1.0); }\n";

static const char *FS_BICUBIC = FS_HEAD
    "float w(float x) {\n"   /* Catmull-Rom */
    "    x = abs(x);\n"
    "    if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;\n"
    "    if (x < 2.0) return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;\n"
    "    return 0.0;\n"
    "}\n"
    "void main() {\n"
    "    vec2 pp = v_uv * u_size - 0.5, f = floor(pp), t = pp - f;\n"
    "    ivec2 i0 = ivec2(f);\n"
    "    vec3 c = vec3(0.0);\n"
    "    for (int j = -1; j <= 2; j++) for (int i = -1; i <= 2; i++)\n"
    "        c += w(float(i) - t.x) * w(float(j) - t.y) * px(i0 + ivec2(i, j));\n"
    "    o = vec4(clamp(c, 0.0, 1.0), 1.0);\n"
    "}\n";

static const char *FS_LANCZOS3 = FS_HEAD
    "float w(float x) {\n"
    "    x = abs(x);\n"
    "    if (x < 1e-5) return 1.0;\n"
    "    if (x >= 3.0) return 0.0;\n"
    "    float a = 3.14159265 * x;\n"
    "    return 3.0 * sin(a) * sin(a / 3.0) / (a * a);\n"
    "}\n"
    "void main() {\n"
    "    vec2 pp = v_uv * u_size - 0.5, f = floor(pp), t = pp - f;\n"
    "    ivec2 i0 = ivec2(f);\n"
    "    vec3 c = vec3(0.0); float s = 0.0;\n"
    "    for (int j = -2; j <= 3; j++) for (int i = -2; i <= 3; i++) {\n"
    "        float k = w(float(i) - t.x) * w(float(j) - t.y);\n"
    "        c += k * px(i0 + ivec2(i, j)); s += k;\n"
    "    }\n"
    "    o = vec4(clamp(c / s, 0.0, 1.0), 1.0);\n"
    "}\n";

static const char *FS_EASU = FS_HEAD
    "float rcpLo(float a) { return uintBitsToFloat(0x7ef07ebbu - floatBitsToUint(a)); }\n"
    "float rsqLo(float a) { return uintBitsToFloat(0x5f347d74u - (floatBitsToUint(a) >> 1u)); }\n"
    "float luma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }\n"
    "void tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {\n"
    "    vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len;\n"
    "    float d2 = min(dot(v, v), clp);\n"
    "    float wB = 0.4 * d2 - 1.0, wA = lob * d2 - 1.0;\n"
    "    wB *= wB; wA *= wA;\n"
    "    wB = 1.5625 * wB - 0.5625;\n"
    "    float w = wB * wA;\n"
    "    aC += c * w; aW += w;\n"
    "}\n"
    "void set(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
    "    float dc = lD - lC, cb = lC - lB;\n"
    "    float lenX = rcpLo(max(abs(dc), abs(cb)));\n"
    "    float dirX = lD - lB;\n"
    "    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0); lenX *= lenX;\n"
    "    float ec = lE - lC, ca = lC - lA;\n"
    "    float lenY = rcpLo(max(abs(ec), abs(ca)));\n"
    "    float dirY = lE - lA;\n"
    "    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0); lenY *= lenY;\n"
    "    dir += vec2(dirX, dirY) * w;\n"
    "    len += (lenX + lenY) * w;\n"
    "}\n"
    "void main() {\n"
    "    vec2 pp = v_uv * u_size - 0.5, fp = floor(pp);\n"
    "    pp -= fp;\n"
    "    ivec2 F = ivec2(fp);\n"
    /*      b c
     *    e f g h
     *    i j k l
     *      n o      */
    "    vec3 b = px(F + ivec2(0, -1)), c = px(F + ivec2(1, -1));\n"
    "    vec3 e = px(F + ivec2(-1, 0)), f = px(F), g = px(F + ivec2(1, 0)), h = px(F + ivec2(2, 0));\n"
    "    vec3 i = px(F + ivec2(-1, 1)), j = px(F + ivec2(0, 1)), k = px(F + ivec2(1, 1)), l = px(F + ivec2(2, 1));\n"
    "    vec3 n = px(F + ivec2(0, 2)), oo = px(F + ivec2(1, 2));\n"
    "    float bL = luma(b), cL = luma(c), eL = luma(e), fL = luma(f), gL = luma(g), hL = luma(h);\n"
    "    float iL = luma(i), jL = luma(j), kL = luma(k), lL = luma(l), nL = luma(n), oL = luma(oo);\n"
    "    vec2 dir = vec2(0.0); float len = 0.0;\n"
    "    set(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
    "    set(dir, len, pp.x * (1.0 - pp.y),         cL, fL, gL, hL, kL);\n"
    "    set(dir, len, (1.0 - pp.x) * pp.y,         fL, iL, jL, kL, nL);\n"
    "    set(dir, len, pp.x * pp.y,                 gL, jL, kL, lL, oL);\n"
    "    vec2 dir2 = dir * dir;\n"
    "    float dirR = dir2.x + dir2.y;\n"
    "    bool zro = dirR < 1.0 / 32768.0;\n"
    "    dirR = zro ? 1.0 : rsqLo(dirR);\n"
    "    dir.x = zro ? 1.0 : dir.x;\n"
    "    dir *= dirR;\n"
    "    len = len * 0.5; len *= len;\n"
    "    float stretch = dot(dir, dir) * rcpLo(max(abs(dir.x), abs(dir.y)));\n"
    "    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
    "    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;\n"
    "    float clp = rcpLo(lob);\n"
    "    vec3 aC = vec3(0.0); float aW = 0.0;\n"
    "    tap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);\n"
    "    tap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);\n"
    "    tap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);\n"
    "    tap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);\n"
    "    tap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);\n"
    "    tap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);\n"
    "    tap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);\n"
    "    tap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);\n"
    "    tap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);\n"
    "    tap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);\n"
    "    tap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, oo);\n"
    "    tap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);\n"
    "    vec3 mn = min(min(f, g), min(j, k)), mx = max(max(f, g), max(j, k));\n"   /* dering */
    "    o = vec4(clamp(aC / aW, mn, mx), 1.0);\n"
    "}\n";

/* RCAS on the EASU output; u_sharp in stops: 0 = strongest, each +1 halves it */
static const char *FS_RCAS = FS_HEAD
    "float luma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }\n"
    "float max3(vec3 v) { return max(v.r, max(v.g, v.b)); }\n"
    "void main() {\n"
    "    ivec2 p = ivec2(floor(v_uv * u_size));\n"
    "    vec3 b = px(p + ivec2(0, -1)), d = px(p + ivec2(-1, 0)), e = px(p);\n"
    "    vec3 f = px(p + ivec2(1, 0)), h = px(p + ivec2(0, 1));\n"
    "    vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
    "    vec3 hitMin = min(mn4, e) / max(4.0 * mx4, 1e-5);\n"
    "    vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1e-5);\n"
    "    float lobe = max(-(0.25 - 1.0 / 16.0), min(max3(max(-hitMin, hitMax)), 0.0)) * exp2(-u_sharp);\n"
    "    float bL = luma(b), dL = luma(d), eL = luma(e), fL = luma(f), hL = luma(h);\n"
    "    float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"   /* less sharpening on noise */
    "    float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
    "    nz = clamp(abs(nz) / max(rng, 1e-5), 0.0, 1.0);\n"
    "    lobe *= 1.0 - 0.5 * nz;\n"
    "    vec3 c = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);\n"
    "    o = vec4(clamp(c, 0.0, 1.0), 1.0);\n"
    "}\n";

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "sdlvnc: shader compile failed:\n%s\n", log);
        return 0;
    }
    return s;
}

static GLuint link(const char *fs_src)
{
    GLuint vs = compile(GL_VERTEX_SHADER, VS), fs = compile(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "sdlvnc: shader link failed:\n%s\n", log);
        return 0;
    }
    return p;
}

static void tex_params(GLint filter)
{
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

int render_init(void)
{
    prog[FILTER_NEAREST] = prog[FILTER_BILINEAR] = link(FS_PLAIN);
    prog[FILTER_BICUBIC] = link(FS_BICUBIC);
    prog[FILTER_LANCZOS3] = link(FS_LANCZOS3);
    prog[FILTER_FSR] = link(FS_EASU);
    prog_rcas = link(FS_RCAS);
    for (int i = 0; i < FILTER_COUNT; i++)
        if (!prog[i]) return 0;
    if (!prog_rcas) return 0;
    glGenVertexArrays(1, &vao);
    glGenTextures(1, &gtex);
    glGenTextures(1, &ftex);
    glGenFramebuffers(1, &fbo);
    return 1;
}

void render_guest_size(int w, int h)
{
    gw = w; gh = h;
    glBindTexture(GL_TEXTURE_2D, gtex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    tex_params(GL_NEAREST);
}

void render_update(const unsigned char *fb, int x, int y, int w, int h)
{
    glBindTexture(GL_TEXTURE_2D, gtex);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, gw);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE,
                    fb + ((size_t)y * gw + x) * 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

static void pass(GLuint p, GLuint tex, float sw, float sh, float flip, float sharp)
{
    glUseProgram(p);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(glGetUniformLocation(p, "u_tex"), 0);
    glUniform2f(glGetUniformLocation(p, "u_size"), sw, sh);
    glUniform1f(glGetUniformLocation(p, "u_flip"), flip);
    glUniform1f(glGetUniformLocation(p, "u_sharp"), sharp);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

/* dst is in drawable pixels with a top-left origin; pw x ph is the drawable */
void render_draw(enum filter flt, float sharp, int dx, int dy, int dw, int dh, int pw, int ph)
{
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, pw, ph);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    int gly = ph - dy - dh;   /* GL's origin is bottom-left */

    glBindTexture(GL_TEXTURE_2D, gtex);
    tex_params(flt == FILTER_BILINEAR ? GL_LINEAR : GL_NEAREST);

    if (flt != FILTER_FSR) {
        glViewport(dx, gly, dw, dh);
        pass(prog[flt], gtex, gw, gh, 1.0f, sharp);
        return;
    }

    /* FSR: EASU into an output-sized texture (top row first), then RCAS onto the window */
    if (fw != dw || fh != dh) {
        fw = dw; fh = dh;
        glBindTexture(GL_TEXTURE_2D, ftex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fw, fh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        tex_params(GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ftex, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, fw, fh);
    pass(prog[FILTER_FSR], gtex, gw, gh, 0.0f, sharp);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(dx, gly, dw, dh);
    pass(prog_rcas, ftex, fw, fh, 1.0f, sharp);
}
