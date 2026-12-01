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
 * Drawn with OpenGL ES 3 (render.c). Ctrl+Alt+F cycles the upscaling filter (nearest,
 * bilinear, bicubic, lanczos3, fsr); Ctrl+Alt+S cycles FSR's sharpening strength.
 *
 * Keys go as raw PC scancodes (QEMU extended key events): layout-independent; on a macOS
 * guest Super = Cmd, Alt = Option. Ctrl+Alt+G toggles a keyboard grab (inhibits the
 * compositor's shortcuts). Pointer is absolute, no mouse grab; the host cursor is hidden
 * over the window, the remote side draws its own.
 *
 * Usage: sdlvnc [-f filter] [-s stops] [host] [port]  or  ... host:port
 *        (default 127.0.0.1 5901, filter nearest, sharpen 0.25)
 * The port is a TCP port, always (not a VNC display number).
 */
#include <SDL3/SDL.h>
#include <rfb/rfbclient.h>
#include "render.h"
#include <stdlib.h>
#include <string.h>
#include <getopt.h>

static SDL_Window *win;
static SDL_GLContext ctx;
static enum filter flt = FILTER_NEAREST;
static const float sharp_stops[] = { 0.0f, 0.25f, 0.5f, 1.0f, 2.0f };   /* 0 = strongest */
static float sharp = 0.25f;   /* current FSR sharpening, in stops */
static int buttons, px, py, grabbed;
static int gw, gh;          /* guest framebuffer size */
static SDL_Rect dst;        /* where the guest lands, in drawable pixels */
static char name[256] = "sdlvnc";
static double fit;          /* exact scale factor of the limiting side */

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
    if (flt == FILTER_NEAREST)
        note = f < 1.0 ? ", below 1x: bilinear" : ", nearest: uneven pixels";
    snprintf(buf, n, "%.3fx%s", f, note);
}

static void set_title(void)
{
    char t[512], sc[64], fl[64];
    describe_scale(sc, sizeof sc);
    if (flt == FILTER_FSR) snprintf(fl, sizeof fl, "fsr, sharpen -%.2g stops", sharp);
    else snprintf(fl, sizeof fl, "%s", filter_names[flt]);
    snprintf(t, sizeof t, "%s [%s, %s]%s", name, sc, fl, grabbed ? " [keyboard grabbed: Ctrl+Alt+G]" : "");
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
    if (flt == FILTER_FSR) fprintf(stderr, ", sharpen -%.2g stops", sharp);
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
        SDL_HideCursor();   /* only over our window; macOS draws its own */
        ctx = SDL_GL_CreateContext(win);
        if (!ctx) { rfbClientErr("GL context: %s\n", SDL_GetError()); return FALSE; }
        SDL_GL_SetSwapInterval(1);
        if (!render_init()) return FALSE;
    }
    size_window_1x();
    render_guest_size(w, h);

    layout(1);
    return TRUE;
}

static int dirty;

static void update(rfbClient *cl, int x, int y, int w, int h)
{
    render_update(cl->frameBuffer, x, y, w, h);
    dirty = 1;
}

static void present(void)
{
    if (!dirty) return;
    int pw, ph;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    /* below 1x, nearest would drop pixels: shrink with bilinear instead */
    enum filter f = (dst.w < gw && flt == FILTER_NEAREST) ? FILTER_BILINEAR : flt;
    render_draw(f, sharp, dst.x, dst.y, dst.w, dst.h, pw, ph);
    SDL_GL_SwapWindow(win);
    dirty = 0;
}

