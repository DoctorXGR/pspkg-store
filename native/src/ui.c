#include "ui.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_image.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fonts.h"

void logmsg(const char* fmt, ...);

static SDL_Window* g_win;
static SDL_Renderer* g_ren;
static TTF_Font* g_font[F_STYLES];
static int g_ready;

/* ---- text texture cache ---- */
#define CACHE_N 768
typedef struct {
    int style;
    uint32_t color;
    char text[240];
    SDL_Texture* tex;
    int w, h;
} tcache_t;
static tcache_t g_cache[CACHE_N];
static int g_cache_n;

static uint32_t c_rgb(uint32_t c) { return c & 0xFFFFFF; }

static TTF_Font* mkfont(const unsigned char* data, unsigned int len, int px) {
    SDL_RWops* rw = SDL_RWFromConstMem(data, (int)len);
    if (!rw) return NULL;
    return TTF_OpenFontRW(rw, 1, px);
}

int ui_ok(void) { return g_ready; }

int ui_init(void) {
    logmsg("ui: SDL_Init(0)");
    if (SDL_Init(0) != 0) {
        logmsg("ui: SDL_Init(0) failed: %s", SDL_GetError());
        return -1;
    }
    if (SDL_InitSubSystem(SDL_INIT_EVENTS) != 0) logmsg("ui: events failed: %s", SDL_GetError());
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        logmsg("ui: video failed: %s", SDL_GetError());
        return -1;
    }
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) logmsg("ui: gamecontroller failed: %s", SDL_GetError());
    g_win = SDL_CreateWindow("Pspkg Store", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1920, 1080,
                             SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_SHOWN);
    if (!g_win) {
        logmsg("ui: SDL_CreateWindow failed: %s", SDL_GetError());
        return -1;
    }
    /* NOTE: do not touch SDL_GetWindowSurface() before the renderer exists - the
       software renderer creates the window framebuffer itself, and SDL refuses
       to make a renderer once a surface is already attached to the window. */
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) {
        logmsg("ui: renderer pass 1 failed: %s", SDL_GetError());
        g_ren = SDL_CreateRenderer(g_win, -1, 0);
    }
    if (!g_ren) {
        logmsg("ui: SDL_CreateRenderer failed: %s", SDL_GetError());
        return -1;
    }
    {
        SDL_RendererInfo ri;
        if (SDL_GetRendererInfo(g_ren, &ri) == 0) logmsg("ui: renderer '%s' flags=0x%x", ri.name, ri.flags);
    }
    SDL_RenderSetLogicalSize(g_ren, 1920, 1080);
    SDL_SetRenderDrawBlendMode(g_ren, SDL_BLENDMODE_BLEND);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    if (TTF_Init() != 0) {
        logmsg("ui: TTF_Init failed: %s", TTF_GetError());
        return -1;
    }
    g_font[F_TINY] = mkfont(font_regular_ttf, font_regular_ttf_len, 15);
    g_font[F_SMALL] = mkfont(font_regular_ttf, font_regular_ttf_len, 17);
    g_font[F_SM] = mkfont(font_regular_ttf, font_regular_ttf_len, 20);
    g_font[F_BODY] = mkfont(font_regular_ttf, font_regular_ttf_len, 24);
    g_font[F_MED] = mkfont(font_medium_ttf, font_medium_ttf_len, 22);
    g_font[F_TITLE] = mkfont(font_semibold_ttf, font_semibold_ttf_len, 28);
    g_font[F_H1] = mkfont(font_semibold_ttf, font_semibold_ttf_len, 48);
    g_font[F_LIGHT] = mkfont(font_light_ttf, font_light_ttf_len, 60);
    g_font[F_HERO] = mkfont(font_semibold_ttf, font_semibold_ttf_len, 64);
    if (!g_font[F_BODY] || !g_font[F_H1]) {
        logmsg("ui: font load failed: %s", TTF_GetError());
        return -1;
    }
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG | IMG_INIT_WEBP);
    g_ready = 1;
    logmsg("ui: ready");
    return 0;
}

