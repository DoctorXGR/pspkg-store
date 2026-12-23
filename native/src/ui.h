#pragma once
#include <stdint.h>
#include <stddef.h>

/* text styles */
enum {
    F_TINY = 0,   /* 15 regular  - uppercase labels, chips */
    F_SMALL = 1,  /* 17 regular  - captions */
    F_SM = 2,     /* 20 regular  - body small, hints */
    F_BODY = 3,   /* 24 regular  - library rows */
    F_MED = 4,    /* 22 medium   - buttons, tabs, brand */
    F_TITLE = 5,  /* 28 semibold - section titles */
    F_H1 = 6,     /* 48 semibold - page headings */
    F_LIGHT = 7,  /* 60 light    - placeholder initials */
    F_HERO = 8,   /* 64 semibold - hero */
    F_STYLES
};

/* colors are 0xAARRGGBB */
int  ui_init(void);
void ui_shutdown(void);
int  ui_ok(void);

void ui_begin(void);
void ui_end(void);

/* primitives */
void ui_rect(int x, int y, int w, int h, uint32_t argb);
void ui_gradient_v(int x, int y, int w, int h, uint32_t top, uint32_t bottom);
void ui_gradient_h(int x, int y, int w, int h, uint32_t left, uint32_t right);
void ui_round_rect(int x, int y, int w, int h, int r, uint32_t argb);
void ui_round_rect_grad(int x, int y, int w, int h, int r, uint32_t top, uint32_t bottom);
void ui_round_rect_outline(int x, int y, int w, int h, int r, int thick, uint32_t argb);
void ui_line(float x1, float y1, float x2, float y2, float thick, uint32_t argb);
void ui_circle(float cx, float cy, float r, uint32_t argb);
void ui_ring(float cx, float cy, float r, float thick, uint32_t argb);

/* text */
void ui_text(int style, int x, int y, const char* text, uint32_t argb);
int  ui_text_w(int style, const char* text);
int  ui_text_h(int style);
void ui_text_right(int style, int xr, int y, const char* text, uint32_t argb);
void ui_text_center(int style, int cx, int y, const char* text, uint32_t argb);
void ui_text_clip(int style, int x, int y, int maxw, const char* text, uint32_t argb);
void ui_text_right_clip(int style, int xr, int y, int maxw, const char* text, uint32_t argb);
/* draws wrapped text; returns the height used */
int  ui_text_wrap(int style, int x, int y, int maxw, int maxlines, const char* text, uint32_t argb);
int  ui_text_wrap_h(int style, int maxw, int maxlines, const char* text);

/* images (called from the main thread only) */
void* ui_img_load(const void* data, size_t len, int* w, int* h);
void  ui_img_free(void* tex);
void  ui_img_draw(void* tex, int x, int y, int w, int h);
/* draws the image filling x,y,w,h (centre-cropped, keeps aspect ratio) */
void  ui_img_draw_cover(void* tex, int tw, int th, int x, int y, int w, int h);
/* same, blended at alpha 0..255 (used for the ambient backdrop) */
void  ui_img_draw_cover_alpha(void* tex, int tw, int th, int x, int y, int w, int h, int alpha);
/* draws the image filling x,y,w,h anchored horizontally (0..1) */
void  ui_img_draw_cover_anchor(void* tex, int tw, int th, int x, int y, int w, int h, float anchor_x);
