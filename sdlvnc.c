/*
 * sdlvnc: a small VNC viewer that stays pixel-sharp on Wayland with fractional scaling.
 *
 * Copyright (C) 2026 Łukasz Adamczak
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Structure based on libvncserver's examples/client/SDLvncviewer.c (GPL-2.0-or-later).
 *
 * GTK3 viewers can't draw at fractional scales, so the remote screen is always resampled
 * by the compositor. An SDL3 window with SDL_WINDOW_HIGH_PIXEL_DENSITY gets a buffer at
 * physical pixels (Wayland fractional-scale), and sdlvnc does the scaling itself. The window
 * opens at guest size / pixel density, so the guest starts at 1x.
 *
 * The window is resizable. The remote screen is scaled to fit (aspect kept, centred, black
 * around it) by any factor: 1920x1080 fullscreen on 3840x2160 is an exact 2x. The log and
 * the window title show the scale and whether it is an exact whole number.
 *
 * Drawn with OpenGL ES 3 (render.c). Ctrl+Alt+F cycles the upscaling filter (nearest, sharp,
 * bilinear, bicubic, lanczos3, ewa_lanczos). Ctrl+Alt+1 sizes the window back to 1x.
 *
 * Keys go as raw PC scancodes (QEMU extended key events): layout-independent; on a macOS guest
 * Super = Cmd, Alt = Option. A click in the window grabs the keyboard (the compositor's shortcuts
 * inhibited, so Super+... reaches the guest); the click goes to the guest too. Focus alone
 * doesn't grab, so focus-follows-mouse and the compositor's Super+drag keep working until the
 * first click. Ctrl+Alt+Super, or the window losing focus, gives the compositor its keys back
 * until the next click. Pointer is absolute, no mouse grab; the host cursor is hidden
 * over the window. A guest with a hardware cursor (Linux on virtio-vga) has QEMU send the
 * cursor shape (AlphaCursor, else RichCursor), drawn here at the mouse, scaled like the
 * screen. Otherwise (macOS on vmware-svga) the guest draws the cursor into its screen.
 *
 * -r (remote resize): when the server can change its screen size (ExtendedDesktopSize, e.g.
 * wayvnc on a headless output), resizing the window asks the server for a screen of the window's
 * size in physical pixels, so the remote side stays at 1x instead of being scaled. Sent once the
 * window has stopped changing for a moment; until the server answers, the old screen is scaled.
 * A server without it, or one that refuses, is scaled as before.
 *
 * -n (view only) sends no input at all, only watches; connects shared, like every connection.
 * The host cursor stays visible, and a guest cursor shape is drawn where the server says the
 * guest's cursor is (PointerPos), never at the mouse. QEMU doesn't send that position, so a
 * hardware cursor (virtio-vga) isn't shown; a cursor the guest draws into its screen is.
 *
 * Usage: sdlvnc [-v] [-n] [-r] [-f filter] [host] [port]  or  ... host:port
 *        (default 127.0.0.1 5901, filter nearest; -v: update/frame/pointer stats each second)
 * The port is a TCP port, always (not a VNC display number).
 */
#include <SDL3/SDL.h>
#include <rfb/rfbclient.h>
#include "render.h"
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <arpa/inet.h>

static SDL_Window *win;
static SDL_GLContext ctx;
static enum filter flt = FILTER_NEAREST;
static int buttons, px, py, grabbed;
static int view_only;        /* -n: send no input */
static int gw, gh;          /* guest framebuffer size */
static SDL_Rect dst;        /* where the guest lands, in drawable pixels */
static char name[256] = "sdlvnc";
static double fit;          /* exact scale factor of the limiting side */

/* -r: ask the server for the window's size (ExtendedDesktopSize / SetDesktopSize) */
static int remote_resize;
static int rr_w, rr_h;      /* size last asked for */
static Uint64 rr_t;         /* when the window last changed size; 0: nothing pending */
#define RR_SETTLE_NS (200 * SDL_NS_PER_MS)