void ui_shutdown(void) {
    if (g_ren) {
        for (int i = 0; i < g_cache_n; i++)
            if (g_cache[i].tex) SDL_DestroyTexture(g_cache[i].tex);
        g_cache_n = 0;
    }
    for (int i = 0; i < F_STYLES; i++)
        if (g_font[i]) TTF_CloseFont(g_font[i]);
    if (TTF_WasInit()) TTF_Quit();
    if (g_ren) SDL_DestroyRenderer(g_ren);
    if (g_win) SDL_DestroyWindow(g_win);
    SDL_Quit();
}

void ui_begin(void) {
    if (!g_ready) return;
    SDL_SetRenderDrawColor(g_ren, 6, 10, 8, 255);
    SDL_RenderClear(g_ren);
}

void ui_end(void) {
    if (g_ready) SDL_RenderPresent(g_ren);
}

/* ------------------------------------------------------------------ primitives */

static void set_color(uint32_t argb) {
    SDL_SetRenderDrawColor(g_ren, (Uint8)((argb >> 16) & 255), (Uint8)((argb >> 8) & 255), (Uint8)(argb & 255),
                           (Uint8)((argb >> 24) & 255));
}

void ui_rect(int x, int y, int w, int h, uint32_t argb) {
    if (!g_ready || w <= 0 || h <= 0) return;
    set_color(argb);
    SDL_Rect r = {x, y, w, h};
    SDL_RenderFillRect(g_ren, &r);
}

static uint32_t lerp_color(uint32_t a, uint32_t b, double t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    uint32_t out = 0;
    for (int shift = 0; shift <= 24; shift += 8) {
        int ca = (int)((a >> shift) & 255);
        int cb = (int)((b >> shift) & 255);
        int cc = (int)(ca + (cb - ca) * t + 0.5);
        out |= (uint32_t)(cc & 255) << shift;
    }
    return out;
}

void ui_gradient_v(int x, int y, int w, int h, uint32_t top, uint32_t bottom) {
    if (!g_ready || w <= 0 || h <= 0) return;
    int steps = h < 72 ? h : 72;
    if (steps < 1) steps = 1;
    for (int i = 0; i < steps; i++) {
        int y0 = y + (int)((long long)h * i / steps);
        int y1 = y + (int)((long long)h * (i + 1) / steps);
        double t = steps > 1 ? (double)i / (double)(steps - 1) : 0.0;
        uint32_t c = lerp_color(top, bottom, t);
        ui_rect(x, y0, w, y1 - y0, c);
    }
}

void ui_gradient_h(int x, int y, int w, int h, uint32_t left, uint32_t right) {
    if (!g_ready || w <= 0 || h <= 0) return;
    int steps = w < 72 ? w : 72;
    if (steps < 1) steps = 1;
    for (int i = 0; i < steps; i++) {
        int x0 = x + (int)((long long)w * i / steps);
        int x1 = x + (int)((long long)w * (i + 1) / steps);
        double t = steps > 1 ? (double)i / (double)(steps - 1) : 0.0;
        uint32_t c = lerp_color(left, right, t);
        ui_rect(x0, y, x1 - x0, h, c);
    }
}

/* horizontal inset of a rounded rect at row y (0..h-1) */
static float rr_inset(int w, int h, float r, int y) {
    if (r <= 0) return 0.0f;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;
    float dy;
    if (y < r) dy = r - (float)y - 0.5f;
    else if (y >= h - r) dy = (float)y - (float)(h - r) + 0.5f;
    else return 0.0f;
    float d2 = r * r - dy * dy;
    if (d2 < 0) d2 = 0;
    return r - sqrtf(d2);
}

