/*
 * The look of the side bands, made once from the WAD's own graphics (engine side, after the WAD
 * is loaded): a floor flat, darkened, at 3x like the game's pixels; bevelled panels in the status
 * bar's greys; Doom's message font (STCFN) and the status bar's big red digits (STTNUM).
 *
 * Images are in panel layout (portrait rows), so the display task copies them row by row.
 */
#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

/* PrBoom's headers first: its boolean enum must come before stdbool's macros */
#include "doomtype.h"
#include "w_wad.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "tab5_hud.h"
#include "tab5_hud_theme.h"

static const char *TAG = "tab5_theme";

uint16_t theme_pal[256];        /* PLAYPAL 0 as RGB565 */
static uint16_t dark_pal[256];  /* the same, at 40 % */
glyph_t theme_small[64];        /* STCFN033..STCFN096 */
glyph_t theme_big[12];          /* STTNUM0..9, STTPRCNT, STTMINUS */
uint16_t *theme_left;           /* panel rows 1120..1279 */
uint16_t *theme_right[2];       /* panel rows 0..159: buttons up, buttons down */

static void decode_patch(const char *name, glyph_t *g)
{
    int lump = W_CheckNumForName(name);
    memset(g, 0, sizeof(*g));
    if (lump < 0) return;
    const uint8_t *p = W_CacheLumpNum(lump);
    int w = p[0] | p[1] << 8, h = p[2] | p[3] << 8;
    if (w <= 0 || h <= 0 || w > 64 || h > 64) goto done;
    g->px = heap_caps_malloc(w * h, MALLOC_CAP_SPIRAM);
    if (!g->px) goto done;
    memset(g->px, 0xff, w * h);         /* 0xff: transparent */
    g->w = w;
    g->h = h;
    for (int x = 0; x < w; x++) {
        const uint8_t *c = p + (p[8 + 4 * x] | p[9 + 4 * x] << 8 | p[10 + 4 * x] << 16);
        while (*c != 0xff) {
            int top = c[0], len = c[1];
            for (int i = 0; i < len && top + i < h; i++) {
                uint8_t v = c[3 + i];
                g->px[(top + i) * w + x] = v == 0xff ? 0xfe : v;
            }
            c += len + 4;
        }
    }
done:
    W_UnlockLumpNum(lump);
}

/* ------------------------------------------------------------------ drawing into band images */

static inline void img_put(uint16_t *img, int base, int lx, int ly, uint16_t c)
{
    int row = 1279 - lx - base;
    if (row >= 0 && row < 160 && (unsigned)ly < 720) img[row * 720 + ly] = c;
}

void theme_glyph(uint16_t *dst, int base, int lx, int ly, const glyph_t *g, int scale, int tint)
{
    for (int x = 0; x < g->w * scale; x++)
        for (int y = 0; y < g->h * scale; y++) {
            uint8_t v = g->px[(y / scale) * g->w + x / scale];
            if (v != 0xff) img_put(dst, base, lx + x, ly + y, tint >= 0 ? (uint16_t)tint : theme_pal[v]);
        }
}

int theme_text_width(const char *s, int scale)
{
    int w = 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c >= 'a' && c <= 'z') c -= 32;
        const glyph_t *g = c > 32 && c < 97 ? &theme_small[c - 33] : NULL;
        w += (g && g->px ? g->w : 4) * scale;
    }
    return w;
}

void theme_text(uint16_t *dst, int base, int lx, int ly, const char *s, int scale, int tint)
{
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c >= 'a' && c <= 'z') c -= 32;
        const glyph_t *g = c > 32 && c < 97 ? &theme_small[c - 33] : NULL;
        if (g && g->px) {
            theme_glyph(dst, base, lx, ly, g, scale, tint);
            lx += g->w * scale;
        } else {
            lx += 4 * scale;
        }
    }
}

void theme_text_centred(uint16_t *dst, int base, int band_x, int ly, const char *s, int scale, int tint)
{
    theme_text(dst, base, band_x + (160 - theme_text_width(s, scale)) / 2, ly, s, scale, tint);
}

/* Big status bar digits: '0'..'9', '%', '-'; others (':') from the small font. */
int theme_big_width(const char *s, int scale)
{
    int w = 0;
    for (; *s; s++) {
        const glyph_t *g = *s >= '0' && *s <= '9' ? &theme_big[*s - '0'] : *s == '%' ? &theme_big[10]
                         : *s == '-' ? &theme_big[11] : NULL;
        if (g && g->px) w += g->w * scale;
        else w += theme_text_width((char[]){*s, 0}, scale) + scale * 2;
    }
    return w;
}

void theme_number(uint16_t *dst, int base, int band_x, int ly, const char *s, int scale)
{
    int lx = band_x + (160 - theme_big_width(s, scale)) / 2;
    for (; *s; s++) {
        const glyph_t *g = *s >= '0' && *s <= '9' ? &theme_big[*s - '0'] : *s == '%' ? &theme_big[10]
                         : *s == '-' ? &theme_big[11] : NULL;
        if (g && g->px) {
            theme_glyph(dst, base, lx, ly, g, scale, -1);
            lx += g->w * scale;
        } else {
            char one[2] = {*s, 0};
            theme_text(dst, base, lx + scale, ly + 4 * scale, one, scale, -1);
            lx += theme_text_width(one, scale) + scale * 2;
        }
    }
}