/* -v: once a second, what the server sends and how fast we answer */
static int verbose;
static struct {
    Uint64 t0;              /* start of this second */
    int ups, rects, frames, ptrs;
    double mpx;             /* megapixels updated */
    Uint64 last_up, gap_max;
    Uint64 ptr_t;           /* first pointer event not yet followed by an update */
    Uint64 lat_sum, lat_max; int lat_n;
} st;

static void stats_tick(void)
{
    Uint64 now = SDL_GetTicksNS();
    if (!st.t0) st.t0 = now;
    if (now - st.t0 < SDL_NS_PER_SECOND) return;
    if (verbose && (st.ups || st.ptrs))
        fprintf(stderr, "sdlvnc: %3d updates/s, %4d rects, %6.2f Mpx, %3d frames/s, %4d pointer/s,"
                " max gap %3.0f ms, pointer->update avg %3.0f max %3.0f ms\n",
                st.ups, st.rects, st.mpx, st.frames, st.ptrs, st.gap_max / 1e6,
                st.lat_n ? st.lat_sum / 1e6 / st.lat_n : 0.0, st.lat_max / 1e6);
    Uint64 last_up = st.last_up, ptr_t = st.ptr_t;
    memset(&st, 0, sizeof st);
    st.t0 = now; st.last_up = last_up; st.ptr_t = ptr_t;
}

/* "2x exact" or "1.873x" (+ what that means for the current filter) */
static void describe_scale(char *buf, size_t n)
{
    int exact = dst.w % gw == 0 && dst.h % gh == 0 && dst.w / gw == dst.h / gh;
    if (exact) {
        snprintf(buf, n, "%dx exact", dst.w / gw);
        return;
    }
    /* aspect is kept, so one factor (the other side is rounded to whole pixels) */
    double f = fit;
    const char *note = "";
    if (f < 1.0 && (flt == FILTER_NEAREST || flt == FILTER_SHARP))
        note = ", below 1x: bilinear";
    else if (flt == FILTER_NEAREST)
        note = ", nearest: uneven pixels";
    snprintf(buf, n, "%.3fx%s", f, note);
}

static void set_title(void)
{
    char t[512], sc[64];
    describe_scale(sc, sizeof sc);
    snprintf(t, sizeof t, "%s [%s, %s]%s%s", name, sc, filter_names[flt], view_only ? " [view only]" : "",
             grabbed ? " [Ctrl+Alt+Super releases the keyboard]" : "");
    SDL_SetWindowTitle(win, t);
}

static void log_state(const char *what)
{
    int ww, wh, pw, ph;
    char sc[64];
    SDL_GetWindowSize(win, &ww, &wh);
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    describe_scale(sc, sizeof sc);
    fprintf(stderr, "sdlvnc: %s: guest %dx%d, window %dx%d, drawable %dx%d, image %dx%d, scale %s, filter %s",
            what, gw, gh, ww, wh, pw, ph, dst.w, dst.h, sc, filter_names[flt]);
    fprintf(stderr, " (%s, density %g)\n", SDL_GetCurrentVideoDriver(), SDL_GetWindowPixelDensity(win));
}

/* fit the guest into the drawable, any factor, aspect kept */
static void layout(int force_log)
{
    int pw, ph;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    SDL_Rect old = dst;
    if ((long)pw * gh <= (long)ph * gw) {   /* width-limited */
        dst.w = pw;
        fit = (double)pw / gw;
        dst.h = (int)(((long)gh * pw + gw / 2) / gw);   /* rounded */
    } else {
        dst.h = ph;
        fit = (double)ph / gh;
        dst.w = (int)(((long)gw * ph + gh / 2) / gh);
    }
    dst.x = (pw - dst.w) / 2; dst.y = (ph - dst.h) / 2;
    if (force_log || dst.w != old.w || dst.h != old.h) {
        log_state("resize");
        set_title();
    }
}