void ui_round_rect(int x, int y, int w, int h, int r, uint32_t argb) {
    if (!g_ready || w <= 0 || h <= 0) return;
    set_color(argb);
    if (r <= 0 || r * 2 > w || r * 2 > h) {
        SDL_Rect rc = {x, y, w, h};
        SDL_RenderFillRect(g_ren, &rc);
        return;
    }
    int rr = r;
    for (int yy = 0; yy < rr; yy++) {
        int in = (int)rr_inset(w, h, (float)rr, yy);
        if (in * 2 >= w) continue;
        SDL_Rect rc = {x + in, y + yy, w - in * 2, 1};
        SDL_RenderFillRect(g_ren, &rc);
    }
    SDL_Rect mid = {x, y + rr, w, h - rr * 2};
    if (mid.h > 0) SDL_RenderFillRect(g_ren, &mid);
    for (int yy = h - rr; yy < h; yy++) {
        int in = (int)rr_inset(w, h, (float)rr, yy);
        if (in * 2 >= w) continue;
        SDL_Rect rc = {x + in, y + yy, w - in * 2, 1};
        SDL_RenderFillRect(g_ren, &rc);
    }
}

void ui_round_rect_grad(int x, int y, int w, int h, int r, uint32_t top, uint32_t bottom) {
    if (!g_ready || w <= 0 || h <= 0) return;
    if (r <= 0 || r * 2 > w || r * 2 > h) {
        ui_gradient_v(x, y, w, h, top, bottom);
        return;
    }
    for (int yy = 0; yy < h; yy++) {
        int in = (int)rr_inset(w, h, (float)r, yy);
        if (in * 2 >= w) continue;
        double t = h > 1 ? (double)yy / (double)(h - 1) : 0.0;
        set_color(lerp_color(top, bottom, t));
        SDL_Rect rc = {x + in, y + yy, w - in * 2, 1};
        SDL_RenderFillRect(g_ren, &rc);
    }
}

void ui_round_rect_outline(int x, int y, int w, int h, int r, int thick, uint32_t argb) {
    if (!g_ready || w <= 0 || h <= 0 || thick <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (thick * 2 > w) thick = w / 2;
    if (thick * 2 > h) thick = h / 2;
    if (thick <= 0) return;
    set_color(argb);
    /* middle straight sides */
    if (h - 2 * r > 0) {
        SDL_Rect l = {x, y + r, thick, h - 2 * r};
        SDL_Rect rt = {x + w - thick, y + r, thick, h - 2 * r};
        SDL_RenderFillRect(g_ren, &l);
        SDL_RenderFillRect(g_ren, &rt);
        if (r == 0) {
            SDL_Rect t = {x, y, w, thick};
            SDL_Rect b = {x, y + h - thick, w, thick};
            SDL_RenderFillRect(g_ren, &t);
            SDL_RenderFillRect(g_ren, &b);
        }
    }
    if (r == 0) return;
    int iw = w - 2 * thick, ih = h - 2 * thick, ir = r - thick;
    if (ir < 0) ir = 0;
    for (int yy = 0; yy < r; yy++) {
        float oi = rr_inset(w, h, (float)r, yy);
        int ol = (int)oi, orr = w - (int)oi;
        int in_l = orr, in_r = ol;
        int iy = yy - thick;
        if (iw > 0 && ih > 0 && iy >= 0 && iy < ih) {
            float ii = rr_inset(iw, ih, (float)ir, iy);
            in_l = thick + (int)ii;
            in_r = w - thick - (int)ii;
        }
        if (in_l > ol) {
            SDL_Rect rc = {x + ol, y + yy, in_l - ol, 1};
            SDL_RenderFillRect(g_ren, &rc);
        }
        if (in_r < orr) {
            SDL_Rect rc = {x + in_r, y + yy, orr - in_r, 1};
            SDL_RenderFillRect(g_ren, &rc);
        }
        int by = h - 1 - yy;
        if (by != yy) {
            float boi = rr_inset(w, h, (float)r, by);
            int bol = (int)boi, borr = w - (int)boi;
            int bin_l = borr, bin_r = bol;
            int biy = by - thick;
            if (iw > 0 && ih > 0 && biy >= 0 && biy < ih) {
                float bii = rr_inset(iw, ih, (float)ir, biy);
                bin_l = thick + (int)bii;
                bin_r = w - thick - (int)bii;
            }
            if (bin_l > bol) {
                SDL_Rect rc = {x + bol, y + by, bin_l - bol, 1};
                SDL_RenderFillRect(g_ren, &rc);
            }
            if (bin_r < borr) {
                SDL_Rect rc = {x + bin_r, y + by, borr - bin_r, 1};
                SDL_RenderFillRect(g_ren, &rc);
            }
        }
    }
}

void ui_line(float x1, float y1, float x2, float y2, float thick, uint32_t argb) {
    if (!g_ready || thick <= 0) return;
    set_color(argb);
    float dx = x2 - x1, dy = y2 - y1;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.001f) {
        SDL_Rect rc = {(int)(x1 - thick * 0.5f), (int)(y1 - thick * 0.5f), (int)ceilf(thick), (int)ceilf(thick)};
        SDL_RenderFillRect(g_ren, &rc);
        return;
    }
    float nx = -dy / len, ny = dx / len;
    int lines = (int)ceilf(thick);
    if (lines < 1) lines = 1;
    if (lines > 16) lines = 16;
    for (int i = 0; i < lines; i++) {
        float off = ((float)i - (float)(lines - 1) * 0.5f) * (thick / (float)lines);
        SDL_RenderDrawLine(g_ren, (int)lroundf(x1 + nx * off), (int)lroundf(y1 + ny * off),
                           (int)lroundf(x2 + nx * off), (int)lroundf(y2 + ny * off));
    }
}

