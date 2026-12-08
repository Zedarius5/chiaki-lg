#include "ui.h"
#include "config.h"

#include <SDL2/SDL.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <json-c/json.h>
#include <arpa/inet.h>
#include <ctype.h>

#include "config_import.h"
#include "input.h"

/* ── Look ────────────────────────────────────────────────────────────────────
 * "Lamplight": a living room in the evening.  Deep plum-ink backdrop with a
 * warm lamp glow in one corner and a cool dusk glow in the other; whatever
 * has focus is lit up in lamp amber with dark ink text, so it reads from the
 * couch.  Text uses a rounded monoline face built at start-up from the 5x7
 * dot font (each dot joined to its neighbours, anti-aliased), cached per size
 * in one texture so a frame is a few hundred texture copies, not thousands of
 * rects.  Everything else is rounded rects, discs and rings from small cached
 * textures.  If a texture can't be made, drawing falls back to plain rects.
 */

#define SCREEN_W    1920
#define SCREEN_H    1080

/* TV safe area: keep text inside these margins. */
#define MARGIN_X    96
#define MARGIN_Y    64
#define HINT_Y      968          /* key-hint row at the bottom */

/* webOS remote keys we can actually use inside this native SDL UI.
 * BACK is often intercepted by webOS before SDL sees it on newer TVs,
 * so RED is offered as an in-app fallback "Return" key. */
#define WEBOS_KEY_RED  403

/* ── Palette ─────────────────────────────────────────────────────────────── */

typedef struct { Uint8 r, g, b; } Rgb;

static const Rgb C_BG_TOP   = {0x24, 0x1d, 0x34};   /* backdrop, top */
static const Rgb C_BG_BOT   = {0x10, 0x0e, 0x17};   /* backdrop, bottom */
static const Rgb C_SURFACE  = {0x27, 0x21, 0x39};   /* cards */
static const Rgb C_RAISED   = {0x36, 0x2e, 0x4d};   /* controls, chips */
static const Rgb C_LINE     = {0x4b, 0x41, 0x6a};   /* rules, outlines */
static const Rgb C_TEXT     = {0xf6, 0xf0, 0xe7};   /* warm paper white */
static const Rgb C_MUTED    = {0xbb, 0xb1, 0xd2};
static const Rgb C_FAINT    = {0x85, 0x7b, 0xa3};
static const Rgb C_LAMP     = {0xff, 0xc8, 0x61};   /* focus */
static const Rgb C_LAMP_INK = {0x2b, 0x1c, 0x05};   /* text on lamp */
static const Rgb C_DUSK     = {0xa9, 0x97, 0xff};   /* in progress */
static const Rgb C_OK       = {0x7a, 0xe3, 0xb5};
static const Rgb C_WARN     = {0xff, 0x93, 0x52};
static const Rgb C_ERR      = {0xff, 0x6d, 0x83};

/* ── Minimal 5×7 pixel font (printable ASCII 0x20–0x7e) ──────────────────── */

static const uint8_t FONT_DATA[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, // 0x20 space
    {0x00,0x00,0x5f,0x00,0x00}, // !
    {0x00,0x07,0x00,0x07,0x00}, // "
    {0x14,0x7f,0x14,0x7f,0x14}, // #
    {0x24,0x2a,0x7f,0x2a,0x12}, // $
    {0x23,0x13,0x08,0x64,0x62}, // %
    {0x36,0x49,0x55,0x22,0x50}, // &
    {0x00,0x05,0x03,0x00,0x00}, // '
    {0x00,0x1c,0x22,0x41,0x00}, // (
    {0x00,0x41,0x22,0x1c,0x00}, // )
    {0x08,0x2a,0x1c,0x2a,0x08}, // *
    {0x08,0x08,0x3e,0x08,0x08}, // +
    {0x00,0x50,0x30,0x00,0x00}, // ,
    {0x08,0x08,0x08,0x08,0x08}, // -
    {0x00,0x60,0x60,0x00,0x00}, // .
    {0x20,0x10,0x08,0x04,0x02}, // /
    {0x3e,0x51,0x49,0x45,0x3e}, // 0
    {0x00,0x42,0x7f,0x40,0x00}, // 1
    {0x42,0x61,0x51,0x49,0x46}, // 2
    {0x21,0x41,0x45,0x4b,0x31}, // 3
    {0x18,0x14,0x12,0x7f,0x10}, // 4
    {0x27,0x45,0x45,0x45,0x39}, // 5
    {0x3c,0x4a,0x49,0x49,0x30}, // 6
    {0x01,0x71,0x09,0x05,0x03}, // 7
    {0x36,0x49,0x49,0x49,0x36}, // 8
    {0x06,0x49,0x49,0x29,0x1e}, // 9
    {0x00,0x36,0x36,0x00,0x00}, // :
    {0x00,0x56,0x36,0x00,0x00}, // ;
    {0x08,0x14,0x22,0x41,0x00}, // <
    {0x14,0x14,0x14,0x14,0x14}, // =
    {0x00,0x41,0x22,0x14,0x08}, // >
    {0x02,0x01,0x51,0x09,0x06}, // ?
    {0x32,0x49,0x79,0x41,0x3e}, // @
    {0x7e,0x11,0x11,0x11,0x7e}, // A
    {0x7f,0x49,0x49,0x49,0x36}, // B
    {0x3e,0x41,0x41,0x41,0x22}, // C
    {0x7f,0x41,0x41,0x22,0x1c}, // D
    {0x7f,0x49,0x49,0x49,0x41}, // E
    {0x7f,0x09,0x09,0x09,0x01}, // F
    {0x3e,0x41,0x49,0x49,0x7a}, // G
    {0x7f,0x08,0x08,0x08,0x7f}, // H
    {0x00,0x41,0x7f,0x41,0x00}, // I
    {0x20,0x40,0x41,0x3f,0x01}, // J
    {0x7f,0x08,0x14,0x22,0x41}, // K
    {0x7f,0x40,0x40,0x40,0x40}, // L
    {0x7f,0x02,0x0c,0x02,0x7f}, // M
    {0x7f,0x04,0x08,0x10,0x7f}, // N
    {0x3e,0x41,0x41,0x41,0x3e}, // O
    {0x7f,0x09,0x09,0x09,0x06}, // P
    {0x3e,0x41,0x51,0x21,0x5e}, // Q
    {0x7f,0x09,0x19,0x29,0x46}, // R
    {0x46,0x49,0x49,0x49,0x31}, // S
    {0x01,0x01,0x7f,0x01,0x01}, // T
    {0x3f,0x40,0x40,0x40,0x3f}, // U
    {0x1f,0x20,0x40,0x20,0x1f}, // V
    {0x3f,0x40,0x38,0x40,0x3f}, // W
    {0x63,0x14,0x08,0x14,0x63}, // X
    {0x07,0x08,0x70,0x08,0x07}, // Y
    {0x61,0x51,0x49,0x45,0x43}, // Z
    {0x00,0x7f,0x41,0x41,0x00}, // [
    {0x02,0x04,0x08,0x10,0x20}, /* \ */
    {0x00,0x41,0x41,0x7f,0x00}, // ]
    {0x04,0x02,0x01,0x02,0x04}, // ^
    {0x40,0x40,0x40,0x40,0x40}, // _
    {0x00,0x01,0x02,0x04,0x00}, // `
    {0x20,0x54,0x54,0x54,0x78}, // a
    {0x7f,0x48,0x44,0x44,0x38}, // b
    {0x38,0x44,0x44,0x44,0x20}, // c
    {0x38,0x44,0x44,0x48,0x7f}, // d
    {0x38,0x54,0x54,0x54,0x18}, // e
    {0x08,0x7e,0x09,0x01,0x02}, // f
    {0x0c,0x52,0x52,0x52,0x3e}, // g
    {0x7f,0x08,0x04,0x04,0x78}, // h
    {0x00,0x44,0x7d,0x40,0x00}, // i
    {0x20,0x40,0x44,0x3d,0x00}, // j
    {0x7f,0x10,0x28,0x44,0x00}, // k
    {0x00,0x41,0x7f,0x40,0x00}, // l
    {0x7c,0x04,0x18,0x04,0x78}, // m
    {0x7c,0x08,0x04,0x04,0x78}, // n
    {0x38,0x44,0x44,0x44,0x38}, // o
    {0x7c,0x14,0x14,0x14,0x08}, // p
    {0x08,0x14,0x14,0x18,0x7c}, // q
    {0x7c,0x08,0x04,0x04,0x08}, // r
    {0x48,0x54,0x54,0x54,0x20}, // s
    {0x04,0x3f,0x44,0x40,0x20}, // t
    {0x3c,0x40,0x40,0x20,0x7c}, // u
    {0x1c,0x20,0x40,0x20,0x1c}, // v
    {0x3c,0x40,0x30,0x40,0x3c}, // w
    {0x44,0x28,0x10,0x28,0x44}, // x
    {0x0c,0x50,0x50,0x50,0x3c}, // y
    {0x44,0x64,0x54,0x4c,0x44}, // z
    {0x00,0x08,0x36,0x41,0x00}, // {
    {0x00,0x00,0x7f,0x00,0x00}, // |
    {0x00,0x41,0x36,0x08,0x00}, // }
    {0x10,0x08,0x08,0x10,0x08}, // ~
};

/* ── Primitive drawing helpers ───────────────────────────────────────────── */

static void ink(SDL_Renderer *r, Rgb c, int a)
{
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, (Uint8)a);
}

static Rgb mix(Rgb a, Rgb b, float t)
{
    Rgb o = { (Uint8)(a.r + (b.r - a.r) * t + 0.5f),
              (Uint8)(a.g + (b.g - a.g) * t + 0.5f),
              (Uint8)(a.b + (b.b - a.b) * t + 0.5f) };
    return o;
}

static void fill_rect(SDL_Renderer *r, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    SDL_Rect rect = {x, y, w, h};
    SDL_RenderFillRect(r, &rect);
}

/* Filled horizontal line (1px tall) */
static void hline(SDL_Renderer *r, int x, int y, int w)
{
    fill_rect(r, x, y, w, 1);
}

/* ── Cached textures ─────────────────────────────────────────────────────────
 * All are white with an alpha mask, tinted per draw with the current draw
 * colour (colour + alpha mod).  They belong to one renderer; the app has one
 * for its whole life, so a different renderer just starts a fresh cache. */

#define FONT_SCALES  13               /* text scales 1..12 */
#define DISC_MAX     120
#define SHAPE_CACHE  64

typedef struct { SDL_Texture *tex; int cw, ch, pad; bool tried; } FontAtlas;
typedef struct { int kind, a, b; SDL_Texture *tex; } ShapeTex;

static SDL_Renderer *g_gfx_owner = NULL;
static FontAtlas     g_font[2][FONT_SCALES];
static SDL_Texture  *g_disc[DISC_MAX + 1];
static bool          g_disc_tried[DISC_MAX + 1];
static SDL_Texture  *g_glow;
static bool          g_glow_tried;
static ShapeTex      g_shapes[SHAPE_CACHE];
static int           g_shape_count;

static void gfx_bind(SDL_Renderer *r)
{
    if (r == g_gfx_owner) return;
    memset(g_font, 0, sizeof(g_font));
    memset(g_disc, 0, sizeof(g_disc));
    memset(g_disc_tried, 0, sizeof(g_disc_tried));
    g_glow = NULL;
    g_glow_tried = false;
    memset(g_shapes, 0, sizeof(g_shapes));
    g_shape_count = 0;
    g_gfx_owner = r;
}

/* White, fully transparent ARGB surface. */
static SDL_Surface *alpha_surface(int w, int h)
{
    SDL_Surface *s = SDL_CreateRGBSurface(0, w, h, 32, 0x00ff0000, 0x0000ff00,
                                          0x000000ff, 0xff000000);
    if (s) SDL_FillRect(s, NULL, 0x00ffffff);
    return s;
}

static void put_alpha(SDL_Surface *s, int x, int y, float c)
{
    if (c <= 0.0f) return;
    if (c > 1.0f) c = 1.0f;
    Uint32 a = (Uint32)(c * 255.0f + 0.5f);
    Uint32 *p = (Uint32 *)((Uint8 *)s->pixels + y * s->pitch) + x;
    if ((*p >> 24) < a) *p = (a << 24) | 0x00ffffff;
}

/* Frees the surface. `smooth`: linear filtering when scaled. */
static SDL_Texture *surface_to_texture(SDL_Renderer *r, SDL_Surface *s, bool smooth)
{
    char keep[16];
    const char *old = SDL_GetHint(SDL_HINT_RENDER_SCALE_QUALITY);
    snprintf(keep, sizeof(keep), "%s", old ? old : "0");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, smooth ? "1" : "0");
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, s);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, keep);
    if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    SDL_FreeSurface(s);
    return t;
}

/* Tint a texture with the renderer's current draw colour. */
static void tint_from_draw(SDL_Renderer *r, SDL_Texture *t)
{
    Uint8 R, G, B, A;
    SDL_GetRenderDrawColor(r, &R, &G, &B, &A);
    SDL_SetTextureColorMod(t, R, G, B);
    SDL_SetTextureAlphaMod(t, A);
}

/* Anti-aliased round-capped strokes, in `unit`-sized coordinates. */
typedef struct { float x0, y0, x1, y1; } Seg;

