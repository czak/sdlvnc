#pragma once

enum filter { FILTER_NEAREST, FILTER_SHARP, FILTER_BILINEAR, FILTER_BICUBIC, FILTER_LANCZOS3, FILTER_EWA,
              FILTER_COUNT };
extern const char *filter_names[FILTER_COUNT];

int render_init(void);                      /* needs a current GL ES 3 context; 0 on failure */
void render_guest_size(int w, int h);       /* (re)allocate the guest texture */
void render_update(const unsigned char *fb, int x, int y, int w, int h);   /* RGBX rows, gw wide */
void render_draw(enum filter f, int dx, int dy, int dw, int dh, int pw, int ph);