void ui_circle(float cx, float cy, float r, uint32_t argb) {
    if (!g_ready || r <= 0) return;
    set_color(argb);
    int ir = (int)ceilf(r);
    for (int dy = -ir; dy <= ir; dy++) {
        float d2 = r * r - (float)dy * (float)dy;
        if (d2 < 0) continue;
        float half = sqrtf(d2);
        int x0 = (int)floorf(cx - half + 0.5f);
        int x1 = (int)ceilf(cx + half - 0.5f);
        if (x1 <= x0) continue;
        SDL_Rect rc = {x0, (int)lroundf(cy) + dy, x1 - x0, 1};
        SDL_RenderFillRect(g_ren, &rc);
    }
}

void ui_ring(float cx, float cy, float r, float thick, uint32_t argb) {
    if (!g_ready || r <= 0 || thick <= 0) return;
    set_color(argb);
    float inner = r - thick;
    if (inner < 0) inner = 0;
    int ir = (int)ceilf(r);
    for (int dy = -ir; dy <= ir; dy++) {
        float yo = r * r - (float)dy * (float)dy;
        if (yo < 0) continue;
        float ho = sqrtf(yo);
        float hi = 0;
        if (dy >= -inner && dy <= inner) {
            float yi = inner * inner - (float)dy * (float)dy;
            if (yi > 0) hi = sqrtf(yi);
        }
        int y = (int)lroundf(cy) + dy;
        if (hi <= 0.01f) {
            int x0 = (int)floorf(cx - ho + 0.5f);
            int x1 = (int)ceilf(cx + ho - 0.5f);
            if (x1 > x0) {
                SDL_Rect rc = {x0, y, x1 - x0, 1};
                SDL_RenderFillRect(g_ren, &rc);
            }
        } else {
            int l0 = (int)floorf(cx - ho + 0.5f), l1 = (int)ceilf(cx - hi - 0.5f);
            int r0 = (int)floorf(cx + hi + 0.5f), r1 = (int)ceilf(cx + ho - 0.5f);
            if (l1 > l0) {
                SDL_Rect rc = {l0, y, l1 - l0, 1};
                SDL_RenderFillRect(g_ren, &rc);
            }
            if (r1 > r0) {
                SDL_Rect rc = {r0, y, r1 - r0, 1};
                SDL_RenderFillRect(g_ren, &rc);
            }
        }
    }
}