static void raster_segs(SDL_Surface *s, float ox, float oy, float unit,
                        float rad, const Seg *sg, int n)
{
    for (int i = 0; i < n; i++) {
        float ax = ox + sg[i].x0 * unit, ay = oy + sg[i].y0 * unit;
        float bx = ox + sg[i].x1 * unit, by = oy + sg[i].y1 * unit;
        int x0 = (int)floorf(fminf(ax, bx) - rad - 1.0f);
        int x1 = (int)ceilf (fmaxf(ax, bx) + rad + 1.0f);
        int y0 = (int)floorf(fminf(ay, by) - rad - 1.0f);
        int y1 = (int)ceilf (fmaxf(ay, by) + rad + 1.0f);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > s->w) x1 = s->w;
        if (y1 > s->h) y1 = s->h;
        float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float px = x + 0.5f, py = y + 0.5f;
                float t = len2 > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
                float ex = ax + t * dx - px, ey = ay + t * dy - py;
                put_alpha(s, x, y, rad + 0.5f - sqrtf(ex * ex + ey * ey));
            }
        }
    }
}

/* ── Text ────────────────────────────────────────────────────────────────────
 * Glyphs are 5 dots wide and 7 tall, plus two descender rows for g j p q y.
 * Spacing is proportional (one dot between letters, digits stay a fixed
 * width so numbers line up).  `scale` = pixels per dot; a line is 9 dots. */

/* Lowercase letters redrawn with descenders: 9 rows, bit 0 = top. */
static const struct { char ch; uint16_t cols[5]; } DESCENDERS[] = {
    { 'g', {0x138, 0x144, 0x144, 0x144, 0x0fc} },
    { 'j', {0x080, 0x100, 0x104, 0x0fd, 0x000} },
    { 'p', {0x1fc, 0x044, 0x044, 0x044, 0x038} },
    { 'q', {0x038, 0x044, 0x044, 0x044, 0x1fc} },
    { 'y', {0x13c, 0x140, 0x140, 0x140, 0x0fc} },
};

static void glyph_cols(uint8_t ch, uint16_t out[5])
{
    for (size_t i = 0; i < sizeof(DESCENDERS) / sizeof(DESCENDERS[0]); i++)
        if ((uint8_t)DESCENDERS[i].ch == ch) {
            memcpy(out, DESCENDERS[i].cols, sizeof(DESCENDERS[i].cols));
            return;
        }
    for (int x = 0; x < 5; x++) out[x] = FONT_DATA[ch - 0x20][x];
}

/* Per-glyph advance and left offset, in dots. */
static uint8_t g_adv[96], g_off[96];
static bool    g_metrics_ready;

static void glyph_metrics_init(void)
{
    if (g_metrics_ready) return;
    for (int ch = 0x20; ch <= 0x7e; ch++) {
        int i = ch - 0x20;
        uint16_t c[5];
        glyph_cols((uint8_t)ch, c);
        int first = -1, last = -1;
        for (int x = 0; x < 5; x++)
            if (c[x]) { if (first < 0) first = x; last = x; }
        if (ch == ' ')                         { g_off[i] = 0; g_adv[i] = 4; }
        else if (first < 0 || (ch >= '0' && ch <= '9'))
                                               { g_off[i] = 0; g_adv[i] = 6; }
        else { g_off[i] = (uint8_t)first; g_adv[i] = (uint8_t)(last - first + 2); }
    }
    g_metrics_ready = true;
}

static int glyph_adv(char c)
{
    uint8_t ch = (uint8_t)c;
    if (ch < 0x20 || ch > 0x7e) return 6;
    glyph_metrics_init();
    return g_adv[ch - 0x20];
}

#define GLYPH_ON(c, x, y) ((x) >= 0 && (x) < 5 && (y) >= 0 && (y) < 9 && \
                           (((c)[x] >> (y)) & 1))

/* Strokes for one glyph: each dot joins its right, lower and (where no
 * orthogonal path exists) diagonal neighbours. */
static int glyph_segs(uint8_t ch, Seg *out)
{
    uint16_t c[5];
    glyph_cols(ch, c);
    int n = 0;
    for (int x = 0; x < 5; x++) {
        for (int y = 0; y < 9; y++) {
            if (!GLYPH_ON(c, x, y)) continue;
            float fx = x + 0.5f, fy = y + 0.5f;
            out[n++] = (Seg){fx, fy, fx, fy};
            if (GLYPH_ON(c, x + 1, y))
                out[n++] = (Seg){fx, fy, fx + 1, fy};
            if (GLYPH_ON(c, x, y + 1))
                out[n++] = (Seg){fx, fy, fx, fy + 1};
            if (GLYPH_ON(c, x + 1, y + 1) && !GLYPH_ON(c, x + 1, y) && !GLYPH_ON(c, x, y + 1))
                out[n++] = (Seg){fx, fy, fx + 1, fy + 1};
            if (GLYPH_ON(c, x - 1, y + 1) && !GLYPH_ON(c, x - 1, y) && !GLYPH_ON(c, x, y + 1))
                out[n++] = (Seg){fx, fy, fx - 1, fy + 1};
        }
    }
    return n;
}

static FontAtlas *font_atlas(SDL_Renderer *r, int scale, int bold)
{
    gfx_bind(r);
    if (scale < 1 || scale >= FONT_SCALES) return NULL;
    bold = bold ? 1 : 0;
    FontAtlas *fa = &g_font[bold][scale];
    if (fa->tried) return fa->tex ? fa : NULL;
    fa->tried = true;

    fa->pad = scale / 2 + 2;
    fa->cw  = 6 * scale + 2 * fa->pad;
    fa->ch  = 9 * scale + 2 * fa->pad;
    SDL_Surface *s = alpha_surface(16 * fa->cw, 6 * fa->ch);
    if (!s) return NULL;
    float rad = scale * (bold ? 0.64f : 0.48f);
    if (scale == 1) rad = 0.5f;
    Seg segs[256];
    for (int ch = 0x21; ch <= 0x7e; ch++) {
        int idx = ch - 0x20;
        int n = glyph_segs((uint8_t)ch, segs);
        raster_segs(s, (float)((idx % 16) * fa->cw + fa->pad),
                       (float)((idx / 16) * fa->ch + fa->pad),
                       (float)scale, rad, segs, n);
    }
    fa->tex = surface_to_texture(r, s, false);
    return fa->tex ? fa : NULL;
}

/* Blocky fallback when the atlas can't be made. */
static void draw_glyph_rects(SDL_Renderer *r, int x, int y, uint8_t ch, int scale)
{
    uint16_t col[5];
    glyph_cols(ch, col);
    for (int cx = 0; cx < 5; cx++)
        for (int cy = 0; cy < 9; cy++)
            if (col[cx] & (1 << cy))
                fill_rect(r, x + cx * scale, y + cy * scale, scale, scale);
}

/* Draws in the current draw colour.  '\n' starts a new line `line_h` down. */
static void draw_text_ex(SDL_Renderer *r, int x, int y, const char *text,
                         int scale, int bold, int line_h)
{
    if (!text) return;
    glyph_metrics_init();
    FontAtlas *fa = font_atlas(r, scale, bold);
    if (fa) tint_from_draw(r, fa->tex);
    int ox = x;
    for (const char *p = text; *p; p++) {
        if (*p == '\n') { x = ox; y += line_h; continue; }
        uint8_t ch = (uint8_t)*p;
        if (ch < 0x20 || ch > 0x7e) { x += 6 * scale; continue; }
        int idx = ch - 0x20;
        int gx = x - g_off[idx] * scale;
        if (ch > 0x20) {
            if (fa) {
                SDL_Rect src = { (idx % 16) * fa->cw, (idx / 16) * fa->ch, fa->cw, fa->ch };
                SDL_Rect dst = { gx - fa->pad, y - fa->pad, fa->cw, fa->ch };
                SDL_RenderCopy(r, fa->tex, &src, &dst);
            } else {
                draw_glyph_rects(r, gx, y, ch, scale);
            }
        }
        x += g_adv[idx] * scale;
    }
}

static void draw_text(SDL_Renderer *r, int x, int y, const char *text, int scale)
{
    draw_text_ex(r, x, y, text, scale, 0, 10 * scale);
}

static void draw_bold(SDL_Renderer *r, int x, int y, const char *text, int scale)
{
    draw_text_ex(r, x, y, text, scale, 1, 10 * scale);
}

/* Pen advance over the first line (includes the trailing letter gap). */
static int text_advance(const char *text, int scale)
{
    int w = 0;
    for (const char *p = text; p && *p && *p != '\n'; p++) w += glyph_adv(*p);
    return w * scale;
}

/* Inked width of the first line. */
static int text_width(const char *text, int scale)
{
    int w = text_advance(text, scale);
    return w ? w - scale : 0;
}

static void draw_text_centered(SDL_Renderer *r, int cx, int y,
                               const char *text, int scale, int bold)
{
    draw_text_ex(r, cx - text_width(text, scale) / 2, y, text, scale, bold, 10 * scale);
}

static void draw_text_right(SDL_Renderer *r, int right, int y,
                            const char *text, int scale, int bold)
{
    draw_text_ex(r, right - text_width(text, scale), y, text, scale, bold, 10 * scale);
}

/* Word-wraps `text` (which may hold '\n') to `maxw` pixels.  Draws when
 * `draw` is set; returns the number of lines either way. */
static int wrap_text(SDL_Renderer *r, int x, int y, int maxw, const char *text,
                     int scale, int bold, int line_h, bool draw)
{
    if (!text) return 0;
    int lines = 0;
    const char *p = text;
    char buf[256];
    while (*p) {
        size_t i = 0, brk = 0;
        int w = 0;
        bool over = false;
        for (; p[i] && p[i] != '\n'; i++) {
            int a = glyph_adv(p[i]) * scale;
            if (p[i] == ' ') brk = i;
            if (i > 0 && w + a - scale > maxw) { over = true; break; }
            w += a;
        }
        size_t n = over ? (brk > 0 ? brk : i) : i;
        size_t m = n;
        while (m > 0 && p[m - 1] == ' ') m--;
        if (m >= sizeof(buf)) m = sizeof(buf) - 1;
        memcpy(buf, p, m);
        buf[m] = '\0';
        if (draw) draw_text_ex(r, x, y, buf, scale, bold, line_h);
        lines++;
        y += line_h;
        p += n;
        if (over)           { while (*p == ' ') p++; }
        else if (*p == '\n') { p++; if (!*p) break; }
    }
    return lines;
}

/* ── Shapes ──────────────────────────────────────────────────────────────── */

static SDL_Texture *disc_tex(SDL_Renderer *r, int rad)
{
    gfx_bind(r);
    if (rad < 1) return NULL;
    if (rad > DISC_MAX) rad = DISC_MAX;
    if (!g_disc_tried[rad]) {
        g_disc_tried[rad] = true;
        SDL_Surface *s = alpha_surface(2 * rad, 2 * rad);
        if (s) {
            Seg pt = {0, 0, 0, 0};
            raster_segs(s, (float)rad, (float)rad, 1.0f, rad - 0.5f, &pt, 1);
            g_disc[rad] = surface_to_texture(r, s, true);
        }
    }
    return g_disc[rad];
}

static SDL_Texture **shape_slot(SDL_Renderer *r, int kind, int a, int b, bool *fresh)
{
    gfx_bind(r);
    *fresh = false;
    for (int i = 0; i < g_shape_count; i++)
        if (g_shapes[i].kind == kind && g_shapes[i].a == a && g_shapes[i].b == b)
            return &g_shapes[i].tex;
    if (g_shape_count >= SHAPE_CACHE) return NULL;
    ShapeTex *s = &g_shapes[g_shape_count++];
    s->kind = kind; s->a = a; s->b = b; s->tex = NULL;
    *fresh = true;
    return &s->tex;
}

/* Filled anti-aliased circle. */
static void draw_disc(SDL_Renderer *r, int cx, int cy, int rad)
{
    SDL_Texture *t = disc_tex(r, rad);
    if (!t) { fill_rect(r, cx - rad, cy - rad, 2 * rad, 2 * rad); return; }
    tint_from_draw(r, t);
    SDL_Rect d = { cx - rad, cy - rad, 2 * rad, 2 * rad };
    SDL_RenderCopy(r, t, NULL, &d);
}

/* Circle outline `thick` pixels wide. */
#define SHAPE_RING 100
static void draw_ring(SDL_Renderer *r, int cx, int cy, int rad, int thick)
{
    bool fresh;
    SDL_Texture **slot = shape_slot(r, SHAPE_RING, rad, thick, &fresh);
    if (slot && fresh) {
        SDL_Surface *s = alpha_surface(2 * rad, 2 * rad);
        if (s) {
            for (int y = 0; y < 2 * rad; y++)
                for (int x = 0; x < 2 * rad; x++) {
                    float dx = x + 0.5f - rad, dy = y + 0.5f - rad;
                    float d = sqrtf(dx * dx + dy * dy);
                    float out = rad - d, in = d - (rad - thick);
                    put_alpha(s, x, y, out < in ? out : in);
                }
            *slot = surface_to_texture(r, s, true);
        }
    }
    if (!slot || !*slot) return;
    tint_from_draw(r, *slot);
    SDL_Rect d = { cx - rad, cy - rad, 2 * rad, 2 * rad };
    SDL_RenderCopy(r, *slot, NULL, &d);
}

/* Rounded rectangle in the current draw colour (alpha respected; the
 * pieces don't overlap). */