/* SDL scancode -> QEMU "qnum" (PC set 1; 0xE0-prefixed codes as 0x80 | code) */
static uint32_t qnum(SDL_Scancode s)
{
    static const uint8_t letters[26] = {
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c };
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return letters[s - SDL_SCANCODE_A];
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_0) return 0x02 + (s - SDL_SCANCODE_1);
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F10) return 0x3b + (s - SDL_SCANCODE_F1);
    switch (s) {
    case SDL_SCANCODE_RETURN: return 0x1c;
    case SDL_SCANCODE_ESCAPE: return 0x01;
    case SDL_SCANCODE_BACKSPACE: return 0x0e;
    case SDL_SCANCODE_TAB: return 0x0f;
    case SDL_SCANCODE_SPACE: return 0x39;
    case SDL_SCANCODE_MINUS: return 0x0c;
    case SDL_SCANCODE_EQUALS: return 0x0d;
    case SDL_SCANCODE_LEFTBRACKET: return 0x1a;
    case SDL_SCANCODE_RIGHTBRACKET: return 0x1b;
    case SDL_SCANCODE_BACKSLASH: return 0x2b;
    case SDL_SCANCODE_NONUSHASH: return 0x2b;
    case SDL_SCANCODE_SEMICOLON: return 0x27;
    case SDL_SCANCODE_APOSTROPHE: return 0x28;
    case SDL_SCANCODE_GRAVE: return 0x29;
    case SDL_SCANCODE_COMMA: return 0x33;
    case SDL_SCANCODE_PERIOD: return 0x34;
    case SDL_SCANCODE_SLASH: return 0x35;
    case SDL_SCANCODE_NONUSBACKSLASH: return 0x56;
    case SDL_SCANCODE_CAPSLOCK: return 0x3a;
    case SDL_SCANCODE_F11: return 0x57;
    case SDL_SCANCODE_F12: return 0x58;
    case SDL_SCANCODE_F13: return 0x5d;
    case SDL_SCANCODE_F14: return 0x5e;
    case SDL_SCANCODE_F15: return 0x5f;
    case SDL_SCANCODE_PRINTSCREEN: return 0xb7;
    case SDL_SCANCODE_SCROLLLOCK: return 0x46;
    case SDL_SCANCODE_PAUSE: return 0xc6;
    case SDL_SCANCODE_INSERT: return 0xd2;
    case SDL_SCANCODE_HOME: return 0xc7;
    case SDL_SCANCODE_PAGEUP: return 0xc9;
    case SDL_SCANCODE_DELETE: return 0xd3;
    case SDL_SCANCODE_END: return 0xcf;
    case SDL_SCANCODE_PAGEDOWN: return 0xd1;
    case SDL_SCANCODE_RIGHT: return 0xcd;
    case SDL_SCANCODE_LEFT: return 0xcb;
    case SDL_SCANCODE_DOWN: return 0xd0;
    case SDL_SCANCODE_UP: return 0xc8;
    case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45;
    case SDL_SCANCODE_KP_DIVIDE: return 0xb5;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x37;
    case SDL_SCANCODE_KP_MINUS: return 0x4a;
    case SDL_SCANCODE_KP_PLUS: return 0x4e;
    case SDL_SCANCODE_KP_ENTER: return 0x9c;
    case SDL_SCANCODE_KP_1: return 0x4f;
    case SDL_SCANCODE_KP_2: return 0x50;
    case SDL_SCANCODE_KP_3: return 0x51;
    case SDL_SCANCODE_KP_4: return 0x4b;
    case SDL_SCANCODE_KP_5: return 0x4c;
    case SDL_SCANCODE_KP_6: return 0x4d;
    case SDL_SCANCODE_KP_7: return 0x47;
    case SDL_SCANCODE_KP_8: return 0x48;
    case SDL_SCANCODE_KP_9: return 0x49;
    case SDL_SCANCODE_KP_0: return 0x52;
    case SDL_SCANCODE_KP_PERIOD: return 0x53;
    case SDL_SCANCODE_KP_EQUALS: return 0x59;
    case SDL_SCANCODE_APPLICATION: return 0xdd;
    case SDL_SCANCODE_LCTRL: return 0x1d;
    case SDL_SCANCODE_LSHIFT: return 0x2a;
    case SDL_SCANCODE_LALT: return 0x38;
    case SDL_SCANCODE_LGUI: return 0xdb;
    case SDL_SCANCODE_RCTRL: return 0x9d;
    case SDL_SCANCODE_RSHIFT: return 0x36;
    case SDL_SCANCODE_RALT: return 0xb8;
    case SDL_SCANCODE_RGUI: return 0xdc;
    case SDL_SCANCODE_MUTE: return 0xa0;
    case SDL_SCANCODE_VOLUMEDOWN: return 0xae;
    case SDL_SCANCODE_VOLUMEUP: return 0xb0;
    default: return 0;
    }
}