/* ------------------------------------------------------------------ text */

static tcache_t* cache_get(int style, uint32_t argb, const char* text) {
    if (!g_ready || style < 0 || style >= F_STYLES || !g_font[style] || !text || !text[0]) return NULL;
    uint32_t color = 0xFF000000u | c_rgb(argb);
    char key[240];
    snprintf(key, sizeof key, "%.239s", text);
    for (int i = 0; i < g_cache_n; i++) {
        if (g_cache[i].style == style && g_cache[i].color == color && !strcmp(g_cache[i].text, key))
            return &g_cache[i];
    }
    if (g_cache_n >= CACHE_N) {
        for (int i = 0; i < g_cache_n; i++)
            if (g_cache[i].tex) SDL_DestroyTexture(g_cache[i].tex);
        g_cache_n = 0;
    }
    SDL_Color c;
    c.a = 255;
    c.r = (Uint8)((color >> 16) & 255);
    c.g = (Uint8)((color >> 8) & 255);
    c.b = (Uint8)(color & 255);
    SDL_Surface* s = TTF_RenderUTF8_Blended(g_font[style], key, c);
    if (!s) return NULL;
    SDL_Texture* t = SDL_CreateTextureFromSurface(g_ren, s);
    int w = s->w, h = s->h;
    SDL_FreeSurface(s);
    if (!t) return NULL;
    tcache_t* e = &g_cache[g_cache_n++];
    e->style = style;
    e->color = color;
    snprintf(e->text, sizeof e->text, "%s", key);
    e->tex = t;
    e->w = w;
    e->h = h;
    return e;
}

void ui_text(int style, int x, int y, const char* text, uint32_t argb) {
    tcache_t* e = cache_get(style, argb, text);
    if (!e || !e->tex) return;
    SDL_Rect d = {x, y, e->w, e->h};
    SDL_RenderCopy(g_ren, e->tex, NULL, &d);
}

int ui_text_w(int style, const char* text) {
    if (style < 0 || style >= F_STYLES || !g_font[style] || !text) return 0;
    int w = 0, h = 0;
    if (TTF_SizeUTF8(g_font[style], text, &w, &h) != 0) return 0;
    return w;
}

int ui_text_h(int style) {
    if (style < 0 || style >= F_STYLES || !g_font[style]) return 0;
    return TTF_FontHeight(g_font[style]);
}

void ui_text_right(int style, int xr, int y, const char* text, uint32_t argb) {
    int w = ui_text_w(style, text);
    ui_text(style, xr - w, y, text, argb);
}

void ui_text_center(int style, int cx, int y, const char* text, uint32_t argb) {
    int w = ui_text_w(style, text);
    ui_text(style, cx - w / 2, y, text, argb);
}

void ui_text_clip(int style, int x, int y, int maxw, const char* text, uint32_t argb) {
    if (!text || !text[0] || maxw <= 0) return;
    if (ui_text_w(style, text) <= maxw) {
        ui_text(style, x, y, text, argb);
        return;
    }
    char buf[240];
    size_t n = strlen(text);
    if (n > sizeof buf - 1) n = sizeof buf - 1;
    while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
    memcpy(buf, text, n);
    buf[n] = 0;
    while (n > 0) {
        n--;
        while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80) n--;
        buf[n] = 0;
        char tmp[250];
        snprintf(tmp, sizeof tmp, "%s\xE2\x80\xA6", buf);
        if (ui_text_w(style, tmp) <= maxw || n == 0) {
            ui_text(style, x, y, tmp, argb);
            return;
        }
    }
}