static void fill_rrect(SDL_Renderer *r, int x, int y, int w, int h, int rad)
{
    if (w <= 0 || h <= 0) return;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    if (rad > DISC_MAX) rad = DISC_MAX;
    SDL_Texture *t = rad > 0 ? disc_tex(r, rad) : NULL;
    if (!t) { fill_rect(r, x, y, w, h); return; }
    tint_from_draw(r, t);
    SDL_Rect s, d;
    s = (SDL_Rect){0,   0,   rad, rad}; d = (SDL_Rect){x,           y,           rad, rad}; SDL_RenderCopy(r, t, &s, &d);
    s = (SDL_Rect){rad, 0,   rad, rad}; d = (SDL_Rect){x + w - rad, y,           rad, rad}; SDL_RenderCopy(r, t, &s, &d);
    s = (SDL_Rect){0,   rad, rad, rad}; d = (SDL_Rect){x,           y + h - rad, rad, rad}; SDL_RenderCopy(r, t, &s, &d);
    s = (SDL_Rect){rad, rad, rad, rad}; d = (SDL_Rect){x + w - rad, y + h - rad, rad, rad}; SDL_RenderCopy(r, t, &s, &d);
    fill_rect(r, x + rad, y, w - 2 * rad, rad);
    fill_rect(r, x, y + rad, w, h - 2 * rad);
    fill_rect(r, x + rad, y + h - rad, w - 2 * rad, rad);
}

/* Outline of `thick` px around a rounded rect, on an opaque `under` colour. */
static void frame_rrect(SDL_Renderer *r, int x, int y, int w, int h, int rad,
                        int thick, Rgb line, Rgb under)
{
    ink(r, line, 255);
    fill_rrect(r, x, y, w, h, rad);
    ink(r, under, 255);
    fill_rrect(r, x + thick, y + thick, w - 2 * thick, h - 2 * thick,
               rad > thick ? rad - thick : 0);
}

/* Soft light around a focused control. */
static void glow_rrect(SDL_Renderer *r, int x, int y, int w, int h, int rad, Rgb c)
{
    static const int spread[4] = { 22, 15, 9, 4 };
    static const int alpha[4]  = { 10, 14, 20, 30 };
    for (int i = 0; i < 4; i++) {
        int e = spread[i];
        ink(r, c, alpha[i]);
        fill_rrect(r, x - e, y - e + 3, w + 2 * e, h + 2 * e, rad + e);
    }
}