/* window size (logical units) that shows the guest at 1x: one guest pixel per screen pixel */
static void size_window_1x(void)
{
    float d = SDL_GetWindowPixelDensity(win);
    if (d <= 0.0f) d = 1.0f;
    SDL_SetWindowSize(win, (int)(gw / d + 0.5f), (int)(gh / d + 0.5f));
}

static rfbBool resize(rfbClient *cl)
{
    int w = cl->width, h = cl->height;
    free(cl->frameBuffer);
    cl->frameBuffer = malloc((size_t)w * h * 4);
    if (!cl->frameBuffer) return FALSE;

    /* 32bpp little-endian, bytes R G B X: uploads to GL as RGBA */
    cl->format.bitsPerPixel = 32;
    cl->format.depth = 24;
    cl->format.redShift = 0; cl->format.greenShift = 8; cl->format.blueShift = 16;
    cl->format.redMax = cl->format.greenMax = cl->format.blueMax = 255;
    SetFormatAndEncodings(cl);

    gw = w; gh = h;
    if (cl->desktopName) snprintf(name, sizeof name, "%s", cl->desktopName);
    if (!win) {
        win = SDL_CreateWindow(name, w, h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!win) { rfbClientErr("window: %s\n", SDL_GetError()); return FALSE; }
        if (!view_only) SDL_HideCursor();   /* only over our window; macOS draws its own */
        ctx = SDL_GL_CreateContext(win);
        if (!ctx) { rfbClientErr("GL context: %s\n", SDL_GetError()); return FALSE; }
        SDL_GL_SetSwapInterval(1);
        if (!render_init()) return FALSE;
    }
    /* -r: the window decides the guest's size, not the other way round */
    if (!remote_resize || !rr_w) size_window_1x();
    render_guest_size(w, h);

    layout(1);
    return TRUE;
}

static int dirty;

/* cursor shape from the server (guests with a hardware cursor), drawn here at the mouse */
static int cur_w, cur_h, cur_hx, cur_hy;   /* cur_w == 0: none */
static int mouse_in;
static int gcx, gcy, gc_known;   /* -n: the guest's cursor position, if the server sends it */

/* PointerPos pseudo-encoding (asked for with useRemoteCursor; QEMU never sends it) */
static rfbBool cursor_pos(rfbClient *cl, int x, int y)
{
    (void)cl;
    if (view_only && cur_w && (x != gcx || y != gcy || !gc_known)) dirty = 1;
    gcx = x; gcy = y; gc_known = 1;
    return TRUE;
}

/* rgba: premultiplied */
static void set_cursor(const unsigned char *rgba, int w, int h, int xhot, int yhot, const char *kind)
{
    render_cursor_shape(rgba, w, h);
    if (verbose && (w != cur_w || h != cur_h || xhot != cur_hx || yhot != cur_hy))
        fprintf(stderr, "sdlvnc: cursor shape %dx%d, hotspot %d,%d (%s)\n", w, h, xhot, yhot, kind);
    cur_w = w; cur_h = h; cur_hx = xhot; cur_hy = yhot;
    dirty = 1;
}