void ui_text_right_clip(int style, int xr, int y, int maxw, const char* text, uint32_t argb) {
    int w = ui_text_w(style, text ? text : "");
    if (w <= maxw) {
        ui_text(style, xr - w, y, text, argb);
        return;
    }
    char buf[240];
    size_t n = text ? strlen(text) : 0;
    if (n > sizeof buf - 1) n = sizeof buf - 1;
    while (n > 0 && text && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
    if (text) memcpy(buf, text, n);
    buf[n] = 0;
    while (n > 0) {
        n--;
        while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80) n--;
        buf[n] = 0;
        char tmp[250];
        snprintf(tmp, sizeof tmp, "%s\xE2\x80\xA6", buf);
        int tw = ui_text_w(style, tmp);
        if (tw <= maxw || n == 0) {
            ui_text(style, xr - tw, y, tmp, argb);
            return;
        }
    }
}

static int wrap_line_h(int style) { return ui_text_h(style) + 2; }

int ui_text_wrap_h(int style, int maxw, int maxlines, const char* text) {
    if (!text || !text[0] || maxlines <= 0) return 0;
    int line_h = wrap_line_h(style);
    char line[240];
    int lines = 0;
    const char* p = text;
    while (*p && lines < maxlines) {
        while (*p == ' ') p++;
        if (!*p) break;
        size_t ll = 0;
        line[0] = 0;
        int last_fit = 0;
        const char* next = p;
        while (*next) {
            const char* wend = next;
            while (*wend && *wend != ' ') wend++;
            size_t wl = (size_t)(wend - next);
            if (ll + wl + 2 >= sizeof line) break;
            if (ll) line[ll] = ' ';
            memcpy(line + ll + (ll ? 1 : 0), next, wl);
            size_t nlen = ll + (ll ? 1 : 0) + wl;
            line[nlen] = 0;
            if (ui_text_w(style, line) > maxw && ll > 0) {
                line[ll] = 0;
                break;
            }
            ll = nlen;
            last_fit = 1;
            while (*wend == ' ') wend++;
            next = wend;
            if (ui_text_w(style, line) > maxw) break;
        }
        if (!last_fit) break;
        lines++;
        p = next;
        if (lines == maxlines) break;
    }
    return lines * line_h;
}

int ui_text_wrap(int style, int x, int y, int maxw, int maxlines, const char* text, uint32_t argb) {
    if (!text || !text[0] || maxlines <= 0) return 0;
    int line_h = wrap_line_h(style);
    char line[240];
    int lines = 0;
    const char* p = text;
    while (*p && lines < maxlines) {
        while (*p == ' ') p++;
        if (!*p) break;
        size_t ll = 0;
        line[0] = 0;
        int last_fit = 0;
        const char* next = p;
        while (*next) {
            const char* wend = next;
            while (*wend && *wend != ' ') wend++;
            size_t wl = (size_t)(wend - next);
            if (ll + wl + 2 >= sizeof line) break;
            if (ll) line[ll] = ' ';
            memcpy(line + ll + (ll ? 1 : 0), next, wl);
            size_t nlen = ll + (ll ? 1 : 0) + wl;
            line[nlen] = 0;
            if (ui_text_w(style, line) > maxw && ll > 0) {
                line[ll] = 0;
                break;
            }
            ll = nlen;
            last_fit = 1;
            while (*wend == ' ') wend++;
            next = wend;
            if (ui_text_w(style, line) > maxw) break;
        }
        if (!last_fit) break;
        int last_line = (lines == maxlines - 1) && *next;
        if (last_line || ui_text_w(style, line) > maxw)
            ui_text_clip(style, x, y + lines * line_h, maxw, line, argb);
        else
            ui_text(style, x, y + lines * line_h, line, argb);
        lines++;
        p = next;
        if (last_line) break;
    }
    return lines * line_h;
}

/* ------------------------------------------------------------------ images */

void* ui_img_load(const void* data, size_t len, int* w, int* h) {
    if (!g_ready || !data || !len) return NULL;
    SDL_RWops* rw = SDL_RWFromConstMem(data, (int)len);
    if (!rw) return NULL;
    SDL_Surface* s = IMG_Load_RW(rw, 1);
    if (!s) return NULL;
    SDL_Texture* t = SDL_CreateTextureFromSurface(g_ren, s);
    if (w) *w = s->w;
    if (h) *h = s->h;
    SDL_FreeSurface(s);
    return t;
}