/* Large soft radial light (one scaled texture copy). */
static void draw_glow(SDL_Renderer *r, int cx, int cy, int rad, Rgb c, int alpha)
{
    gfx_bind(r);
    if (!g_glow_tried) {
        g_glow_tried = true;
        const int S = 256;
        SDL_Surface *s = alpha_surface(S, S);
        if (s) {
            for (int y = 0; y < S; y++)
                for (int x = 0; x < S; x++) {
                    float dx = (x + 0.5f - S / 2) / (S / 2), dy = (y + 0.5f - S / 2) / (S / 2);
                    float d = sqrtf(dx * dx + dy * dy);
                    float v = d >= 1.0f ? 0.0f : (1.0f - d) * (1.0f - d);
                    put_alpha(s, x, y, v);
                }
            g_glow = surface_to_texture(r, s, true);
        }
    }
    if (!g_glow) return;
    SDL_SetTextureColorMod(g_glow, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(g_glow, (Uint8)alpha);
    SDL_Rect d = { cx - rad, cy - rad, 2 * rad, 2 * rad };
    SDL_RenderCopy(r, g_glow, NULL, &d);
}

/* ── Icons (strokes on a 1×1 box) ────────────────────────────────────────── */

enum { IC_CHECK, IC_CROSS, IC_BANG, IC_DASH, IC_CHEV_L, IC_CHEV_R, IC_COUNT };

static const Seg IC_SEGS[IC_COUNT][2] = {
    [IC_CHECK]  = { {0.24f, 0.52f, 0.43f, 0.71f}, {0.43f, 0.71f, 0.77f, 0.31f} },
    [IC_CROSS]  = { {0.31f, 0.31f, 0.69f, 0.69f}, {0.69f, 0.31f, 0.31f, 0.69f} },
    [IC_BANG]   = { {0.50f, 0.24f, 0.50f, 0.54f}, {0.50f, 0.75f, 0.50f, 0.75f} },
    [IC_DASH]   = { {0.30f, 0.50f, 0.70f, 0.50f}, {0.30f, 0.50f, 0.70f, 0.50f} },
    [IC_CHEV_L] = { {0.60f, 0.24f, 0.36f, 0.50f}, {0.36f, 0.50f, 0.60f, 0.76f} },
    [IC_CHEV_R] = { {0.40f, 0.24f, 0.64f, 0.50f}, {0.64f, 0.50f, 0.40f, 0.76f} },
};

#define SHAPE_ICON 200
/* Icon centred on (cx, cy), `size` px box, current draw colour. */
static void draw_icon(SDL_Renderer *r, int icon, int cx, int cy, int size)
{
    bool fresh;
    SDL_Texture **slot = shape_slot(r, SHAPE_ICON + icon, size, 0, &fresh);
    if (slot && fresh) {
        SDL_Surface *s = alpha_surface(size, size);
        if (s) {
            raster_segs(s, 0, 0, (float)size, size * 0.075f + 0.6f, IC_SEGS[icon], 2);
            *slot = surface_to_texture(r, s, true);
        }
    }
    if (!slot || !*slot) return;
    tint_from_draw(r, *slot);
    SDL_Rect d = { cx - size / 2, cy - size / 2, size, size };
    SDL_RenderCopy(r, *slot, NULL, &d);
}

/* Disc with an icon knocked out in `fg`. */
static void draw_badge(SDL_Renderer *r, int cx, int cy, int rad, Rgb bg, Rgb fg, int icon)
{
    ink(r, bg, 255);
    draw_disc(r, cx, cy, rad);
    ink(r, fg, 255);
    draw_icon(r, icon, cx, cy, rad * 2);
}

/* ── Shared pieces ───────────────────────────────────────────────────────── */

static void draw_backdrop(SDL_Renderer *r, int sw, int sh)
{
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    const int bands = 40;
    for (int i = 0; i < bands; i++) {
        int y0 = sh * i / bands, y1 = sh * (i + 1) / bands;
        ink(r, mix(C_BG_TOP, C_BG_BOT, (float)i / (bands - 1)), 255);
        fill_rect(r, 0, y0, sw, y1 - y0);
    }
    draw_glow(r, sw - 220, 80, 980, C_LAMP, 40);     /* lamp, top right */
    draw_glow(r, 160, sh + 40, 900, C_DUSK, 30);     /* dusk, bottom left */
}

/* "chiaki" with a lamp-coloured full stop. */
static void draw_wordmark(SDL_Renderer *r, int x, int y, int scale)
{
    ink(r, C_TEXT, 255);
    draw_bold(r, x, y, "chiaki", scale);
    int dot = scale * 3 / 4 + 2;
    ink(r, C_LAMP, 255);
    draw_disc(r, x + text_width("chiaki", scale) + scale + dot, y + 7 * scale - dot, dot);
}

/* Remote key + what it does, e.g. [OK] Select.  Returns the width used. */
static int draw_hint(SDL_Renderer *r, int x, int y, const char *key, const char *action)
{
    int kw = text_width(key, 2) + 28;
    ink(r, C_RAISED, 255);
    fill_rrect(r, x, y, kw, 44, 12);
    ink(r, C_LINE, 255);
    fill_rect(r, x + 10, y + 41, kw - 20, 3);
    ink(r, C_TEXT, 255);
    draw_bold(r, x + 14, y + 15, key, 2);
    ink(r, C_MUTED, 255);
    draw_text(r, x + kw + 16, y + 12, action, 3);
    return kw + 16 + text_width(action, 3) + 48;
}

/* Rows of hints: pairs of key, action. */
static void draw_hints(SDL_Renderer *r, int x, int y, const char *const *pairs, int n)
{
    for (int i = 0; i + 1 < 2 * n; i += 2)
        x += draw_hint(r, x, y, pairs[i], pairs[i + 1]);
}

/* Small status chip with a coloured dot.  Returns its width; draws unless
 * `measure`. */
static int draw_chip(SDL_Renderer *r, int x, int y, const char *label, Rgb dot, bool measure)
{
    int w = 22 + 14 + 14 + text_width(label, 3) + 26;
    if (measure) return w;
    ink(r, C_RAISED, 200);
    fill_rrect(r, x, y, w, 52, 26);
    ink(r, dot, 255);
    draw_disc(r, x + 22 + 7, y + 26, 7);
    ink(r, C_TEXT, 255);
    draw_text(r, x + 22 + 14 + 14, y + 16, label, 3);
    return w;
}

/* ── Button ─────────────────────────────────────────────────────────────── */

/* `under` is the colour behind the button (for the disabled outline). */
static void draw_button(SDL_Renderer *r, int x, int y, int w, int h,
                        const char *label, bool focused, bool enabled, Rgb under)
{
    int rad   = h / 2 < 22 ? h / 2 : 22;
    int scale = h >= 76 ? 4 : 3;
    int ty    = y + (h - 7 * scale) / 2;

    if (!enabled) {
        frame_rrect(r, x, y, w, h, rad, 3, focused ? C_LAMP : C_LINE, under);
        ink(r, focused ? C_MUTED : C_FAINT, 255);
        draw_text_centered(r, x + w / 2, ty, label, scale, 1);
        return;
    }
    if (focused) {
        glow_rrect(r, x, y, w, h, rad, C_LAMP);
        ink(r, C_LAMP, 255);
        fill_rrect(r, x, y, w, h, rad);
        ink(r, C_LAMP_INK, 255);
    } else {
        ink(r, C_RAISED, 255);
        fill_rrect(r, x, y, w, h, rad);
        ink(r, C_TEXT, 255);
    }
    draw_text_centered(r, x + w / 2, ty, label, scale, 1);
}

/* ── IP field ───────────────────────────────────────────────────────────── */

static void draw_ip_field(SDL_Renderer *r, int x, int y, int w, int h,
                          const char *text, bool focused, bool editing)
{
    const int rad = 22, scale = 7;
    if (focused) {
        glow_rrect(r, x, y, w, h, rad, C_LAMP);
        frame_rrect(r, x, y, w, h, rad, 4, C_LAMP, C_BG_BOT);
    } else {
        frame_rrect(r, x, y, w, h, rad, 2, C_LINE, C_BG_BOT);
    }

    int tx = x + 32, ty = y + (h - 7 * scale) / 2;
    bool empty = !text || !text[0];
    ink(r, empty ? C_FAINT : C_TEXT, 255);
    draw_bold(r, empty ? tx + 20 : tx, ty, empty ? "192.168.x.x" : text, scale);

    if (focused && ((SDL_GetTicks() / 500) % 2) == 0) {
        int cx = tx + (empty ? 0 : text_width(text, scale) + scale * 2);
        ink(r, C_LAMP, 255);
        fill_rrect(r, cx, ty - 4, 5, 7 * scale + 8, 2);
    }

    if (focused && !editing) {
        ink(r, C_MUTED, 255);
        draw_text_right(r, x + w - 28, y + (h - 14) / 2, "OK to edit", 2, 1);
    }
}

/* ── Launcher ───────────────────────────────────────────────────────────── */

/* Left column of the launcher: where the user is in setup. */
static void draw_setup_stepper(SDL_Renderer *r, int x, int y, int step)
{
    static const char *LABELS[3] = { "Get keys", "PS5 address", "Connect" };
    static const int   OFFS[3]   = { 0, 300, 650 };
    const int rad = 22;

    for (int i = 0; i < 2; i++) {
        bool done = i + 2 <= step;
        ink(r, done ? C_OK : C_LINE, 255);
        int lx = x + OFFS[i] + 2 * rad + 16 + text_width(LABELS[i], 3) + 20;
        int rx = x + OFFS[i + 1] - 16;
        fill_rrect(r, lx, y + rad - 2, rx - lx, 4, 2);
    }
    for (int i = 0; i < 3; i++) {
        int cx = x + OFFS[i] + rad, cy = y + rad;
        bool done = i + 1 < step, active = i + 1 == step;
        if (done) {
            draw_badge(r, cx, cy, rad, C_OK, C_BG_BOT, IC_CHECK);
        } else if (active) {
            ink(r, C_LAMP, 60);
            draw_disc(r, cx, cy, rad + 8);
            ink(r, C_LAMP, 255);
            draw_disc(r, cx, cy, rad);
            char s[2] = { (char)('1' + i), 0 };
            ink(r, C_LAMP_INK, 255);
            draw_text_centered(r, cx + 1, cy - 7, s, 2, 1);
        } else {
            ink(r, C_LINE, 255);
            draw_ring(r, cx, cy, rad, 3);
            char s[2] = { (char)('1' + i), 0 };
            ink(r, C_FAINT, 255);
            draw_text_centered(r, cx + 1, cy - 7, s, 2, 1);
        }
        ink(r, done ? C_MUTED : active ? C_TEXT : C_FAINT, 255);
        draw_text_ex(r, cx + rad + 16, cy - 10, LABELS[i], 3, active, 30);
    }
}

/* Numbered instruction: small disc with the number, wrapped text beside it.
 * Returns the height used. */
static int draw_numbered(SDL_Renderer *r, int x, int y, int w, int num, const char *text)
{
    char s[2] = { (char)('0' + num), 0 };
    ink(r, C_RAISED, 255);
    draw_disc(r, x + 17, y + 10, 17);
    ink(r, C_LAMP, 255);
    draw_text_centered(r, x + 18, y + 3, s, 2, 1);
    ink(r, C_TEXT, 255);
    int lines = wrap_text(r, x + 56, y, w - 56, text, 3, 0, 34, true);
    return lines * 34;
}

static int draw_code(SDL_Renderer *r, int x, int y, int w, const char *text)
{
    int lines = 1;
    for (const char *p = text; *p; p++) lines += (*p == '\n');
    int h = lines * 26 + 30;
    ink(r, C_BG_BOT, 200);
    fill_rrect(r, x, y, w, h, 14);
    ink(r, C_LAMP, 255);
    draw_text_ex(r, x + 20, y + 16, text, 2, 1, 26);
    return h;
}

static void render_setup_screen(SDL_Renderer *r, const char *status,
                                const char *ip, int focus,
                                const char *msg,
                                bool has_keys,
                                bool can_import,
                                bool can_connect,
                                bool show_keypad)
{
    /* Determine current step (1-3) for progress display */
    int step;
    if (can_connect)        step = 3;   /* everything ready */
    else if (has_keys)      step = 2;   /* have keys, need valid IP */
    else                    step = 1;   /* need keys first */

    draw_backdrop(r, SCREEN_W, SCREEN_H);

    /* ── Header ──────────────────────────────────────────────────────────── */
    draw_wordmark(r, MARGIN_X, MARGIN_Y, 6);
    ink(r, C_MUTED, 255);
    draw_text(r, MARGIN_X, MARGIN_Y + 68, "PS5 Remote Play on your TV", 3);

    /* Status chips, right-aligned */
    {
        const char *k = has_keys ? "Keys imported" : "No keys yet";
        char ipl[80];
        snprintf(ipl, sizeof(ipl), "%s", (ip && ip[0]) ? ip : "No address yet");
        int w2 = draw_chip(r, 0, 0, ipl, C_OK, true);
        int w1 = draw_chip(r, 0, 0, k, C_OK, true);
        int cx = SCREEN_W - MARGIN_X - w2;
        draw_chip(r, cx, MARGIN_Y + 8, ipl, can_import ? C_OK : C_FAINT, false);
        draw_chip(r, cx - 16 - w1, MARGIN_Y + 8, k, has_keys ? C_OK : C_WARN, false);
    }

    /* ── Left column: setup guide ────────────────────────────────────────── */
    const int LX = MARGIN_X, LW = 840;
    int y = 232;
    draw_setup_stepper(r, LX, y, step);
    y += 100;

    if (step == 1) {
        ink(r, C_TEXT, 255);
        draw_bold(r, LX, y, "Import your PS5 keys", 5);
        y += 35 + 36;
        y += draw_numbered(r, LX, y, LW, 1,
            "On your computer, open chiaki-ng and choose Settings > Config > "
            "Export Settings To File. Save it as chiaki-ng-Default.ini.") + 22;
        y += draw_numbered(r, LX, y, LW, 2,
            "Copy that file to the TV, with adb or into the same folder "
            "with webOS Dev Manager:") + 14;
        y += draw_code(r, LX, y, LW,
            "adb push chiaki-ng-Default.ini \\\n"
            "/media/developer/apps/usr/palm/applications/org.homebrew.chiaki/") + 22;
        draw_numbered(r, LX, y, LW, 3,
            "Enter your PS5's IP address on the right, then choose Import Config.");
    } else if (step == 2) {
        ink(r, C_TEXT, 255);
        draw_bold(r, LX, y, "Enter your PS5's IP address", 5);
        y += 35 + 36;
        ink(r, C_TEXT, 255);
        y += wrap_text(r, LX, y, LW,
            "On the PS5, open Settings > Network > Connection Status > "
            "View Connection Status, and look for IP Address.", 3, 0, 34, true) * 34 + 20;
        ink(r, C_MUTED, 255);
        draw_text(r, LX, y, "It looks like this:", 3);
        y += 40;
        y += draw_code(r, LX, y, 360, "192.168.1.50") + 40;
        draw_badge(r, LX + 18, y + 10, 18, C_OK, C_BG_BOT, IC_CHECK);
        ink(r, C_OK, 255);
        draw_text(r, LX + 56, y, "Registration keys imported", 3);
    } else {
        ink(r, C_TEXT, 255);
        draw_bold(r, LX, y, "Ready to play", 5);
        y += 35 + 40;
        draw_badge(r, LX + 18, y + 10, 18, C_OK, C_BG_BOT, IC_CHECK);
        ink(r, C_MUTED, 255);
        draw_text(r, LX + 56, y, "Registration keys", 3);
        ink(r, C_TEXT, 255);
        draw_text(r, LX + 420, y, "Imported", 3);
        y += 52;
        draw_badge(r, LX + 18, y + 10, 18, C_OK, C_BG_BOT, IC_CHECK);
        ink(r, C_MUTED, 255);
        draw_text(r, LX + 56, y, "PS5 address", 3);
        ink(r, C_TEXT, 255);
        draw_text(r, LX + 420, y, ip ? ip : "?", 3);
        y += 76;
        ink(r, C_MUTED, 255);
        wrap_text(r, LX, y, LW,
            "Choose Connect to start streaming. If wake-up is set up, the PS5 "
            "wakes from rest mode by itself.", 3, 0, 34, true);
    }

    /* ── Right column: the card with the address and actions ─────────────── */
    const int CX = 1008, CY = 200, CW = SCREEN_W - MARGIN_X - CX, CH = 736;
    ink(r, C_SURFACE, 235);
    fill_rrect(r, CX, CY, CW, CH, 32);

    int rx = CX + 48, rw = CW - 96;
    int ry = CY + 44;
    ink(r, C_MUTED, 255);
    draw_text(r, rx, ry, "PS5 IP address", 3);
    ry += 40;

    bool ip_box_focused = (focus == 0) || show_keypad;
    draw_ip_field(r, rx, ry, rw, 112, ip, ip_box_focused, show_keypad);
    ry += 112 + 36;

    if (show_keypad) {
        /* ── On-screen numeric keypad ───────────────────────────────────── */
        static const char *KEYS[12] = {
            "1","2","3","4","5","6","7","8","9",".","0","DEL"
        };
        const int KGAP = 14, COLS = 3, ROWS = 4, KH = 76;
        const int KW = (rw - (COLS - 1) * KGAP) / COLS;

        for (int i = 0; i < 12; i++) {
            int row = i / COLS, col = i % COLS;
            int kx = rx + col * (KW + KGAP);
            int ky = ry + row * (KH + KGAP);
            draw_button(r, kx, ky, KW, KH, KEYS[i], (focus == i + 1), true, C_SURFACE);
        }

        int done_y = ry + ROWS * KH + (ROWS - 1) * KGAP + 22;
        draw_button(r, rx, done_y, rw, KH, "Done", (focus == 15), true, C_SURFACE);

    } else {
        /* ── Main action buttons ────────────────────────────────────────── */
        int btn_h = 100;
        int btn_w = (rw - 24) / 2;

        draw_button(r, rx,              ry, btn_w, btn_h, "Import Config", focus == 13, can_import, C_SURFACE);
        draw_button(r, rx + btn_w + 24, ry, btn_w, btn_h, "Connect",       focus == 14, can_connect, C_SURFACE);
        ry += btn_h + 24;

        draw_button(r, rx, ry, rw, 80, "Settings", focus == 16, true, C_SURFACE);
        ry += 80 + 44;

        /* Contextual guidance */
        const char *guide = NULL;
        if (step == 1 && !can_import)
            guide = "Enter the PS5's IP address above, then choose Import Config "
                    "to load your registration keys.";
        else if (step == 1)
            guide = "That address looks right. Once chiaki-ng-Default.ini is on "
                    "the TV, choose Import Config.";
        else if (step == 2)
            guide = "Keys imported. Enter the PS5's IP address above, then choose Connect.";
        if (guide) {
            ink(r, C_MUTED, 255);
            wrap_text(r, rx, ry, rw, guide, 3, 0, 34, true);
        }
    }

    /* ── Status message (if any), at the foot of the card ───────────────── */
    if (msg && msg[0]) {
        Rgb c; int icon;
        if (strstr(msg, "OK") || strstr(msg, "ok") || strstr(msg, "updated"))
            { c = C_OK; icon = IC_CHECK; }
        else if (strstr(msg, "failed") || strstr(msg, "Failed") || strstr(msg, "MISSING") ||
                 strstr(msg, "not found") || strstr(msg, "Missing"))
            { c = C_ERR; icon = IC_CROSS; }
        else
            { c = C_WARN; icon = IC_BANG; }

        int lines = wrap_text(r, 0, 0, rw - 56, msg, 3, 0, 34, false);
        if (lines > 2) lines = 2;
        int my = CY + CH - 44 - lines * 34 + 13;
        ink(r, C_LINE, 255);
        hline(r, rx, my - 28, rw);
        draw_badge(r, rx + 18, my + 10, 18, c, C_SURFACE, icon);
        ink(r, c, 255);
        wrap_text(r, rx + 56, my, rw - 56, msg, 3, 0, 34, true);
    }

    /* ── Key hints ──────────────────────────────────────────────────────── */
    if (show_keypad) {
        static const char *const H[] = { "Arrows", "Move", "OK", "Type",
                                         "Red / Back", "Close keypad" };
        draw_hints(r, MARGIN_X, HINT_Y, H, 3);
    } else {
        static const char *const H[] = { "Arrows", "Move", "OK", "Select / edit IP",
                                         "Red / Back", "Exit" };
        draw_hints(r, MARGIN_X, HINT_Y, H, 3);
    }

    /* Debug key status: small, bottom right */
    ink(r, C_FAINT, 255);
    draw_text_right(r, SCREEN_W - MARGIN_X, HINT_Y + 16, status, 2, 0);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Settings screen
 * ══════════════════════════════════════════════════════════════════════════ */

typedef enum {
    SET_RESOLUTION = 0,   /* VIDEO group */
    SET_FPS,
    SET_BITRATE,
    SET_CODEC,
    SET_PS5,              /* SESSION group — must match render order below */
    SET_WAKE_ON_START,
    SET_SLEEP_ON_EXIT,
    SET_DS_EFFECTS,       /* DEVELOPER group */
    SET_DS_TEST,
    SET_LOG_LEVEL,
    SET_RETURN,
    SET_COUNT
} SettingsFocus;

typedef struct { int w, h; const char *label; } ResOption;

static const ResOption RES_OPTIONS[] = {
    {1280, 720,  "720p"},
    {1920, 1080, "1080p"},
    {2560, 1440, "1440p"},
    {3840, 2160, "2160p"},
};
static const int FPS_OPTIONS[]    = {30, 60};
static const int BITRATE_OPTIONS[] = {5000, 10000, 15000, 25000, 35000, 45000};
static const char *CODEC_OPTIONS[] = {"h264", "h265", "h265_hdr"};
static const char *CODEC_LABELS[]  = {"H.264 (AVC)", "H.265 (HEVC)", "H.265 HDR"};
static const char *LOG_LEVEL_STRS[]   = {"off","error","warning","info","verbose","debug"};
static const char *LOG_LEVEL_LABELS[] = {"Off","Error","Warning","Info","Verbose","Debug"};

static const char *ui_log_level_to_string(int mask)
{
    if (mask == 0) return "off";
    if (mask == 16) return "error";
    if ((mask & (16|8|4|2|1)) == (16|8|4|2|1)) return "debug";
    if ((mask & (16|8|4|2))   == (16|8|4|2))   return "verbose";
    if ((mask & (16|8|4))     == (16|8|4))     return "info";
    if ((mask & (16|8))       == (16|8))       return "warning";
    return "warning";
}

static int ui_log_level_from_string(const char *s)
{
    if (!s || !s[0] || !strcmp(s,"off"))     return 0;
    if (!strcmp(s,"error"))                  return 16;
    if (!strcmp(s,"warning"))                return 16|8;
    if (!strcmp(s,"info"))                   return 16|8|4;
    if (!strcmp(s,"verbose"))                return 16|8|4|2;
    if (!strcmp(s,"debug"))                  return 16|8|4|2|1;
    return 16|8;
}

static int ui_find_resolution_idx(const AppConfig *cfg)
{
    int w = cfg ? cfg->video_width : 1920, h = cfg ? cfg->video_height : 1080;
    for (int i = 0; i < (int)(sizeof(RES_OPTIONS)/sizeof(RES_OPTIONS[0])); i++)
        if (RES_OPTIONS[i].w == w && RES_OPTIONS[i].h == h) return i;
    return 1;
}
static int ui_find_fps_idx(const AppConfig *cfg)
{
    int fps = cfg ? cfg->video_fps : 60;
    for (int i = 0; i < (int)(sizeof(FPS_OPTIONS)/sizeof(FPS_OPTIONS[0])); i++)
        if (FPS_OPTIONS[i] == fps) return i;
    return 1;
}
static int ui_find_bitrate_idx(const AppConfig *cfg)
{
    int br = cfg ? cfg->video_bitrate : 15000;
    for (int i = 0; i < (int)(sizeof(BITRATE_OPTIONS)/sizeof(BITRATE_OPTIONS[0])); i++)
        if (BITRATE_OPTIONS[i] == br) return i;
    int best = 2, best_diff = 1000000;
    for (int i = 0; i < (int)(sizeof(BITRATE_OPTIONS)/sizeof(BITRATE_OPTIONS[0])); i++) {
        int d = BITRATE_OPTIONS[i] - br; if (d < 0) d = -d;
        if (d < best_diff) { best_diff = d; best = i; }
    }
    return best;
}
static int ui_find_codec_idx(const AppConfig *cfg)
{
    const char *c = (cfg && cfg->video_codec) ? cfg->video_codec : "h265";
    for (int i = 0; i < 3; i++) if (!strcmp(CODEC_OPTIONS[i], c)) return i;
    return 1;
}
static int ui_find_log_level_idx(const AppConfig *cfg)
{
    const char *s = ui_log_level_to_string(cfg ? cfg->log_level : (16|8));
    for (int i = 0; i < 6; i++) if (!strcmp(LOG_LEVEL_STRS[i], s)) return i;
    return 2;
}

/* ── Settings rows ──────────────────────────────────────────────────────── */

typedef enum { ROW_CHOICE, ROW_TOGGLE, ROW_OPEN } RowKind;

/* On/off switch, right edge at `right`, vertically centred on `cy`. */
static void draw_switch(SDL_Renderer *r, int right, int cy, bool on, bool focused)
{
    const int w = 76, h = 40, x = right - w, y = cy - h / 2;
    Rgb track = on ? (focused ? C_LAMP_INK : C_OK) : (focused ? mix(C_LAMP, C_LAMP_INK, 0.35f) : C_LINE);
    Rgb knob  = on ? (focused ? C_LAMP : C_BG_BOT) : (focused ? C_LAMP_INK : C_MUTED);
    ink(r, track, 255);
    fill_rrect(r, x, y, w, h, h / 2);
    ink(r, knob, 255);
    draw_disc(r, on ? x + w - h / 2 : x + h / 2, cy, h / 2 - 6);
}

/* Label on the left, value on the right.  Focused: lit in lamp amber. */
static void draw_setting_row(SDL_Renderer *r, int x, int y, int w, int h,
                             const char *label, const char *value,
                             RowKind kind, bool on, bool focused)
{
    const int rad = 18, scale = 3;
    int ty = y + (h - 7 * scale) / 2, cy = y + h / 2;
    int right = x + w - 26;

    if (focused) {
        glow_rrect(r, x, y, w, h, rad, C_LAMP);
        ink(r, C_LAMP, 255);
        fill_rrect(r, x, y, w, h, rad);
    }
    ink(r, focused ? C_LAMP_INK : C_TEXT, 255);
    draw_text_ex(r, x + 26, ty, label, scale, focused, 30);

    if (kind == ROW_TOGGLE) {
        draw_switch(r, right, cy, on, focused);
        ink(r, focused ? C_LAMP_INK : C_MUTED, 255);
        draw_text_right(r, right - 76 - 20, ty, on ? "On" : "Off", scale, focused);
    } else if (kind == ROW_OPEN) {
        ink(r, focused ? C_LAMP_INK : C_MUTED, 255);
        draw_icon(r, IC_CHEV_R, right - 14, cy, 34);
        draw_text_right(r, right - 40, ty, value ? value : "", scale, focused);
    } else if (value) {
        if (focused) {
            ink(r, C_LAMP_INK, 255);
            draw_icon(r, IC_CHEV_R, right - 14, cy, 34);
            int vx = right - 38;
            draw_text_right(r, vx, ty, value, scale, 1);
            draw_icon(r, IC_CHEV_L, vx - text_width(value, scale) - 24, cy, 34);
        } else {
            ink(r, C_MUTED, 255);
            draw_text_right(r, right - 38, ty, value, scale, 0);
        }
    }
}

/* What each setting does, shown beside the list. */
static const char *SETTING_HELP[SET_COUNT][2] = {
    [SET_RESOLUTION]    = { "Resolution", "The picture size the PS5 streams. 1080p is recommended: 4K needs a very fast network and adds lag." },
    [SET_FPS]           = { "Frame rate", "60 fps feels smoother. 30 fps needs less bandwidth." },
    [SET_BITRATE]       = { "Bitrate", "Higher looks sharper but needs a faster, steadier network. Lower it if the picture stutters." },
    [SET_CODEC]         = { "Codec", "H.265 gives a better picture at the same bitrate. HDR also needs an HDR game and TV." },
    [SET_PS5]           = { "PS5 mode", "On for a PS5. Turn it off only to stream from a PS4." },
    [SET_WAKE_ON_START] = { "Wake on start", "Wake the PS5 from rest mode when you connect." },
    [SET_SLEEP_ON_EXIT] = { "Sleep on exit", "Put the PS5 in rest mode when you leave the stream from this app." },
    [SET_DS_EFFECTS]    = { "DualSense effects", "Rumble and adaptive triggers. Beta: on some TVs the controller stops responding once rumble starts." },
    [SET_DS_TEST]       = { "DualSense rumble test", "Send test patterns to the controller and watch whether it keeps responding." },
    [SET_LOG_LEVEL]     = { "Log level", "How much goes into /tmp/chiaki.log. Raise it only when chasing a problem." },
    [SET_RETURN]        = { "Return", "Back to the main screen. Each change is saved as you make it." },
};

static void ui_render_settings_screen(SDL_Renderer *r,
                                      const AppConfig *cfg,
                                      int focus,
                                      const char *msg,
                                      int res_idx, int fps_idx,
                                      int br_idx,  int codec_idx,
                                      int log_idx)
{
    draw_backdrop(r, SCREEN_W, SCREEN_H);

    /* ── Left: title and help for the focused row ────────────────────────── */
    const int LX = MARGIN_X, LW = 600;
    draw_wordmark(r, LX, MARGIN_Y, 4);
    ink(r, C_TEXT, 255);
    draw_bold(r, LX, 156, "Settings", 9);

    if (focus >= 0 && focus < SET_COUNT && SETTING_HELP[focus][0]) {
        int y = 300;
        ink(r, C_LAMP, 255);
        fill_rrect(r, LX, y, 48, 6, 3);
        y += 36;
        ink(r, C_TEXT, 255);
        y += wrap_text(r, LX, y, LW, SETTING_HELP[focus][0], 4, 1, 44, true) * 44 + 16;
        ink(r, C_MUTED, 255);
        wrap_text(r, LX, y, LW, SETTING_HELP[focus][1], 3, 0, 38, true);
    }

    /* Message (e.g. "Saved.") */
    if (msg && msg[0]) {
        bool bad = strstr(msg, "ail") != NULL;
        int my = HINT_Y - 84;
        draw_badge(r, LX + 18, my + 10, 18, bad ? C_ERR : C_OK, C_BG_BOT,
                   bad ? IC_CROSS : IC_CHECK);
        ink(r, bad ? C_ERR : C_OK, 255);
        draw_text(r, LX + 56, my, strcmp(msg, "Saved.") == 0 ? "Saved to config.json" : msg, 3);
    }

    /* ── Right: the list ─────────────────────────────────────────────────── */
    const int RX = 780, RW = SCREEN_W - MARGIN_X - RX;
    const int ROW_H = 58, ROW_GAP = 4, HEAD_H = 44, GROUP_GAP = 14;
    int ry = MARGIN_Y - 6;
    char vbuf[64];

    /* Group: Video */
    ink(r, C_MUTED, 255);
    draw_bold(r, RX + 26, ry + 8, "Video", 3); ry += HEAD_H;

    snprintf(vbuf, sizeof(vbuf), "%s  (%dx%d)",
             RES_OPTIONS[res_idx].label, RES_OPTIONS[res_idx].w, RES_OPTIONS[res_idx].h);
    draw_setting_row(r, RX, ry, RW, ROW_H, "Resolution", vbuf, ROW_CHOICE, false, focus == SET_RESOLUTION);
    ry += ROW_H + ROW_GAP;

    snprintf(vbuf, sizeof(vbuf), "%d fps", FPS_OPTIONS[fps_idx]);
    draw_setting_row(r, RX, ry, RW, ROW_H, "Frame Rate", vbuf, ROW_CHOICE, false, focus == SET_FPS);
    ry += ROW_H + ROW_GAP;

    snprintf(vbuf, sizeof(vbuf), "%d kbps", BITRATE_OPTIONS[br_idx]);
    draw_setting_row(r, RX, ry, RW, ROW_H, "Bitrate", vbuf, ROW_CHOICE, false, focus == SET_BITRATE);
    ry += ROW_H + ROW_GAP;

    draw_setting_row(r, RX, ry, RW, ROW_H, "Codec", CODEC_LABELS[codec_idx], ROW_CHOICE, false, focus == SET_CODEC);
    ry += ROW_H + GROUP_GAP;

    /* Group: Session */
    ink(r, C_MUTED, 255);
    draw_bold(r, RX + 26, ry + 8, "Session", 3); ry += HEAD_H;

    draw_setting_row(r, RX, ry, RW, ROW_H, "PS5 Mode", NULL, ROW_TOGGLE,
                     cfg && cfg->ps5, focus == SET_PS5);
    ry += ROW_H + ROW_GAP;

    draw_setting_row(r, RX, ry, RW, ROW_H, "Wake on Start", NULL, ROW_TOGGLE,
                     cfg && cfg->wakeup, focus == SET_WAKE_ON_START);
    ry += ROW_H + ROW_GAP;

    draw_setting_row(r, RX, ry, RW, ROW_H, "Sleep on Exit", NULL, ROW_TOGGLE,
                     cfg && cfg->sleep_on_exit, focus == SET_SLEEP_ON_EXIT);
    ry += ROW_H + GROUP_GAP;

    /* Group: Developer */
    ink(r, C_MUTED, 255);
    draw_bold(r, RX + 26, ry + 8, "Developer", 3); ry += HEAD_H;

    /* Replaces the old "HW Decoder (unused)" row; hw_decode is still kept
     * in config.json but no longer shown. */
    draw_setting_row(r, RX, ry, RW, ROW_H, "DualSense Effects (beta)", NULL, ROW_TOGGLE,
                     cfg && cfg->dualsense_effects, focus == SET_DS_EFFECTS);
    ry += ROW_H + ROW_GAP;

    draw_setting_row(r, RX, ry, RW, ROW_H, "DualSense Rumble Test", "Open", ROW_OPEN,
                     false, focus == SET_DS_TEST);
    ry += ROW_H + ROW_GAP;

    draw_setting_row(r, RX, ry, RW, ROW_H, "Log Level", LOG_LEVEL_LABELS[log_idx],
                     ROW_CHOICE, false, focus == SET_LOG_LEVEL);
    ry += ROW_H + GROUP_GAP + 6;

    /* Return button */
    draw_button(r, RX, ry, RW, 62, "Return", focus == SET_RETURN, true, C_BG_BOT);

    /* ── Key hints ──────────────────────────────────────────────────────── */
    static const char *const H[] = { "Up / Down", "Choose", "Left / Right", "Change",
                                     "Red / Back", "Return" };
    draw_hints(r, MARGIN_X, HINT_Y, H, 3);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Loading screen
 * ══════════════════════════════════════════════════════════════════════════ */

void ui_render_loading(SDL_Renderer *r, const char *base_text)
{
    int sw = SCREEN_W, sh = SCREEN_H;
    (void)SDL_GetRendererOutputSize(r, &sw, &sh);

    draw_backdrop(r, sw, sh);
    draw_wordmark(r, MARGIN_X, MARGIN_Y, 4);

    if (!base_text) base_text = "Loading";
    int cx = sw / 2, cy = sh / 2 - 60;

    /* Twelve dots chasing round a ring */
    Uint32 t = SDL_GetTicks();
    int head = (int)((t / 70) % 12);
    for (int i = 0; i < 12; i++) {
        int age = (12 + head - i) % 12;          /* 0 = newest */
        float a = 6.2831853f * i / 12.0f;
        int dx = (int)(sinf(a) * 64.0f), dy = (int)(-cosf(a) * 64.0f);
        ink(r, age < 6 ? C_LAMP : C_LINE, age < 6 ? 255 - age * 38 : 255);
        draw_disc(r, cx + dx, cy + dy, age == 0 ? 11 : 8);
    }

    /* Message with animated dots; centred on the text without dots */
    int dot_count = (int)((t / 400) % 4);
    char msg[256];
    snprintf(msg, sizeof(msg), "%s%.*s", base_text, dot_count, "...");
    const int scale = 6;
    ink(r, C_TEXT, 255);
    draw_bold(r, cx - text_width(base_text, scale) / 2, cy + 130, msg, scale);

    ink(r, C_MUTED, 255);
    draw_text_centered(r, cx, cy + 210, "Please wait", 3, 0);
}

void ui_render_message(SDL_Renderer *r, const char *title, const char *detail)
{
    int sw = SCREEN_W, sh = SCREEN_H;
    (void)SDL_GetRendererOutputSize(r, &sw, &sh);

    draw_backdrop(r, sw, sh);
    draw_wordmark(r, MARGIN_X, MARGIN_Y, 4);

    /* Left-aligned block, vertically centred */
    const int x = 240, w = sw - x - 240;
    const int TS = 9, TL = 104;           /* title scale / line height */
    const int DS = 4, DL = 52;            /* detail */
    int tl = wrap_text(r, 0, 0, w, title ? title : "", TS, 1, TL, false);
    int dl = detail ? wrap_text(r, 0, 0, w, detail, DS, 0, DL, false) : 0;
    int total = 96 + 44 + tl * TL + 24 + dl * DL;
    int y = (sh - total) / 2 - 30;

    ink(r, C_ERR, 40);
    draw_disc(r, x + 48, y + 48, 60);
    draw_badge(r, x + 48, y + 48, 48, C_ERR, C_BG_TOP, IC_BANG);
    y += 96 + 44;

    ink(r, C_TEXT, 255);
    wrap_text(r, x, y, w, title ? title : "", TS, 1, TL, true);
    y += tl * TL + 24;

    /* Detail: one line per '\n'-separated segment, wrapped if long. */
    ink(r, C_MUTED, 255);
    if (detail) wrap_text(r, x, y, w, detail, DS, 0, DL, true);

    static const char *const H[] = { "Any button", "Continue" };
    draw_hints(r, x, HINT_Y, H, 1);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Connection checklist
 * ══════════════════════════════════════════════════════════════════════════ */

/* The node of one step on the timeline. */
static void draw_step_node(SDL_Renderer *r, int cx, int cy, UiStepState st, Uint32 t)
{
    const int rad = 28;
    switch (st) {
    case UI_STEP_DONE:    draw_badge(r, cx, cy, rad, C_OK,   C_BG_BOT, IC_CHECK); break;
    case UI_STEP_FAILED:  draw_badge(r, cx, cy, rad, C_ERR,  C_BG_BOT, IC_CROSS); break;
    case UI_STEP_WARN:    draw_badge(r, cx, cy, rad, C_WARN, C_BG_BOT, IC_BANG);  break;
    case UI_STEP_SKIPPED: draw_badge(r, cx, cy, rad, C_RAISED, C_MUTED, IC_DASH); break;
    case UI_STEP_ACTIVE: {
        /* soft pulse + a dot running round the ring */
        float ph = (t % 1600) / 1600.0f;
        int pulse = (int)(40 + 50 * (ph < 0.5f ? ph * 2 : (1 - ph) * 2));
        ink(r, C_DUSK, pulse);
        draw_disc(r, cx, cy, rad + 10);
        ink(r, C_BG_BOT, 255);
        draw_disc(r, cx, cy, rad);
        ink(r, C_DUSK, 255);
        draw_ring(r, cx, cy, rad, 4);
        float a = 6.2831853f * ((t % 1000) / 1000.0f);
        draw_disc(r, cx + (int)(sinf(a) * (rad - 2)), cy - (int)(cosf(a) * (rad - 2)), 7);
        draw_disc(r, cx, cy, 7);
        break;
    }
    default:
        ink(r, C_BG_BOT, 255);
        draw_disc(r, cx, cy, rad);
        ink(r, C_LINE, 255);
        draw_ring(r, cx, cy, rad, 3);
        break;
    }
}

void ui_render_steps(SDL_Renderer *r, const char *title, const UiStep *steps,
                     int count, const char *footer)
{
    int sw = SCREEN_W, sh = SCREEN_H;
    (void)SDL_GetRendererOutputSize(r, &sw, &sh);

    draw_backdrop(r, sw, sh);
    draw_wordmark(r, MARGIN_X, MARGIN_Y, 4);

    ink(r, C_TEXT, 255);
    draw_bold(r, MARGIN_X, 150, title ? title : "Connecting", 7);

    /* Split the footer: the last line is the key hint at the bottom, any
     * lines before it are advice, shown in a card beside the steps. */
    char advice[512] = "";
    char last[160] = "";
    if (footer) {
        const char *nl = strrchr(footer, '\n');
        const char *tail = nl ? nl + 1 : footer;
        snprintf(last, sizeof(last), "%s", tail);
        if (nl) {
            size_t n = (size_t)(nl - footer);
            while (n > 0 && footer[n - 1] == '\n') n--;
            if (n >= sizeof(advice)) n = sizeof(advice) - 1;
            memcpy(advice, footer, n);
            advice[n] = '\0';
            /* The lines were broken for a wide centred layout; let them
             * re-wrap in the card (a blank line still splits paragraphs). */
            for (size_t i = 0; i < n; i++)
                if (advice[i] == '\n' && advice[i + 1] != '\n' &&
                    (i == 0 || advice[i - 1] != '\n'))
                    advice[i] = ' ';
        }
    }

    /* Timeline */
    const int X = MARGIN_X, NODE = 28, TX = X + 2 * NODE + 36;
    const int TW = 1040 - TX;               /* text column */
    Uint32 t = SDL_GetTicks();

    /* Measure each row so details can wrap to two lines. */
    int heights[16];
    if (count > 16) count = 16;
    int total = 0;
    for (int i = 0; i < count; i++) {
        int dl = steps[i].detail[0] ? wrap_text(r, 0, 0, TW, steps[i].detail, 3, 0, 32, false) : 0;
        if (dl > 3) dl = 3;
        heights[i] = 56 + dl * 32 + 30;
        if (heights[i] < 108) heights[i] = 108;
        total += heights[i];
    }
    int y = 290;
    int room = HINT_Y - 40 - y;
    if (total > room && count > 0) {        /* squeeze the gaps if needed */
        int cut = (total - room) / count + 1;
        for (int i = 0; i < count; i++) heights[i] -= cut;
    }

    /* Connecting lines first, under the nodes */
    int yy = y;
    for (int i = 0; i + 1 < count; i++) {
        bool done = steps[i].state == UI_STEP_DONE || steps[i].state == UI_STEP_SKIPPED;
        ink(r, done ? C_OK : C_LINE, done ? 160 : 255);
        fill_rect(r, X + NODE - 2, yy + NODE * 2 + 6, 4, heights[i] - NODE * 2 - 12);
        yy += heights[i];
    }

    for (int i = 0; i < count; i++) {
        const UiStep *s = &steps[i];
        draw_step_node(r, X + NODE, y + NODE, s->state, t);

        bool dim = s->state == UI_STEP_PENDING || s->state == UI_STEP_SKIPPED;
        ink(r, dim ? C_FAINT : C_TEXT, 255);
        draw_text_ex(r, TX, y + 8, s->label ? s->label : "", 4,
                     s->state == UI_STEP_ACTIVE || s->state == UI_STEP_FAILED, 40);

        if (s->detail[0]) {
            switch (s->state) {
            case UI_STEP_FAILED: ink(r, C_ERR, 255);   break;
            case UI_STEP_WARN:   ink(r, C_WARN, 255);  break;
            case UI_STEP_ACTIVE: ink(r, C_DUSK, 255);  break;
            default:             ink(r, C_MUTED, 255); break;
            }
            wrap_text(r, TX, y + 56, TW, s->detail, 3, 0, 32, true);
        }
        y += heights[i];
    }

    /* Advice card */
    if (advice[0]) {
        const int AX = 1120, AW = sw - MARGIN_X - AX, PAD = 44;
        int al = wrap_text(r, 0, 0, AW - 2 * PAD, advice, 3, 0, 40, false);
        int ah = PAD + 36 + 26 + al * 40 + PAD - 8;
        int ay = 290;
        ink(r, C_SURFACE, 235);
        fill_rrect(r, AX, ay, AW, ah, 28);
        ink(r, C_LAMP, 255);
        fill_rrect(r, AX + PAD, ay + PAD, 48, 6, 3);
        ink(r, C_TEXT, 255);
        draw_bold(r, AX + PAD, ay + PAD + 26, "What to try", 4);
        ink(r, C_TEXT, 255);
        wrap_text(r, AX + PAD, ay + PAD + 26 + 28 + 32, AW - 2 * PAD, advice, 3, 0, 40, true);
    }

    if (last[0]) {
        ink(r, C_LAMP, 255);
        draw_disc(r, MARGIN_X + 8, HINT_Y + 22, 7);
        ink(r, C_MUTED, 255);
        draw_text(r, MARGIN_X + 32, HINT_Y + 12, last, 3);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Stats overlay
 * ══════════════════════════════════════════════════════════════════════════ */

void ui_render_stats_overlay(SDL_Renderer *r, const char *text)
{
    if (!r || !text || !text[0]) return;

    int sw = SCREEN_W, sh = SCREEN_H;
    (void)SDL_GetRendererOutputSize(r, &sw, &sh);

    const int scale  = 2;
    const int pad    = 26;
    const int line_h = 28;

    /* Measure */
    int lines = 1, maxw = 0;
    for (const char *p = text; *p; p++) {
        if (p == text || p[-1] == '\n') {
            int w = text_width(p, scale);
            if (w > maxw) maxw = w;
        }
        if (*p == '\n' && p[1]) lines++;
    }

    int box_w = maxw + pad * 2;
    int box_h = pad * 2 + 8 + lines * line_h - (line_h - 7 * scale);
    if (box_w > sw - 80) box_w = sw - 80;
    if (box_h > sh - 80) box_h = sh - 80;

    int x = 40, y = 40;

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    ink(r, C_BG_BOT, 210);
    fill_rrect(r, x, y, box_w, box_h, 22);

    /* First line is the heading; the rest are "Key: value" */
    int ly = y + pad;
    const char *p = text;
    for (int i = 0; i < lines && *p; i++) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        char line[160];
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';

        if (i == 0) {
            ink(r, C_LAMP, 255);
            draw_bold(r, x + pad, ly, line, scale);
            ly += line_h + 8;
        } else {
            char *colon = strchr(line, ':');
            if (colon && colon[1]) {
                size_t kl = (size_t)(colon - line) + 1;
                char key[160];
                memcpy(key, line, kl);
                key[kl] = '\0';
                ink(r, C_MUTED, 255);
                draw_text(r, x + pad, ly, key, scale);
                ink(r, C_TEXT, 255);
                draw_bold(r, x + pad + text_advance(key, scale), ly, colon + 1, scale);
            } else {
                ink(r, C_TEXT, 255);
                draw_bold(r, x + pad, ly, line, scale);
            }
            ly += line_h;
        }
        if (!nl) break;
        p = nl + 1;
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Startup hint overlay
 * ══════════════════════════════════════════════════════════════════════════ */

void ui_render_hint(SDL_Renderer *r, const char *text, float opacity)
{
    if (!r || !text || !text[0] || opacity <= 0.0f) return;

    int sw = SCREEN_W, sh = SCREEN_H;
    (void)SDL_GetRendererOutputSize(r, &sw, &sh);
    (void)sh;

    if (opacity > 1.0f) opacity = 1.0f;
    const int scale = 3, h = 64;
    int tw = text_width(text, scale);
    int box_w = tw + 40 + 28 + 36;
    if (box_w > sw - 80) box_w = sw - 80;
    int x = 40, y = 40;

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    ink(r, C_BG_BOT, (int)(205.0f * opacity));
    fill_rrect(r, x, y, box_w, h, h / 2);
    ink(r, C_LAMP, (int)(255.0f * opacity));
    draw_disc(r, x + 34, y + h / 2, 8);
    ink(r, C_TEXT, (int)(255.0f * opacity));
    draw_text(r, x + 34 + 28, y + (h - 7 * scale) / 2, text, scale);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Shared helpers (config / validation)
 * ══════════════════════════════════════════════════════════════════════════ */

static bool ui_has_keys(const AppConfig *cfg)
{
    return cfg
        && cfg->psn_account_id_b64 && cfg->psn_account_id_b64[0]
        && cfg->registered_key_b64 && cfg->registered_key_b64[0]
        && cfg->rp_key_b64 && cfg->rp_key_b64[0]
        && strlen(cfg->registered_key_b64) >= 8;
}

static bool ui_valid_ipv4(const char *s)
{
    if (!s || !s[0]) return false;
    struct in_addr a;
    return inet_pton(AF_INET, s, &a) == 1;
}

bool ui_write_host(const char *config_path, const char *host)
{
    if (!config_path || !host || !host[0]) return false;
    struct json_object *root = json_object_from_file(config_path);
    if (!root) root = json_object_new_object();
    json_object_object_del(root, "host");
    json_object_object_add(root, "host", json_object_new_string(host));
    int rc = json_object_to_file_ext(config_path, root, JSON_C_TO_STRING_PRETTY);
    json_object_put(root);
    return rc == 0;
}

static bool ui_write_settings_json(const char *config_path, const AppConfig *cfg)
{
    if (!config_path || !cfg) return false;
    struct json_object *root = json_object_from_file(config_path);
    if (!root) root = json_object_new_object();

#define SET_INT(k, v)  json_object_object_del(root, k); \
                       json_object_object_add(root, k, json_object_new_int(v))
#define SET_BOOL(k, v) json_object_object_del(root, k); \
                       json_object_object_add(root, k, json_object_new_boolean(v))
#define SET_STR(k, v)  json_object_object_del(root, k); \
                       json_object_object_add(root, k, json_object_new_string(v))

    SET_INT ("video_width",   cfg->video_width);
    SET_INT ("video_height",  cfg->video_height);
    SET_INT ("video_fps",     cfg->video_fps);
    SET_INT ("video_bitrate", cfg->video_bitrate);
    SET_BOOL("ps5",           cfg->ps5);
    SET_BOOL("hw_decode",     cfg->hw_decode);
    SET_BOOL("wakeup",        cfg->wakeup);
    SET_BOOL("sleep_on_exit", cfg->sleep_on_exit);
    SET_BOOL("dualsense_effects", cfg->dualsense_effects);
    SET_STR ("video_codec",   (cfg->video_codec && cfg->video_codec[0]) ? cfg->video_codec : "h265");
    SET_STR ("log_level",     ui_log_level_to_string(cfg->log_level));

#undef SET_INT
#undef SET_BOOL
#undef SET_STR

    int rc = json_object_to_file_ext(config_path, root, JSON_C_TO_STRING_PRETTY);
    json_object_put(root);
    return rc == 0;
}

static void ui_reload_cfg(AppConfig *cfg, const char *config_path)
{
    if (!cfg) return;
    config_free(cfg);
    (void)config_load(cfg, config_path);
}

static void ui_build_ini_path(const char *config_path, char *out, size_t outlen)
{
    if (!out || outlen == 0) return;
    out[0] = '\0';
    if (!config_path) { snprintf(out, outlen, "chiaki-ng-Default.ini"); return; }
    const char *slash = strrchr(config_path, '/');
    if (!slash) { snprintf(out, outlen, "chiaki-ng-Default.ini"); return; }
    size_t dirlen = (size_t)(slash - config_path);
    if (dirlen + 1 >= outlen) dirlen = outlen - 2;
    memcpy(out, config_path, dirlen); out[dirlen] = '\0';
    snprintf(out + dirlen, outlen - dirlen, "/chiaki-ng-Default.ini");
}

static void ui_set_codec(AppConfig *cfg, const char *codec)
{
    if (!cfg) return;
    if (!codec) codec = "h265";
    if (cfg->video_codec && !strcmp(cfg->video_codec, codec)) return;
    free(cfg->video_codec);
    cfg->video_codec = strdup(codec);
}

static void ui_apply_settings_indices(AppConfig *cfg,
                                      int res_idx, int fps_idx,
                                      int br_idx,  int codec_idx, int log_idx)
{
    if (!cfg) return;
    if (res_idx   < 0 || res_idx   >= (int)(sizeof(RES_OPTIONS)/sizeof(RES_OPTIONS[0]))) res_idx   = 1;
    if (fps_idx   < 0 || fps_idx   >= (int)(sizeof(FPS_OPTIONS)/sizeof(FPS_OPTIONS[0]))) fps_idx   = 1;
    if (br_idx    < 0 || br_idx    >= (int)(sizeof(BITRATE_OPTIONS)/sizeof(BITRATE_OPTIONS[0]))) br_idx = 2;
    if (codec_idx < 0 || codec_idx >= 3) codec_idx = 1;
    if (log_idx   < 0 || log_idx   >= 6) log_idx   = 2;

    cfg->video_width   = RES_OPTIONS[res_idx].w;
    cfg->video_height  = RES_OPTIONS[res_idx].h;
    cfg->video_fps     = FPS_OPTIONS[fps_idx];
    cfg->video_bitrate = BITRATE_OPTIONS[br_idx];
    ui_set_codec(cfg, CODEC_OPTIONS[codec_idx]);
    cfg->log_level = ui_log_level_from_string(LOG_LEVEL_STRS[log_idx]);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Settings event loop
 * ══════════════════════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════════════════════
 * DualSense rumble test (Settings > DualSense Rumble Test)
 * Sends test patterns to the controller and shows, live, whether it keeps
 * sending input.  Driven by the TV remote: the controller may stop working.
 * ══════════════════════════════════════════════════════════════════════════ */

static InputContext *g_ui_input = NULL;

void ui_set_input(InputContext *ctx)
{
    g_ui_input = ctx;
}

static void ui_render_rumble_test(SDL_Renderer *r, int focus, const DsTestStatus *st,
                                  unsigned rate)
{
    char buf[160];

    draw_backdrop(r, SCREEN_W, SCREEN_H);
    draw_wordmark(r, MARGIN_X, MARGIN_Y, 4);
    ink(r, C_TEXT, 255);
    draw_bold(r, MARGIN_X, 136, "DualSense rumble test", 6);
    ink(r, C_MUTED, 255);
    draw_text(r, MARGIN_X, 202, "Use the TV remote here: the controller may stop responding during a test.", 3);

    /* ── Left: the tests ─────────────────────────────────────────────────── */
    const int LX = MARGIN_X, LW = 860, Y0 = 268;
    const int ROW_H = 66, ROW_GAP = 8;
    int ry = Y0;
    for (int i = 0; i < input_ds_test_count(); i++) {
        const char *v = NULL;
        Rgb vc = C_MUTED;
        if (st->test == i) {
            switch (st->result) {
            case DS_TEST_RUNNING: v = "Running";  vc = C_DUSK; break;
            case DS_TEST_PASSED:  v = "Passed";   vc = C_OK;   break;
            case DS_TEST_SILENT:  v = "FROZE";    vc = C_ERR;  break;
            case DS_TEST_NO_FULL: v = "No input"; vc = C_ERR;  break;
            case DS_TEST_STOPPED: v = "Stopped";  vc = C_MUTED; break;
            case DS_TEST_NO_PAD:  v = "No pad";   vc = C_ERR;  break;
            default: break;
            }
        }
        bool f = focus == i;
        if (f) {
            glow_rrect(r, LX, ry, LW, ROW_H, 18, C_LAMP);
            ink(r, C_LAMP, 255);
            fill_rrect(r, LX, ry, LW, ROW_H, 18);
        }
        ink(r, f ? C_LAMP_INK : C_TEXT, 255);
        draw_text_ex(r, LX + 26, ry + (ROW_H - 21) / 2, input_ds_test_name(i), 3, f, 30);
        if (v) {
            int cw = text_width(v, 3) + 40, cx = LX + LW - 16 - cw;
            ink(r, f ? C_LAMP_INK : vc, 255);
            fill_rrect(r, cx, ry + 11, cw, ROW_H - 22, (ROW_H - 22) / 2);
            ink(r, f ? C_LAMP : C_BG_BOT, 255);
            draw_bold(r, cx + 20, ry + (ROW_H - 21) / 2, v, 3);
        }
        ry += ROW_H + ROW_GAP;
    }

    /* ── Right: live status ──────────────────────────────────────────────── */
    const int RX = LX + LW + 48, RW = SCREEN_W - MARGIN_X - RX;
    const int RH = HINT_Y - 40 - Y0, PAD = 36;
    ink(r, C_SURFACE, 235);
    fill_rrect(r, RX, Y0, RW, RH, 28);
    int x = RX + PAD, w = RW - 2 * PAD, y = Y0 + PAD;

    if (!st->present) {
        draw_badge(r, x + 22, y + 22, 22, C_ERR, C_SURFACE, IC_CROSS);
        ink(r, C_ERR, 255);
        draw_bold(r, x + 62, y + 8, "No DualSense found", 4);
        y += 66;
        ink(r, C_MUTED, 255);
        draw_text(r, x, y, "Press the PS button to connect it.", 3);
        y += 56;
    } else {
        ink(r, C_MUTED, 255);
        snprintf(buf, sizeof(buf), "%s, %s reports", st->path,
                 st->full_mode ? "full" : "simple");
        draw_text(r, x, y, buf, 3);
        y += 42;

        /* The live input rate is the thing to watch */
        snprintf(buf, sizeof(buf), "%u", rate);
        ink(r, rate > 0 ? C_OK : C_ERR, 255);
        draw_bold(r, x, y, buf, 7);
        ink(r, C_MUTED, 255);
        draw_text(r, x + text_width(buf, 7) + 20, y + 28, "input reports per second", 3);
        y += 49 + 20;

        ink(r, C_FAINT, 255);
        snprintf(buf, sizeof(buf), "Stick %6d %6d   Buttons %08x",
                 st->lx, st->ly, (unsigned)st->buttons);
        draw_text(r, x, y, buf, 2);
        y += 26;
        draw_text(r, x, y, "Move a stick or press a button to check input.", 2);
        y += 36;
    }

    ink(r, C_LINE, 255);
    hline(r, x, y, w);
    y += 24;

    if (st->test >= 0) {
        ink(r, C_TEXT, 255);
        draw_bold(r, x, y, input_ds_test_name(st->test), 3);
        y += 33;
        ink(r, C_MUTED, 255);
        snprintf(buf, sizeof(buf), "%ld.%ld s, %u reports sent", st->elapsed_ms / 1000,
                 (st->elapsed_ms % 1000) / 100, st->test_writes);
        draw_text(r, x, y, buf, 3);
        y += 45;

        const char *title = NULL, *line1 = NULL, *line2 = NULL;
        bool bad = false;
        switch (st->result) {
        case DS_TEST_RUNNING:
            ink(r, C_DUSK, 255);
            draw_bold(r, x, y, "Running... watch the input rate.", 3);
            break;
        case DS_TEST_PASSED:
            title = "Passed";
            line1 = "The controller kept sending input.";
            break;
        case DS_TEST_STOPPED:
            title = "Stopped";
            line1 = "Stopped by you; the controller was still fine.";
            break;
        case DS_TEST_SILENT:
            bad = true;
            title = "Controller froze";
            snprintf(buf, sizeof(buf), "It stopped sending input %ld.%ld s in.",
                     st->fail_ms / 1000, (st->fail_ms % 1000) / 100);
            line1 = buf;
            line2 = st->probe[0] ? st->probe : "Asking the controller...";
            break;
        case DS_TEST_NO_FULL:
            bad = true;
            title = "No full reports";
            line1 = "The controller didn't switch to full reports.";
            break;
        case DS_TEST_NO_PAD:
            bad = true;
            title = "No controller";
            line1 = "Connect the DualSense first.";
            break;
        default: break;
        }
        if (title) {
            Rgb c = bad ? C_ERR : st->result == DS_TEST_STOPPED ? C_MUTED : C_OK;
            draw_badge(r, x + 22, y + 20, 22, c, C_SURFACE, bad ? IC_CROSS :
                       st->result == DS_TEST_STOPPED ? IC_DASH : IC_CHECK);
            ink(r, c, 255);
            draw_bold(r, x + 60, y + 6, title, 4);
            y += 56;
            ink(r, C_TEXT, 255);
            if (line1) y += wrap_text(r, x, y, w, line1, 3, 0, 32, true) * 32;
            ink(r, C_MUTED, 255);
            if (line2) y += 6 + wrap_text(r, x, y + 6, w, line2, 2, 0, 26, true) * 26;
            if (bad) {
                y += 14;
                ink(r, C_WARN, 255);
                wrap_text(r, x, y, w,
                          "Hold PS for 10 s to turn the controller off, press PS "
                          "to reconnect, then run the next test.", 3, 0, 32, true);
            }
        }
    } else {
        ink(r, C_TEXT, 255);
        y += wrap_text(r, x, y, w, "Pick a test and press OK. Each runs 30 s or "
                       "until the controller freezes.", 3, 0, 34, true) * 34 + 12;
        ink(r, C_MUTED, 255);
        wrap_text(r, x, y, w, "Results are logged as [RTEST] in /tmp/chiaki.log.",
                  3, 0, 34, true);
    }

    ink(r, C_FAINT, 255);
    snprintf(buf, sizeof(buf), "All tests: %u reports sent, %u failed, slowest %ld ms",
             st->writes, st->write_errors, st->slowest_write_ms);
    draw_text(r, x, Y0 + RH - PAD - 14, buf, 2);

    static const char *const H[] = { "Up / Down", "Choose test", "OK", "Start / stop",
                                     "Back", "Return" };
    draw_hints(r, MARGIN_X, HINT_Y, H, 3);
}

static void ui_run_rumble_test(SDL_Renderer *renderer)
{
    InputContext *in = g_ui_input;
    input_ds_test_open(in, true);
    int focus = 0;
    DsTestStatus st;
    input_ds_test_status(in, &st);
    unsigned last_count = st.full + st.simple, rate = 0;
    Uint32 last_tick = SDL_GetTicks();

    for (;;) {
        SDL_Event ev;
        bool quit = false;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { quit = true; break; }
            if (ev.type != SDL_KEYDOWN) continue;
            SDL_Keycode sym = ev.key.keysym.sym;
            if (ui_is_back_key(&ev.key.keysym) || sym == WEBOS_KEY_RED) { quit = true; break; }
            if (sym == SDLK_UP && focus > 0) focus--;
            else if (sym == SDLK_DOWN && focus < input_ds_test_count() - 1) focus++;
            else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                input_ds_test_status(in, &st);
                if (st.result == DS_TEST_RUNNING) input_ds_test_stop(in);
                else input_ds_test_start(in, focus);
            }
        }
        if (quit) break;

        input_ds_test_status(in, &st);
        Uint32 now = SDL_GetTicks();
        if (now - last_tick >= 1000) {
            unsigned count = st.full + st.simple;
            rate = count >= last_count ? (unsigned)((count - last_count) * 1000u / (now - last_tick)) : 0;
            last_count = count;
            last_tick = now;
        }
        ui_render_rumble_test(renderer, focus, &st, rate);
        SDL_RenderPresent(renderer);
        SDL_Delay(16);
    }

    input_ds_test_open(in, false);
    SDL_Delay(150);
    SDL_PumpEvents();
    { SDL_Event d; while (SDL_PollEvent(&d)) {} }
}

static void ui_run_settings(SDL_Renderer *renderer, AppConfig *cfg,
                             const char *config_path)
{
    if (!renderer || !cfg) return;

    int res_idx   = ui_find_resolution_idx(cfg);
    int fps_idx   = ui_find_fps_idx(cfg);
    int br_idx    = ui_find_bitrate_idx(cfg);
    int codec_idx = ui_find_codec_idx(cfg);
    int log_idx   = ui_find_log_level_idx(cfg);
    int focus     = SET_RESOLUTION;
    char msg[256] = {0};

    bool wants_exit = false;

    while (1) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { wants_exit = true; continue; }
            if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode sym = ev.key.keysym.sym;
                if (ui_is_back_key(&ev.key.keysym) || sym == WEBOS_KEY_RED) { wants_exit = true; continue; }

                if      (sym == SDLK_UP   && focus > 0)          focus--;
                else if (sym == SDLK_DOWN && focus < SET_RETURN) focus++;
                else {
                    bool fwd = (sym == SDLK_RIGHT || sym == SDLK_RETURN ||
                                sym == SDLK_KP_ENTER || sym == SDLK_SPACE);
                    bool changed = false;
                    int n;

                    if      (focus == SET_RESOLUTION)  { n = (int)(sizeof(RES_OPTIONS)/sizeof(RES_OPTIONS[0])); res_idx   = (res_idx   + (fwd?1:-1) + n) % n; changed = true; }
                    else if (focus == SET_FPS)          { n = (int)(sizeof(FPS_OPTIONS)/sizeof(FPS_OPTIONS[0])); fps_idx   = (fps_idx   + (fwd?1:-1) + n) % n; changed = true; }
                    else if (focus == SET_BITRATE)      { n = (int)(sizeof(BITRATE_OPTIONS)/sizeof(BITRATE_OPTIONS[0])); br_idx = (br_idx + (fwd?1:-1) + n) % n; changed = true; }
                    else if (focus == SET_CODEC)        { codec_idx = (codec_idx + (fwd?1:-1) + 3) % 3; changed = true; }
                    else if (focus == SET_LOG_LEVEL)    { log_idx   = (log_idx   + (fwd?1:-1) + 6) % 6; changed = true; }
                    else if (focus == SET_PS5)          { cfg->ps5         = !cfg->ps5;         changed = true; }
                    else if (focus == SET_DS_EFFECTS)   { cfg->dualsense_effects = !cfg->dualsense_effects; changed = true; }
                    else if (focus == SET_DS_TEST)      { if (fwd) ui_run_rumble_test(renderer); continue; }
                    else if (focus == SET_WAKE_ON_START){ cfg->wakeup      = !cfg->wakeup;      changed = true; }
                    else if (focus == SET_SLEEP_ON_EXIT){ cfg->sleep_on_exit = !cfg->sleep_on_exit; changed = true; }
                    else if (focus == SET_RETURN)       { wants_exit = true; continue; }

                    if (changed) {
                        ui_apply_settings_indices(cfg, res_idx, fps_idx, br_idx, codec_idx, log_idx);
                        if (!ui_write_settings_json(config_path, cfg))
                            snprintf(msg, sizeof(msg), "Failed to write config.json");
                        else
                            snprintf(msg, sizeof(msg), "Saved.");
                    }
                }
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_B ||
                    ev.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE) { wants_exit = true; continue; }

                SDL_Keycode fake_sym = 0;
                if      (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)    fake_sym = SDLK_UP;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)  fake_sym = SDLK_DOWN;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT)  fake_sym = SDLK_LEFT;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) fake_sym = SDLK_RIGHT;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_A)          fake_sym = SDLK_RETURN;

                if (fake_sym) {
                    SDL_Event fake; memset(&fake, 0, sizeof(fake));
                    fake.type = SDL_KEYDOWN; fake.key.keysym.sym = fake_sym;
                    SDL_PushEvent(&fake);
                }
            }
        }

        /* If Back/B/Return was pressed, finish draining the current event
         * batch, wait for any companion events, drain again, then return
         * cleanly to the launcher. */
        if (wants_exit) {
            SDL_Delay(150);
            SDL_PumpEvents();
            { SDL_Event _d; while (SDL_PollEvent(&_d)) {} }
            return;
        }

        ui_render_settings_screen(renderer, cfg, focus, msg,
                                   res_idx, fps_idx, br_idx, codec_idx, log_idx);
        SDL_RenderPresent(renderer);
        SDL_Delay(16);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Main registration / launcher UI
 * ══════════════════════════════════════════════════════════════════════════ */

UIResult ui_run_registration(SDL_Renderer *renderer, AppConfig *cfg,
                             const char *config_path, ChiakiLog *log)
{
    (void)log;

    /* Pre-fill IP from config */
    char ip[64] = {0};
    if (cfg && cfg->host && cfg->host[0])
        snprintf(ip, sizeof(ip), "%s", cfg->host);

    /* Focus mapping:
     *   Main page:  0=IP field, 13=Import, 14=Connect, 16=Settings
     *   Keypad:     1..12=digit keys, 15=Done
     */
    int  focus   = 0;
    bool editing = false;
    char msg[256] = {0};

    /* Start with Connect focused if already ready */
    if (ui_valid_ipv4(ip) && ui_has_keys(cfg))
        focus = 14;

    /* No system text input: on webOS it pops up the on-screen keyboard
     * (and doubles every remote digit).  The IP is typed on our own keypad
     * or with the remote's number keys, which arrive as key presses. */
    SDL_StopTextInput();

    /* Back on the main screen asks for a second press before closing the
     * app, so a stray Back (closing a keyboard, leaving a stream) doesn't. */
    bool     exit_armed = false;
    uint32_t exit_armed_at = 0;

    while (1) {
        /* Build lightweight debug status string */
        char status[256];
        snprintf(status, sizeof(status),
            "host:%s  acct:%s  rk:%s  rpk:%s  rt:%s",
            (cfg && cfg->host) ? cfg->host : "(null)",
            (cfg && cfg->psn_account_id_b64) ? "OK" : "NO",
            (cfg && cfg->registered_key_b64 && strlen(cfg->registered_key_b64) >= 8) ? "OK" : "NO",
            (cfg && cfg->rp_key_b64) ? "OK" : "NO",
            (cfg && cfg->psn_refresh_token) ? "OK" : "none");

        bool has_keys   = ui_has_keys(cfg);
        bool can_import = ui_valid_ipv4(ip);
        bool can_connect= ui_valid_ipv4(ip) && has_keys;

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) return UI_RESULT_QUIT;

            if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode sym = ev.key.keysym.sym;

                /* Back key: close keypad if open, otherwise exit launcher
                 * on a second press within 3 s. */
                if (sym == SDLK_AC_HOME) return UI_RESULT_QUIT;
                if (ui_is_back_key(&ev.key.keysym) || sym == WEBOS_KEY_RED) {
                    if (ev.key.repeat) continue;
                    if (editing) { editing = false; focus = 0; continue; }
                    if (exit_armed && SDL_GetTicks() - exit_armed_at < 3000)
                        return UI_RESULT_QUIT;
                    exit_armed = true;
                    exit_armed_at = SDL_GetTicks();
                    snprintf(msg, sizeof(msg), "Press Back again to exit.");
                    continue;
                }
                if (exit_armed) {
                    exit_armed = false;
                    if (strcmp(msg, "Press Back again to exit.") == 0) msg[0] = '\0';
                }

                /* Navigation */
                if (sym == SDLK_UP) {
                    if (editing) {
                        if (focus >= 1 && focus <= 12) {
                            int row = (focus - 1) / 3;
                            if (row > 0) focus -= 3;
                        } else if (focus == 15) {
                            focus = 10; /* "0" key */
                        }
                    } else {
                        if (focus == 13 || focus == 14) focus = 0;
                        else if (focus == 16)            focus = 13;
                    }
                } else if (sym == SDLK_DOWN) {
                    if (editing) {
                        if (focus >= 1 && focus <= 12) {
                            int row = (focus - 1) / 3;
                            if (row == 3) focus = 15;
                            else          focus += 3;
                        }
                    } else {
                        if (focus == 0)               focus = 13;
                        else if (focus == 13 || focus == 14) focus = 16;
                    }
                } else if (sym == SDLK_LEFT) {
                    if (editing) {
                        if (focus >= 1 && focus <= 12) {
                            int col = (focus - 1) % 3;
                            if (col > 0) focus--;
                        }
                    } else {
                        if (focus == 14) focus = 13;
                    }
                } else if (sym == SDLK_RIGHT) {
                    if (editing) {
                        if (focus >= 1 && focus <= 12) {
                            int col = (focus - 1) % 3;
                            if (col < 2) focus++;
                        }
                    } else {
                        if (focus == 13) focus = 14;
                    }
                }

                /* Physical keyboard IP entry */
                if (focus == 0 || editing) {
                    size_t len = strlen(ip);
                    if (sym == SDLK_BACKSPACE) {
                        if (len > 0) ip[len - 1] = '\0';
                    } else if ((sym >= SDLK_0 && sym <= SDLK_9) ||
                               (sym >= SDLK_KP_0 && sym <= SDLK_KP_9) ||
                               sym == SDLK_PERIOD || sym == SDLK_KP_PERIOD) {
                        if (len + 1 < sizeof(ip)) {
                            char c;
                            if      (sym == SDLK_PERIOD || sym == SDLK_KP_PERIOD) c = '.';
                            else if (sym >= SDLK_0 && sym <= SDLK_9)              c = '0' + (char)(sym - SDLK_0);
                            else                                                   c = '0' + (char)(sym - SDLK_KP_0);
                            ip[len] = c; ip[len + 1] = '\0';
                        }
                    }
                }

                /* Select / Activate */
                if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER || sym == SDLK_SPACE) {
                    if (editing && focus >= 1 && focus <= 12) {
                        /* Keypad digit press */
                        static const char *K[12] = {
                            "1","2","3","4","5","6","7","8","9",".","0","DEL"
                        };
                        const char *k = K[focus - 1];
                        size_t len = strlen(ip);
                        if (!strcmp(k, "DEL")) {
                            if (len > 0) ip[len - 1] = '\0';
                        } else if (len + 1 < sizeof(ip)) {
                            char c = k[0];
                            if (c == '.' || (c >= '0' && c <= '9'))
                                { ip[len] = c; ip[len + 1] = '\0'; }
                        }
                    } else if (editing && focus == 15) {
                        editing = false; focus = 0;
                    } else if (!editing && focus == 0) {
                        editing = true; focus = 1;
                    } else if (!editing && focus == 13) {
                        /* Import Config */
                        if (!ui_valid_ipv4(ip)) {
                            snprintf(msg, sizeof(msg), "Enter a valid PS5 IP address first.");
                            focus = 0; continue;
                        }
                        if (!ui_write_host(config_path, ip)) {
                            snprintf(msg, sizeof(msg), "Failed to write host to config.json");
                            continue;
                        }
                        char ini_path[512];
                        ui_build_ini_path(config_path, ini_path, sizeof(ini_path));
                        ChiakiImportResult res = config_try_import_chiaki_ini(ini_path, config_path);
                        switch (res) {
                        case CI_FILE_NOT_FOUND:
                            snprintf(msg, sizeof(msg), "chiaki-ng-Default.ini not found. Copy it to the TV first.");
                            break;
                        case CI_PARSE_ERROR:
                            snprintf(msg, sizeof(msg), "Import failed: could not parse chiaki-ng INI.");
                            break;
                        case CI_WRITE_ERROR:
                            snprintf(msg, sizeof(msg), "Import failed: could not write config.json.");
                            break;
                        case CI_SUCCESS:
                        case CI_SUCCESS_NEEDS_HOST:
                            snprintf(msg, sizeof(msg), "Import OK.  Press Connect.");
                            ui_reload_cfg(cfg, config_path);
                            if (cfg && cfg->host && cfg->host[0])
                                snprintf(ip, sizeof(ip), "%s", cfg->host);
                            if (ui_has_keys(cfg) && ui_valid_ipv4(ip))
                                focus = 14;
                            break;
                        default:
                            snprintf(msg, sizeof(msg), "Import complete.");
                            ui_reload_cfg(cfg, config_path);
                            break;
                        }
                    } else if (!editing && focus == 16) {
                        /* Settings — drains Back events internally before returning */
                        ui_run_settings(renderer, cfg, config_path);
                        ui_reload_cfg(cfg, config_path);
                        if (cfg && cfg->host && cfg->host[0])
                            snprintf(ip, sizeof(ip), "%s", cfg->host);
                        snprintf(msg, sizeof(msg), "Settings updated.");
                        focus = (ui_has_keys(cfg) && ui_valid_ipv4(ip)) ? 14 : 0;
                    } else if (!editing && focus == 14) {
                        /* Connect */
                        if (!ui_valid_ipv4(ip)) {
                            snprintf(msg, sizeof(msg), "Enter a valid PS5 IP address.");
                            focus = 0; continue;
                        }
                        if (!ui_write_host(config_path, ip)) {
                            snprintf(msg, sizeof(msg), "Failed to save host to config.json");
                            continue;
                        }
                        ui_reload_cfg(cfg, config_path);
                        if (!ui_has_keys(cfg)) {
                            snprintf(msg, sizeof(msg), "Missing registration keys. Import chiaki-ng-Default.ini first.");
                            focus = 13; continue;
                        }
                        return UI_RESULT_CONNECT;
                    }
                }

            } else if (ev.type == SDL_TEXTINPUT) {
                if (focus == 0 || editing) {
                    for (const char *p = ev.text.text; *p; p++) {
                        char c = *p;
                        if (!(isdigit((unsigned char)c) || c == '.')) continue;
                        size_t len = strlen(ip);
                        if (len + 1 < sizeof(ip)) { ip[len] = c; ip[len + 1] = '\0'; }
                    }
                }
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_B ||
                    ev.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE) {
                    /* Same as the Back key above. */
                    SDL_Event back; memset(&back, 0, sizeof(back));
                    back.type = SDL_KEYDOWN; back.key.keysym.sym = SDLK_ESCAPE;
                    SDL_PushEvent(&back);
                    continue;
                }
                SDL_Keycode fake_sym = 0;
                if      (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)    fake_sym = SDLK_UP;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)  fake_sym = SDLK_DOWN;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT)  fake_sym = SDLK_LEFT;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) fake_sym = SDLK_RIGHT;
                else if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_A)          fake_sym = SDLK_RETURN;
                if (fake_sym) {
                    SDL_Event fake; memset(&fake, 0, sizeof(fake));
                    fake.type = SDL_KEYDOWN; fake.key.keysym.sym = fake_sym;
                    SDL_PushEvent(&fake);
                }
            }
        }

        render_setup_screen(renderer, status, ip, focus, msg,
                             has_keys, can_import, can_connect, editing);
        SDL_RenderPresent(renderer);
        SDL_Delay(16);
    }
}