/* window coordinates -> guest pixels */
static void pointer(rfbClient *cl, float wx, float wy)
{
    int ww, wh, pw, ph;
    SDL_GetWindowSize(win, &ww, &wh);
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    double dx = (double)wx * pw / ww, dy = (double)wy * ph / wh;
    int x = (int)((dx - dst.x) * gw / dst.w), y = (int)((dy - dst.y) * gh / dst.h);
    px = x < 0 ? 0 : x >= cl->width ? cl->width - 1 : x;
    py = y < 0 ? 0 : y >= cl->height ? cl->height - 1 : y;
    SendPointerEvent(cl, px, py, buttons);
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

/* returns 0 to quit */
static int handle(rfbClient *cl, SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_QUIT:
        return 0;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        layout(0);
        dirty = 1;
        present();
        break;
    case SDL_EVENT_MOUSE_MOTION:
        pointer(cl, e->motion.x, e->motion.y);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) buttons |= button_mask(e->button.button);
        else buttons &= ~button_mask(e->button.button);
        pointer(cl, e->button.x, e->button.y);
        break;
    case SDL_EVENT_MOUSE_WHEEL: {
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
        if (k->scancode == SDL_SCANCODE_G && (k->mod & SDL_KMOD_CTRL) && (k->mod & SDL_KMOD_ALT)) {
            if (e->type == SDL_EVENT_KEY_DOWN && !k->repeat) set_grab(!grabbed);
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
        if (k->scancode == SDL_SCANCODE_S && (k->mod & SDL_KMOD_CTRL) && (k->mod & SDL_KMOD_ALT)) {
            if (e->type == SDL_EVENT_KEY_DOWN && !k->repeat) {
                /* next preset above the current value, wrapping to the strongest */
                int n = sizeof sharp_stops / sizeof *sharp_stops, i = 0;
                while (i < n && sharp_stops[i] <= sharp + 1e-4f) i++;
                sharp = sharp_stops[i < n ? i : 0];
                fprintf(stderr, "sdlvnc: fsr sharpen -%.2g stops (0 = strongest)%s\n",
                        sharp, flt == FILTER_FSR ? "" : " (only used by fsr)");
                set_title();
                dirty = 1;
            }
            break;
        }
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
    static const char usage[] =
        "usage: sdlvnc [-f filter] [-s stops] [host] [port]\n"
        "       sdlvnc [-f filter] [-s stops] host:port\n"
        "  host, port   default 127.0.0.1 5901; port is a TCP port\n"
        "  -f filter    nearest (default), bilinear, bicubic, lanczos3, fsr\n"
        "  -s stops     fsr sharpening, 0 = strongest .. 2 (default 0.25)\n"
        "keys: Ctrl+Alt+F filter, Ctrl+Alt+S sharpening, Ctrl+Alt+G keyboard grab\n";
    static const struct option longopts[] = {
        { "filter", required_argument, 0, 'f' },
        { "sharpen", required_argument, 0, 's' },
        { "help", no_argument, 0, 'h' },
        { 0, 0, 0, 0 } };
    int c;
    while ((c = getopt_long(argc, argv, "f:s:h", longopts, NULL)) != -1) {
        switch (c) {
        case 'f': {
            int i = 0;
            while (i < FILTER_COUNT && strcmp(optarg, filter_names[i])) i++;
            if (i == FILTER_COUNT) { fprintf(stderr, "sdlvnc: unknown filter '%s'\n%s", optarg, usage); return 1; }
            flt = i;
            break;
        }
        case 's': {
            char *end;
            sharp = strtof(optarg, &end);
            if (*end || sharp < 0.0f || sharp > 2.0f) { fprintf(stderr, "sdlvnc: -s takes 0 to 2\n"); return 1; }
            break;
        }
        case 'h': fputs(usage, stdout); return 0;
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
    fprintf(stderr, "sdlvnc: connecting to %s port %d, filter %s", host, port, filter_names[flt]);
    if (flt == FILTER_FSR) fprintf(stderr, ", sharpen -%.2g stops", sharp);
    fprintf(stderr, "\n");

    rfbClient *cl = rfbGetClient(8, 3, 4);
    free(cl->serverHost);
    cl->serverHost = strdup(host);
    cl->serverPort = port;
    free(hostbuf);
    argc = 1;   /* host/port already set; rfbInitClient must not parse them again */
    cl->MallocFrameBuffer = resize;
    cl->canHandleNewFBSize = TRUE;
    cl->GotFrameBufferUpdate = update;
    if (!rfbInitClient(cl, &argc, argv))
        return 1;   /* rfbInitClient freed cl */

    SDL_Event e;
    for (;;) {
        while (SDL_PollEvent(&e))
            if (!handle(cl, &e)) goto out;
        int n = WaitForMessage(cl, 5000);   /* microseconds */
        if (n < 0) break;
        if (n > 0 && !HandleRFBServerMessage(cl)) break;
        present();
    }
out:
    rfbClientCleanup(cl);
    return 0;
}