void ui_img_free(void* tex) {
    if (tex) SDL_DestroyTexture((SDL_Texture*)tex);
}

void ui_img_draw(void* tex, int x, int y, int w, int h) {
    if (!tex) return;
    SDL_Rect d = {x, y, w, h};
    SDL_RenderCopy(g_ren, (SDL_Texture*)tex, NULL, &d);
}

void ui_img_draw_cover(void* tex, int tw, int th, int x, int y, int w, int h) {
    if (!tex || tw <= 0 || th <= 0 || w <= 0 || h <= 0) return;
    double target = (double)w / (double)h;
    double src = (double)tw / (double)th;
    SDL_Rect s;
    if (src > target) {
        s.h = th;
        s.w = (int)((double)th * target + 0.5);
        s.x = (tw - s.w) / 2;
        s.y = 0;
    } else {
        s.w = tw;
        s.h = (int)((double)tw / target + 0.5);
        s.x = 0;
        s.y = (th - s.h) / 2;
    }
    if (s.w > tw) s.w = tw;
    if (s.h > th) s.h = th;
    if (s.x < 0) s.x = 0;
    if (s.y < 0) s.y = 0;
    SDL_Rect d = {x, y, w, h};
    SDL_RenderCopy(g_ren, (SDL_Texture*)tex, &s, &d);
}

void ui_img_draw_cover_alpha(void* tex, int tw, int th, int x, int y, int w, int h, int alpha) {
    if (!tex || tw <= 0 || th <= 0 || w <= 0 || h <= 0) return;
    double target = (double)w / (double)h;
    double src = (double)tw / (double)th;
    SDL_Rect s;
    if (src > target) {
        s.h = th;
        s.w = (int)((double)th * target + 0.5);
        s.x = (tw - s.w) / 2;
        s.y = 0;
    } else {
        s.w = tw;
        s.h = (int)((double)tw / target + 0.5);
        s.x = 0;
        s.y = (th - s.h) / 2;
    }
    if (s.w > tw) s.w = tw;
    if (s.h > th) s.h = th;
    if (s.x < 0) s.x = 0;
    if (s.y < 0) s.y = 0;
    SDL_Texture* t = (SDL_Texture*)tex;
    Uint8 old = 255;
    SDL_GetTextureAlphaMod(t, &old);
    SDL_BlendMode oldmode = SDL_BLENDMODE_NONE;
    SDL_GetTextureBlendMode(t, &oldmode);
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    SDL_SetTextureAlphaMod(t, (Uint8)(alpha < 0 ? 0 : alpha > 255 ? 255 : alpha));
    SDL_Rect d = {x, y, w, h};
    SDL_RenderCopy(g_ren, t, &s, &d);
    SDL_SetTextureAlphaMod(t, old);
    SDL_SetTextureBlendMode(t, oldmode);
}

void ui_img_draw_cover_anchor(void* tex, int tw, int th, int x, int y, int w, int h, float anchor_x) {
    if (!tex || tw <= 0 || th <= 0 || w <= 0 || h <= 0) return;
    double target = (double)w / (double)h;
    double src = (double)tw / (double)th;
    SDL_Rect s;
    if (src > target) {
        s.h = th;
        s.w = (int)((double)th * target + 0.5);
        if (s.w > tw) s.w = tw;
        s.x = (int)((tw - s.w) * anchor_x);
        s.y = 0;
    } else {
        s.w = tw;
        s.h = (int)((double)tw / target + 0.5);
        if (s.h > th) s.h = th;
        s.x = 0;
        s.y = (th - s.h) / 2;
    }
    SDL_Rect d = {x, y, w, h};
    SDL_RenderCopy(g_ren, (SDL_Texture*)tex, &s, &d);
}
