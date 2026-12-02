/*
 * Copyright (C) 2026 Łukasz Adamczak
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * OpenGL ES 3 drawing for sdlvnc: guest texture -> window, with a choice of upscaling filters.
 */
#include "render.h"
#include <GLES3/gl3.h>
#include <stdio.h>

const char *filter_names[FILTER_COUNT] = { "nearest", "sharp", "bilinear", "bicubic", "lanczos3", "ewa_lanczos" };

static GLuint prog[FILTER_COUNT], cprog, vao, gtex, ctex;
static int gw, gh;

static const char *VS =
    "#version 300 es\n"

    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    v_uv = vec2(p.x, 1.0 - p.y);\n"   /* guest rows are top first */
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

#define FS_HEAD \
    "#version 300 es\n" \
    "precision highp float;\n" \
    "uniform sampler2D u_tex;\n" \
    "uniform vec2 u_size;\n" \
    "uniform vec2 u_out;\n" \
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

/* sharp bilinear: each guest pixel stays a solid block; only the one output pixel where two
 * blocks meet is blended. Same as nearest at whole-number scales, even widths in between.
 * Needs GL_LINEAR on the texture and u_out = output size. Upscaling only. */
static const char *FS_SHARP = FS_HEAD
    "void main() {\n"
    "    vec2 t = v_uv * u_size, scale = u_out / u_size;\n"
    "    vec2 c = fract(t) - 0.5, r = max(0.5 - 0.5 / scale, 0.0);\n"
    "    vec2 f = (c - clamp(c, -r, r)) * scale + 0.5;\n"
    "    o = vec4(texture(u_tex, (floor(t) + f) / u_size).rgb, 1.0);\n"
    "}\n";

/* mpv's ewa_lanczossharp: a radial (EWA) jinc kernel windowed by jinc, radius = its third zero,
 * blur 0.98125, then anti-ringing: clamp to the nearest 2x2 texels so dark text gets no halo.
 * J1 by the Numerical Recipes rational approximation. */
static const char *FS_EWA = FS_HEAD
    "const float PI = 3.14159265358979;\n"
    "const float R = 3.2383154841662362;\n"          /* third zero of jinc */
    "const float BLUR = 0.9812505644269356;\n"
    "const float WIN = 1.2196698912665045 / R;\n"   /* window: first zero of jinc at R */
    "float j1(float x) {\n"
    "    float ax = abs(x);\n"
    "    if (ax < 8.0) {\n"
    "        float y = x * x;\n"
    "        float a = x * (72362614232.0 + y * (-7895059235.0 + y * (242396853.1 + y * (-2972611.439\n"
    "                  + y * (15704.48260 + y * -30.16036606)))));\n"
    "        float b = 144725228442.0 + y * (2300535178.0 + y * (18583304.74 + y * (99447.43394\n"
    "                  + y * (376.9991397 + y))));\n"
    "        return a / b;\n"
    "    }\n"
    "    float z = 8.0 / ax, y = z * z, xx = ax - 2.356194491;\n"
    "    float a = 1.0 + y * (0.183105e-2 + y * (-0.3516396496e-4 + y * (0.2457520174e-5 + y * -0.240337019e-6)));\n"
    "    float b = 0.04687499995 + y * (-0.2002690873e-3 + y * (0.8449199096e-5 + y * (-0.88228987e-6\n"
    "              + y * 0.105787412e-6)));\n"
    "    return sqrt(0.636619772 / ax) * (cos(xx) * a - z * sin(xx) * b) * sign(x);\n"
    "}\n"
    "float jinc(float x) { return x < 1e-5 ? 1.0 : 2.0 * j1(PI * x) / (PI * x); }\n"
    "void main() {\n"
    "    vec2 pp = v_uv * u_size - 0.5, f = floor(pp), t = pp - f;\n"
    "    ivec2 i0 = ivec2(f);\n"
    "    vec3 c = vec3(0.0); float s = 0.0;\n"
    "    for (int j = -3; j <= 4; j++) for (int i = -3; i <= 4; i++) {\n"
    "        float d = length(vec2(i, j) - t);\n"
    "        if (d >= R) continue;\n"
    "        float k = jinc(d / BLUR) * jinc(d * WIN);\n"
    "        c += k * px(i0 + ivec2(i, j)); s += k;\n"
    "    }\n"
    "    c /= s;\n"
    "    vec3 a = px(i0), b = px(i0 + ivec2(1, 0)), d = px(i0 + ivec2(0, 1)), e = px(i0 + ivec2(1, 1));\n"
    "    o = vec4(clamp(c, min(min(a, b), min(d, e)), max(max(a, b), max(d, e))), 1.0);\n"
    "}\n";

/* cursor: premultiplied alpha, over the guest image */
static const char *FS_CURSOR = FS_HEAD
    "void main() { o = texture(u_tex, v_uv); }\n";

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
    prog[FILTER_SHARP] = link(FS_SHARP);
    prog[FILTER_BICUBIC] = link(FS_BICUBIC);
    prog[FILTER_LANCZOS3] = link(FS_LANCZOS3);
    prog[FILTER_EWA] = link(FS_EWA);
    cprog = link(FS_CURSOR);
    for (int i = 0; i < FILTER_COUNT; i++)
        if (!prog[i]) return 0;
    if (!cprog) return 0;
    glGenVertexArrays(1, &vao);
    glGenTextures(1, &gtex);
    glGenTextures(1, &ctex);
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

/* dst is in drawable pixels with a top-left origin; pw x ph is the drawable */
void render_draw(enum filter flt, int dx, int dy, int dw, int dh, int pw, int ph)
{
    glViewport(0, 0, pw, ph);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport(dx, ph - dy - dh, dw, dh);   /* GL's origin is bottom-left */

    GLuint p = prog[flt];
    glUseProgram(p);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gtex);
    tex_params(flt == FILTER_BILINEAR || flt == FILTER_SHARP ? GL_LINEAR : GL_NEAREST);
    glUniform1i(glGetUniformLocation(p, "u_tex"), 0);
    glUniform2f(glGetUniformLocation(p, "u_size"), gw, gh);
    glUniform2f(glGetUniformLocation(p, "u_out"), dw, dh);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void render_cursor_shape(const unsigned char *rgba, int w, int h)
{
    glBindTexture(GL_TEXTURE_2D, ctex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}

void render_cursor_draw(int x, int y, int w, int h, int ph, int smooth)
{
    glViewport(x, ph - y - h, w, h);
    glUseProgram(cprog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctex);
    tex_params(smooth ? GL_LINEAR : GL_NEAREST);
    glUniform1i(glGetUniformLocation(cprog, "u_tex"), 0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_BLEND);
}