/* RichCursor (libvncclient): colours in our pixel format, 1-bit mask */
static void cursor_shape(rfbClient *cl, int xhot, int yhot, int w, int h, int bpp)
{
    if (w <= 0 || h <= 0 || bpp != 4 || !cl->rcSource || !cl->rcMask) { cur_w = 0; dirty = 1; return; }
    unsigned char *rgba = malloc((size_t)w * h * 4);
    if (!rgba) return;
    for (int i = 0; i < w * h; i++) {   /* rcSource is R G B X */
        if (cl->rcMask[i]) { memcpy(rgba + i * 4, cl->rcSource + i * 4, 3); rgba[i * 4 + 3] = 255; }
        else memset(rgba + i * 4, 0, 4);
    }
    set_cursor(rgba, w, h, xhot, yhot, "rich, 1-bit mask");
    free(rgba);
}

/* QEMU's AlphaCursor pseudo-encoding (-314), not in libvncclient: x,y = hotspot, then a
 * sub-encoding (QEMU: always raw) and w*h QEMUCursor pixels, uint32 0xAARRGGBB as sent by
 * an x86 host (little-endian: B G R A), premultiplied as the guest's cursor plane is */
#define ENCODING_ALPHA_CURSOR (-314)

static rfbBool alpha_cursor(rfbClient *cl, rfbFramebufferUpdateRectHeader *r)
{
    if ((int32_t)r->encoding != ENCODING_ALPHA_CURSOR) return FALSE;
    int w = r->r.w, h = r->r.h;
    uint32_t sub;
    if (!ReadFromRFBServer(cl, (char *)&sub, 4)) return FALSE;
    if (ntohl(sub) != rfbEncodingRaw) {
        rfbClientErr("alpha cursor: sub-encoding %d not supported\n", (int)ntohl(sub));
        return FALSE;   /* can't skip it without decoding: the connection is lost */
    }
    size_t n = (size_t)w * h * 4;
    unsigned char *rgba = malloc(n ? n : 1);
    if (!rgba) return FALSE;
    if (n && !ReadFromRFBServer(cl, (char *)rgba, n)) { free(rgba); return FALSE; }
    if (!w || !h) { cur_w = 0; dirty = 1; free(rgba); return TRUE; }
    for (size_t i = 0; i < n; i += 4) {   /* B G R A -> R G B A */
        unsigned char b = rgba[i];
        rgba[i] = rgba[i + 2];
        rgba[i + 2] = b;
    }
    set_cursor(rgba, w, h, r->r.x, r->r.y, "alpha");
    free(rgba);
    return TRUE;
}

static int alpha_cursor_encodings[] = { ENCODING_ALPHA_CURSOR, 0 };
static rfbClientProtocolExtension alpha_cursor_ext = {
    .encodings = alpha_cursor_encodings, .handleEncoding = alpha_cursor };

static void update(rfbClient *cl, int x, int y, int w, int h)
{
    render_update(cl->frameBuffer, x, y, w, h);
    dirty = 1;
    st.rects++;
    st.mpx += (double)w * h / 1e6;
}

static void update_done(rfbClient *cl)
{
    (void)cl;
    Uint64 now = SDL_GetTicksNS();
    st.ups++;
    if (st.last_up && now - st.last_up > st.gap_max) st.gap_max = now - st.last_up;
    st.last_up = now;
    if (st.ptr_t) {
        Uint64 l = now - st.ptr_t;
        st.lat_sum += l; st.lat_n++;
        if (l > st.lat_max) st.lat_max = l;
        st.ptr_t = 0;
    }
}

static void present(void)
{
    if (!dirty) return;
    int pw, ph;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    enum filter f = flt;
    if (dst.w == gw && dst.h == gh)
        f = FILTER_NEAREST;   /* exact 1x: copy (ewa_lanczos is not interpolating, would blur) */
    else if (dst.w < gw && (flt == FILTER_NEAREST || flt == FILTER_SHARP))
        f = FILTER_BILINEAR;   /* below 1x nearest drops pixels, sharp is upscale-only */
    render_draw(f, dst.x, dst.y, dst.w, dst.h, pw, ph);
    int cx = view_only ? gcx : px, cy = view_only ? gcy : py;
    if (cur_w && (view_only ? gc_known : mouse_in)) {   /* on the guest pixel grid, where the guest would draw it */
        double sx = (double)dst.w / gw, sy = (double)dst.h / gh;
        int x0 = (int)(dst.x + (cx - cur_hx) * sx + 0.5), x1 = (int)(dst.x + (cx - cur_hx + cur_w) * sx + 0.5);
        int y0 = (int)(dst.y + (cy - cur_hy) * sy + 0.5), y1 = (int)(dst.y + (cy - cur_hy + cur_h) * sy + 0.5);
        int exact = dst.w % gw == 0 && dst.h % gh == 0;
        render_cursor_draw(x0, y0, x1 - x0, y1 - y0, ph, !exact);
    }
    SDL_GL_SwapWindow(win);
    dirty = 0;
    st.frames++;
}