/* A bevelled panel like the status bar's: light top-left, dark bottom-right, 3x pixels. */
void theme_panel(uint16_t *dst, int base, int x0, int y0, int w, int h, int fill, bool sunk)
{
    uint16_t light = theme_pal[sunk ? 110 : 94], darkc = theme_pal[sunk ? 94 : 110];
    for (int x = x0; x < x0 + w; x++)
        for (int y = y0; y < y0 + h; y++) {
            int dx = x - x0, dy = y - y0, ex = x0 + w - 1 - x, ey = y0 + h - 1 - y;
            uint16_t c;
            if (dx < 3 || dy < 3) c = (ex < 3 && dy >= 3) || (ey < 3 && dx >= 3) ? darkc : light;
            else if (ex < 3 || ey < 3) c = darkc;
            else c = fill < 0 ? 0 : theme_pal[fill];
            img_put(dst, base, x, y, c);
        }
}

static void fill_flat(uint16_t *img, int base, int lx0, const uint8_t *flat)
{
    for (int lx = lx0; lx < lx0 + 160; lx++)
        for (int ly = 0; ly < 720; ly++)
            img_put(img, base, lx, ly, flat ? dark_pal[flat[((ly / 3) & 63) * 64 + ((lx / 3) & 63)]] : 0);
}

static const struct { const char *label, *what; } button_text[6] = {
    {"MENU", "PAUSE"}, {"MAP", "AUTOMAP"}, {"GUN", "SWITCH"},
    {"OPEN", "DOORS"}, {"RUN", "HOLD"},    {"FIRE", "SHOOT"},
};

bool theme_build(void)
{
    int pl = W_CheckNumForName("PLAYPAL");
    if (pl < 0) return false;
    const uint8_t *pal = W_CacheLumpNum(pl);
    for (int i = 0; i < 256; i++) {
        int r = pal[3 * i], g = pal[3 * i + 1], b = pal[3 * i + 2];
        theme_pal[i] = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
        r = r * 2 / 5; g = g * 2 / 5; b = b * 2 / 5;
        dark_pal[i] = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
    }
    W_UnlockLumpNum(pl);

    char name[9];
    for (int c = 33; c < 97; c++) {
        snprintf(name, sizeof(name), "STCFN%03d", c);
        decode_patch(name, &theme_small[c - 33]);
    }
    for (int d = 0; d < 10; d++) {
        snprintf(name, sizeof(name), "STTNUM%d", d);
        decode_patch(name, &theme_big[d]);
    }
    decode_patch("STTPRCNT", &theme_big[10]);
    decode_patch("STTMINUS", &theme_big[11]);

    theme_left = heap_caps_malloc(160 * 720 * 2, MALLOC_CAP_SPIRAM);
    theme_right[0] = heap_caps_malloc(160 * 720 * 2, MALLOC_CAP_SPIRAM);
    theme_right[1] = heap_caps_malloc(160 * 720 * 2, MALLOC_CAP_SPIRAM);
    if (!theme_left || !theme_right[0] || !theme_right[1]) return false;

    /* a floor flat the IWAD has, darkened */
    static const char *const flats[] = {"FLOOR7_2", "FLOOR4_8", "CEIL5_1", "FLAT5_4"};
    const uint8_t *flat = NULL;
    int flump = -1;
    for (unsigned i = 0; i < sizeof(flats) / sizeof(flats[0]) && flump < 0; i++) {
        flump = (W_CheckNumForName)(flats[i], ns_flats);    /* flats live in their own namespace */
        if (flump >= 0 && W_LumpLength(flump) < 4096) flump = -1;
    }
    if (flump >= 0) flat = W_CacheLumpNum(flump);
    fill_flat(theme_left, 1120, 0, flat);
    fill_flat(theme_right[0], 0, 1120, flat);
    fill_flat(theme_right[1], 0, 1120, flat);
    if (flump >= 0) W_UnlockLumpNum(flump);

    /* left: the map's sunk frame (map itself drawn later), the ? KEYS button */
    theme_panel(theme_left, 1120, 1, MAP_FRAME_Y, 158, MAP_H + 8, 0, true);
    theme_panel(theme_left, 1120, 6, HELP_Y, 148, 108, 107, false);
    theme_text_centred(theme_left, 1120, 0, HELP_Y + 22, "?", 4, -1);
    theme_text_centred(theme_left, 1120, 0, HELP_Y + 70, "KEYS", 3, -1);

    /* right: six buttons, up and down */
    for (int down = 0; down < 2; down++)
        for (int b = 0; b < 6; b++) {
            int y0 = b * 120 + 4;
            int fill = b == 5 ? (down ? 178 : 189) : (down ? 100 : 107);
            theme_panel(theme_right[down], 0, 1124, y0, 152, 112, fill, down);
            theme_text_centred(theme_right[down], 0, 1120, y0 + 24, button_text[b].label, 3, -1);
            theme_text_centred(theme_right[down], 0, 1120, y0 + 66, button_text[b].what, 2, -1);
        }
    ESP_LOGI(TAG, "side bands built from the WAD's graphics");
    return true;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