/* window coordinates -> guest pixels */
static void pointer(rfbClient *cl, float wx, float wy)
{
    int ww, wh, pw, ph;
    SDL_GetWindowSize(win, &ww, &wh);
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    double dx = (double)wx * pw / ww, dy = (double)wy * ph / wh;
    int x = (int)((dx - dst.x) * gw / dst.w), y = (int)((dy - dst.y) * gh / dst.h);
    x = x < 0 ? 0 : x >= cl->width ? cl->width - 1 : x;
    y = y < 0 ? 0 : y >= cl->height ? cl->height - 1 : y;
    if (cur_w && (x != px || y != py || !mouse_in)) dirty = 1;
    px = x; py = y;
    mouse_in = 1;
    SendPointerEvent(cl, px, py, buttons);
    st.ptrs++;
    if (!st.ptr_t) st.ptr_t = SDL_GetTicksNS();
}

static int button_mask(int b)
{
    switch (b) {
    case SDL_BUTTON_LEFT: return rfbButton1Mask;
    case SDL_BUTTON_MIDDLE: return rfbButton2Mask;
    case SDL_BUTTON_RIGHT: return rfbButton3Mask;
    default: return 0;
    }
}

static void wheel(rfbClient *cl, int mask, int n)
{
    for (int i = 0; i < n; i++) {
        SendPointerEvent(cl, px, py, buttons | mask);
        SendPointerEvent(cl, px, py, buttons);
    }
}

static void set_grab(int on)
{
    grabbed = on;
    SDL_SetWindowKeyboardGrab(win, on);
    set_title();
}

/* The release chord: Ctrl, Alt and Super all down (Shift either way). */
static int release_chord(SDL_Keymod mod)
{
    return (mod & SDL_KMOD_CTRL) && (mod & SDL_KMOD_ALT) && (mod & SDL_KMOD_GUI);
}

/* Tell the guest every modifier is up, so none stays held once the compositor has the keys. */
static void release_modifiers(rfbClient *cl)
{
    static const SDL_Scancode mods[] = {
        SDL_SCANCODE_LCTRL, SDL_SCANCODE_RCTRL, SDL_SCANCODE_LALT, SDL_SCANCODE_RALT,
        SDL_SCANCODE_LGUI, SDL_SCANCODE_RGUI, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RSHIFT,
    };
    for (size_t i = 0; i < sizeof mods / sizeof *mods; i++)
        SendExtendedKeyEvent(cl, 0, qnum(mods[i]), FALSE);
}

/* -r: once the window has settled, ask for a guest the size of the drawable */
static void remote_resize_tick(rfbClient *cl)
{
    if (!rr_t || SDL_GetTicksNS() - rr_t < RR_SETTLE_NS) return;
    rr_t = 0;
    if (!cl->screen.width) {   /* the server never sent ExtendedDesktopSize: it can't resize */
        if (verbose) fprintf(stderr, "sdlvnc: server can't resize its screen, scaling\n");
        return;
    }
    int pw, ph;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    if ((pw == gw && ph == gh) || (pw == rr_w && ph == rr_h)) return;
    rr_w = pw; rr_h = ph;
    fprintf(stderr, "sdlvnc: asking the server for %dx%d\n", pw, ph);
    SendExtDesktopSize(cl, pw, ph);
}

/* returns 0 to quit */
static int handle(rfbClient *cl, SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_QUIT:
        return 0;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        if (remote_resize && e->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) rr_t = SDL_GetTicksNS();
        layout(0);
        dirty = 1;
        present();
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (grabbed) set_grab(0);   /* taken again by the next click */
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        mouse_in = 0;
        dirty = 1;
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (view_only) break;
        pointer(cl, e->motion.x, e->motion.y);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (view_only) break;
        /* Grab on a click, not on focus: with focus-follows-mouse, grabbing on focus took the
         * compositor's Super+drag away the moment the pointer crossed the window. */
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && !grabbed &&
            (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS))
            set_grab(1);
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) buttons |= button_mask(e->button.button);
        else buttons &= ~button_mask(e->button.button);
        pointer(cl, e->button.x, e->button.y);
        break;
    case SDL_EVENT_MOUSE_WHEEL: {
        if (view_only) break;
        int y = e->wheel.integer_y, x = e->wheel.integer_x;
        if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) { y = -y; x = -x; }
        if (y > 0) wheel(cl, rfbButton4Mask, y);
        if (y < 0) wheel(cl, rfbButton5Mask, -y);
        if (x > 0) wheel(cl, 0x40, x);   /* button 7: right */
        if (x < 0) wheel(cl, 0x20, -x);  /* button 6: left */
        break;
    }
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        SDL_KeyboardEvent *k = &e->key;
        if (k->scancode == SDL_SCANCODE_1 && (k->mod & SDL_KMOD_CTRL) && (k->mod & SDL_KMOD_ALT)) {
            if (e->type == SDL_EVENT_KEY_DOWN && !k->repeat) {
                if (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) SDL_SetWindowFullscreen(win, false);
                size_window_1x();
            }
            break;
        }
        if (grabbed && e->type == SDL_EVENT_KEY_DOWN && release_chord(k->mod)) {
            release_modifiers(cl);
            set_grab(0);
            break;
        }
        if (k->scancode == SDL_SCANCODE_F && (k->mod & SDL_KMOD_CTRL) && (k->mod & SDL_KMOD_ALT)) {
            if (e->type == SDL_EVENT_KEY_DOWN && !k->repeat) {
                flt = (flt + 1) % FILTER_COUNT;
                log_state("filter");
                set_title();
                dirty = 1;
            }
            break;
        }
        if (view_only) break;
        uint32_t code = qnum(k->scancode);
        if (!code) break;
        uint32_t sym = (k->key > 0 && k->key < 0x100) ? k->key : 0;
        if (!SendExtendedKeyEvent(cl, sym, code, e->type == SDL_EVENT_KEY_DOWN) && sym)
            SendKeyEvent(cl, sym, e->type == SDL_EVENT_KEY_DOWN);
        break;
    }
    }
    return 1;
}

int main(int argc, char **argv)
{
    /* before SDL_Init; an environment variable of the same name wins */
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland");

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    atexit(SDL_Quit);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);

    const char *host = "127.0.0.1";
    int port = 5901;
    char *hostbuf = NULL;
    const char *encodings = NULL;
    static const char usage[] =
        "usage: sdlvnc [-v] [-n] [-r] [-f filter] [-e encodings] [host] [port]\n"
        "       sdlvnc [-v] [-n] [-r] [-f filter] [-e encodings] host:port\n"
        "  host, port   default 127.0.0.1 5901; port is a TCP port\n"
        "  -f filter    nearest (default), sharp, bilinear, bicubic, lanczos3, ewa_lanczos\n"
        "  -e encodings libvncclient encodings, e.g. raw or \"tight zrle raw\";\n"
        "               default raw on 127.0.0.1/localhost/::1, libvncclient's (tight first) elsewhere\n"
        "  -n           view only: send no keyboard or mouse input\n"
        "  -r           remote resize: resizing the window resizes the remote screen, if the server can\n"
        "  -v           print update/frame/pointer stats once a second\n"
        "keys: Ctrl+Alt+F filter, Ctrl+Alt+1 back to 1x; a click grabs the keyboard, Ctrl+Alt+Super releases it\n";
    static const struct option longopts[] = {
        { "encodings", required_argument, 0, 'e' },
        { "filter", required_argument, 0, 'f' },
        { "help", no_argument, 0, 'h' },
        { "remote-resize", no_argument, 0, 'r' },
        { "verbose", no_argument, 0, 'v' },
        { "view-only", no_argument, 0, 'n' },
        { 0, 0, 0, 0 } };
    int c;
    while ((c = getopt_long(argc, argv, "e:f:hnrv", longopts, NULL)) != -1) {
        switch (c) {
        case 'f': {
            int i = 0;
            while (i < FILTER_COUNT && strcmp(optarg, filter_names[i])) i++;
            if (i == FILTER_COUNT) { fprintf(stderr, "sdlvnc: unknown filter '%s'\n%s", optarg, usage); return 1; }
            flt = i;
            break;
        }
        case 'e': encodings = optarg; break;
        case 'h': fputs(usage, stdout); return 0;
        case 'n': view_only = 1; break;
        case 'r': remote_resize = 1; break;
        case 'v': verbose = 1; break;
        default: fputs(usage, stderr); return 1;
        }
    }
    argc -= optind - 1;   /* positionals now at argv[1..] */
    argv += optind - 1;
    if (argc > 3) { fputs(usage, stderr); return 1; }
    if (argc >= 2) {
        char *colon = strrchr(argv[1], ':');
        if (colon && argc == 2 && strchr(argv[1], ':') == colon) {   /* host:port, not IPv6 */
            hostbuf = strndup(argv[1], colon - argv[1]);
            host = hostbuf;
            port = atoi(colon + 1);
        } else {
            host = argv[1];
        }
    }
    if (argc == 3) port = atoi(argv[2]);
    if (port <= 0 || port > 65535) { fprintf(stderr, "sdlvnc: bad port\n"); return 1; }
    fprintf(stderr, "sdlvnc: connecting to %s port %d, filter %s%s\n", host, port, filter_names[flt],
            view_only ? ", view only" : "");

    rfbClientRegisterExtension(&alpha_cursor_ext);   /* before the encodings are sent */
    rfbClient *cl = rfbGetClient(8, 3, 4);
    free(cl->serverHost);
    cl->serverHost = strdup(host);
    cl->serverPort = port;
    free(hostbuf);
    argc = 1;   /* host/port already set; rfbInitClient must not parse them again */
    cl->MallocFrameBuffer = resize;
    cl->canHandleNewFBSize = TRUE;
    cl->GotFrameBufferUpdate = update;
    cl->FinishedFrameBufferUpdate = update_done;
    cl->GotCursorShape = cursor_shape;
    cl->HandleCursorPos = cursor_pos;
    /* shared: QEMU (share=allow-exclusive, its default) then keeps the other clients connected */
    cl->appData.shareDesktop = TRUE;
    cl->appData.useRemoteCursor = TRUE;   /* guests with a hardware cursor: shape comes separately */
    /* On loopback, compression only costs: a 4K Reims guest dragging a window got ~16 updates/s
     * with tight and ~29 with raw (QEMU compresses on its side). */
    if (!encodings && (!strcmp(cl->serverHost, "127.0.0.1") || !strcmp(cl->serverHost, "localhost") || !strcmp(cl->serverHost, "::1")))
        encodings = "raw";
    if (encodings) cl->appData.encodingsString = encodings;
    if (!rfbInitClient(cl, &argc, argv))
        return 1;   /* rfbInitClient freed cl */

    SDL_Event e;
    for (;;) {
        while (SDL_PollEvent(&e))
            if (!handle(cl, &e)) goto out;
        int n = WaitForMessage(cl, 5000);   /* microseconds */
        if (n < 0) break;
        if (n > 0 && !HandleRFBServerMessage(cl)) break;
        if (remote_resize) remote_resize_tick(cl);
        present();
        stats_tick();
    }
out:
    rfbClientCleanup(cl);
    return 0;
}
